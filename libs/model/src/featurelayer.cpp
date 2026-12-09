#include "featurelayer.h"
#include "mapschema.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <bitsery/bitsery.h>
#include <bitsery/adapter/buffer.h>
#include <bitsery/adapter/stream.h>
#include <bitsery/ext/std_optional.h>
#include <bitsery/traits/string.h>
#include <bitsery/traits/vector.h>

#include <nlohmann/json-schema.hpp>

#include "hash.h"
#include "mapget/log.h"
#include "mapget/model/simfilexpressioncache.h"
#include "simfil/environment.h"
#include "simfil/model/arena.h"
#include "simfil/model/bitsery-traits.h"
#include "simfil/model/nodes.h"
#include "simfil/model/string-pool.h"
#include "simfilutil.h"
#include "sourcedatareference.h"
#include "sourceinfo.h"

/** Bitsery serialization traits */
namespace bitsery
{

template <typename S>
void serialize(S& s, glm::vec3& v)
{
    s.value4b(v.x);
    s.value4b(v.y);
    s.value4b(v.z);
}

}  // namespace bitsery

namespace
{
using GeometryPointBufferArena = simfil::ArrayArena<glm::vec3, simfil::detail::ColumnPageSize * 2>;

void checkModelNodeIndex(size_t index)
{
    if (!simfil::ModelNodeAddress::checkIndex(index))
        mapget::raise<std::length_error>("Model node index exceeds its 24-bit representation");
}

template <typename Arena>
simfil::ArrayIndex newModelArray(Arena& arena, size_t capacity, bool fixedSize)
{
    if (!arena.check_capacity(capacity, fixedSize))
        mapget::raise<std::length_error>("Array capacity exceeds model storage representation");
    return arena.new_array(capacity, fixedSize);
}

/**
 * Views into the sourceDataAddresses_ array are stored as a single u32, which
 * uses 20 bits for the index and 4 bits for the length.
 */
constexpr uint32_t SourceAddressArenaIndexBits = 20;
constexpr uint32_t SourceAddressArenaIndexMax = (~static_cast<uint32_t>(0)) >>
    (32 - SourceAddressArenaIndexBits);
constexpr uint32_t SourceAddressArenaSizeBits = 4;
constexpr uint32_t SourceAddressArenaSizeMax = (~static_cast<uint32_t>(0)) >>
    (32 - SourceAddressArenaSizeBits);

std::tuple<size_t, size_t> modelAddressToSourceDataAddressList(uint32_t addr)
{
    const auto index = addr >> SourceAddressArenaSizeBits;
    const auto size = addr & SourceAddressArenaSizeMax;

    return {index, size};
}

uint32_t sourceDataAddressListToModelAddress(uint32_t index, uint32_t size)
{
    if (index > SourceAddressArenaIndexMax)
        throw std::out_of_range("Index out of range");
    if (size > SourceAddressArenaIndexMax)
        throw std::out_of_range("Size out of range");
    return (index << SourceAddressArenaSizeBits) | size;
}
}  // namespace

namespace mapget
{

namespace
{
bool isBufferedGeometryColumn(uint8_t column)
{
    using Col = PartitionFeatureLayer::ColumnId;
    return column == Col::LineGeometries || column == Col::PolygonGeometries ||
        column == Col::MeshGeometries || column == Col::AabbGeometries ||
        column == Col::GltfNodeIndexGeometries;
}

bool isBaseGeometryColumn(uint8_t column)
{
    using Col = PartitionFeatureLayer::ColumnId;
    return column == Col::PointGeometries || column == Col::GltfNodeIndexGeometries ||
        isBufferedGeometryColumn(column);
}

GeomType geometryTypeForColumn(uint8_t column)
{
    using Col = PartitionFeatureLayer::ColumnId;
    switch (column) {
    case Col::PointGeometries: return GeomType::Points;
    case Col::LineGeometries: return GeomType::Line;
    case Col::PolygonGeometries: return GeomType::Polygon;
    case Col::MeshGeometries: return GeomType::Mesh;
    case Col::AabbGeometries: return GeomType::AABB;
    case Col::GltfNodeIndexGeometries: return GeomType::GltfNodeIndex;
    default: raiseFmt("Unexpected geometry column {}.", column); return GeomType::Points;
    }
}

void ensureGeometrySourceRefCapacity(
    simfil::ModelColumn<simfil::ModelNodeAddress, simfil::detail::ColumnPageSize / 2>& refs,
    simfil::ArrayIndex index)
{
    if (index == simfil::InvalidArrayIndex) {
        raiseFmt("Invalid geometry buffer index {}.", index);
    }
    while (refs.size() <= static_cast<size_t>(index)) {
        refs.emplace_back(simfil::ModelNodeAddress{});
    }
}

uint32_t extraGeometryDataStorageIndex(simfil::ArrayIndex geometryIndex)
{
    if (geometryIndex == simfil::InvalidArrayIndex) {
        raiseFmt("Invalid geometry buffer index {}.", geometryIndex);
    }

    // Base geometries use point-buffer array handles as their geometry index.
    // Regular handles and singleton handles live in disjoint source domains:
    // regular arrays are plain indices, while singleton handles are encoded as
    // 0x00800000 | payload. We remap them into one collision-free auxiliary
    // storage space for geometry-name indices and extra geometry data by reserving
    // even indices for regular arrays and odd indices for singleton payloads:
    //   regular n    -> 2 * n
    //   singleton p  -> 2 * p + 1
    // This keeps the storage compact without materializing huge sparse columns.
    if (GeometryPointBufferArena::is_singleton_handle(geometryIndex)) {
        return GeometryPointBufferArena::singleton_payload(geometryIndex) * 2U + 1U;
    }

    return geometryIndex * 2U;
}

simfil::ModelNodeAddress geometrySourceRefsAt(
    simfil::ModelColumn<simfil::ModelNodeAddress, simfil::detail::ColumnPageSize / 2> const& refs,
    uint32_t index)
{
    if (index < refs.size()) {
        return refs.at(index);
    }
    return {};
}

void ensureFeatureComplexDataRefCapacity(
    simfil::ModelColumn<simfil::ModelNodeAddress, simfil::detail::ColumnPageSize / 2>& refs,
    uint32_t index)
{
    while (refs.size() <= static_cast<size_t>(index)) {
        refs.emplace_back(simfil::ModelNodeAddress{});
    }
}
}  // namespace

struct PartitionFeatureLayer::Impl
{
    ModelNodeAddress featureIdPrefix_;
    Point geometryAnchor_{};
    std::optional<std::string> glbAttachmentName_;

    simfil::ModelColumn<Feature::BasicData, simfil::detail::ColumnPageSize / 4> features_;
    simfil::ModelColumn<Feature::ComplexData, simfil::detail::ColumnPageSize / 4>
        complexFeatureData_;
    simfil::ModelColumn<simfil::ModelNodeAddress, simfil::detail::ColumnPageSize / 2>
        complexFeatureDataRefs_;
    simfil::ModelColumn<Attribute::Data, simfil::detail::ColumnPageSize> attributes_;
    simfil::ModelColumn<Validity::Data, simfil::detail::ColumnPageSize> validities_;
    simfil::ModelColumn<ValidityReference::Data, simfil::detail::ColumnPageSize / 4>
        validityReferences_;
    simfil::ModelColumn<simfil::ArrayIndex, simfil::detail::ColumnPageSize / 2> attrLayers_;
    simfil::ModelColumn<simfil::ArrayIndex, simfil::detail::ColumnPageSize / 2> attrLayerLists_;
    simfil::ModelColumn<Relation::Data, simfil::detail::ColumnPageSize / 2> relations_;
    simfil::ModelColumn<AttrPoint::Data, simfil::detail::ColumnPageSize> attrPoints_;
    simfil::ModelColumn<AttrPointSequence::Data, simfil::detail::ColumnPageSize>
        attrPointSequences_;

    /** Shared insertion/lookup index; equal hashes still require full identity comparison. */
    std::unordered_multimap<uint32_t, ModelNodeAddress> featureHashIndex_;

    /** Restore or write index entries directly, without materializing a second index. */
    template <typename S>
    void readWriteFeatureIndex(S& s)
    {
        // Keep the compact address/hash records, but no longer require sorted wire order.
        uint64_t payloadBytes = featureHashIndex_.size() * 8ULL;
        s.value8b(payloadBytes);
        if constexpr (simfil::detail::bitsery_input_archive<S>) {
            if (s.adapter().error() != bitsery::ReaderError::NoError)
                return;
            // Check the input before reserving: a corrupt count must not trigger a huge allocation.
            if (payloadBytes != features_.size() * 8ULL ||
                payloadBytes > simfil::bitsery_max_column_payload_bytes ||
                payloadBytes > s.adapter().currentReadEndPos() - s.adapter().currentReadPos())
            {
                simfil::detail::mark_bitsery_invalid_data(s);
                return;
            }
            featureHashIndex_.reserve(features_.size());
            for (size_t i = 0; i < features_.size(); ++i) {
                ModelNodeAddress address;
                uint32_t hash = 0;
                s.object(address);
                s.value4b(hash);
                if (address.column() != ColumnId::Features || address.index() >= features_.size()) {
                    simfil::detail::mark_bitsery_invalid_data(s);
                    return;
                }
                featureHashIndex_.emplace(hash, address);
            }
        }
        else {
            for (auto const& [hash, address] : featureHashIndex_) {
                auto wireAddress = address;
                auto wireHash = hash;
                s.object(wireAddress);
                s.value4b(wireHash);
            }
        }
    }

    // SIMFIL schema lookup, runtime environment, and immutable compile cache.
    simfil::model_ptr<LayerSchema> layerSchema_;

    /** Publish view-only spellings on the write side; readers never extend a tile's dictionary. */
    tl::expected<void, simfil::Error> registerPointNames(simfil::StringPool& strings) const
    {
        if (layerSchema_) {
            for (auto const& series : layerSchema_->pointSeries()) {
                if (!series.markerTag_.empty()) {
                    if (auto id = strings.emplace(series.markerTag_); !id)
                        return tl::unexpected(id.error());
                }
                for (auto const& field : series.fields_)
                    if (auto id = strings.emplace(field.name_); !id)
                        return tl::unexpected(id.error());
            }
        }
        return {};
    }
    std::unique_ptr<simfil::Environment> expressionEnvironment_;
    SimfilExpressionCache expressionCache_;
    std::mutex expressionEvaluationMutex_;

    static std::unique_ptr<simfil::Environment> makeSchemaAwareEnvironment(
        std::shared_ptr<simfil::StringPool> stringPool,
        simfil::model_ptr<LayerSchema> layerSchema)
    {
        auto env = makeEnvironment(stringPool);
        env->setSchema(layerSchema ? layerSchema->rootType() : simfil::SchemaType{});
        return env;
    }

    /** Compile once with a private query dictionary against the immutable schema owner. */
    tl::expected<simfil::SharedAST, simfil::Error>
    compiledExpression(std::string_view query, simfil::CompileOptions options)
    {
        return expressionCache_.getOrCompile(
            query,
            options,
            layerSchema_,
            {},
            [&]() -> tl::expected<simfil::ASTPtr, simfil::Error>
            {
                auto compileStrings =
                    std::make_shared<simfil::StringPool>(*expressionEnvironment_->strings());
                auto compileEnvironment =
                    makeSchemaAwareEnvironment(std::move(compileStrings), layerSchema_);
                return simfil::compile(*compileEnvironment, query, options);
            });
    }

    // (De-)Serialization
    template <typename S>
    void readWrite(S& s)
    {
        s.value8b(geometryAnchor_.x);
        s.value8b(geometryAnchor_.y);
        s.value8b(geometryAnchor_.z);
        s.ext(
            glbAttachmentName_,
            bitsery::ext::StdOptional{},
            [](S& serializer, std::string& name)
            { serializer.text1b(name, std::numeric_limits<uint32_t>::max()); });
        s.object(features_);
        s.object(complexFeatureData_);
        s.object(complexFeatureDataRefs_);
        s.object(attributes_);
        s.object(validities_);
        s.object(attrLayers_);
        s.object(attrLayerLists_);
        s.object(featureIdPrefix_);
        s.object(relations_);
        s.object(attrPoints_);
        s.object(attrPointSequences_);
        s.object(validityReferences_);
        readWriteFeatureIndex(s);
    }

    Impl(
        std::shared_ptr<simfil::StringPool> stringPool,
        std::shared_ptr<LayerInfo> const& layerInfo)
        : layerSchema_(layerInfo ? layerInfo->layerSchema() : nullptr),
          expressionEnvironment_(makeSchemaAwareEnvironment(std::move(stringPool), layerSchema_))
    {
    }
};

PartitionFeatureLayer::PartitionFeatureLayer(
    PartitionId tileId,
    std::string const& stringPoolId,
    std::string const& mapId,
    std::shared_ptr<LayerInfo> const& layerInfo,
    std::shared_ptr<simfil::StringPool> const& strings)
    : PartitionFeatureModelLayerBase(tileId, stringPoolId, mapId, layerInfo, strings),
      impl_(std::make_unique<Impl>(strings, layerInfo))
{
    if (auto result = impl_->registerPointNames(*strings); !result)
        throw std::length_error(result.error().message);
    setSchemaPool(layerInfo_->schemaOwner());
    impl_->geometryAnchor_ = Point(
        tileId.kind() == PartitionKind::Tile ?
            tileId.tileId().centerWgs84() :
            std::pair<double, double>{});
}

PartitionFeatureLayer::PartitionFeatureLayer(
    const std::vector<uint8_t>& input,
    LayerInfoResolveFun const& layerInfoResolveFun,
    StringPoolResolveFun const& stringPoolGetter,
    SchemaResolveFun const& schemas)
    : PartitionFeatureModelLayerBase(
          input,
          layerInfoResolveFun,
          stringPoolGetter,
          &deserializationOffsetBytes_,
          schemas),
      impl_(std::make_unique<Impl>(strings(), layerInfo_))
{
    setSchemaPool(layerInfo_->schemaOwner());
    impl_->geometryAnchor_ = Point(
        partitionId_.kind() == PartitionKind::Tile ?
            partitionId_.tileId().centerWgs84() :
            std::pair<double, double>{});
    using Adapter = bitsery::InputBufferAdapter<std::vector<uint8_t>>;
    if (deserializationOffsetBytes_ > input.size()) {
        raise("Failed to read PartitionFeatureLayer: invalid deserialization offset.");
    }
    bitsery::Deserializer<Adapter> s(Adapter(
        input.begin() + static_cast<std::ptrdiff_t>(deserializationOffsetBytes_),
        input.end()));
    impl_->readWrite(s);
    readWriteCommonColumns(s);
    if (s.adapter().error() != bitsery::ReaderError::NoError) {
        raise(fmt::format(
            "Failed to read PartitionFeatureLayer: Error {}",
            static_cast<std::underlying_type_t<bitsery::ReaderError>>(s.adapter().error())));
    }
    validateGeometryNameStorage();
    const auto modelOffset = deserializationOffsetBytes_ + s.adapter().currentReadPos();
    if (auto result = ModelPool::read(input, modelOffset); !result) {
        raise(result.error().message);
    }
    // ModelPool::read restores its own namespace; the outer header alone cannot validate it.
    if (!hasDirectSchemaPool(schemaId()))
        raise("Feature-layer model schema does not match its partition header.");
    // Bindings now own every referenced graph; do not retain a transport's borrowed resolver.
    setSchemaResolver({});
    for (auto const& feature : impl_->features_) {
        if (feature.typeId_.schemaId_ == simfil::NoTypeId)
            continue;
        auto type = strings()->resolve(feature.typeId_.typeId_);
        auto declared = type ? featureSchemaId(*type) : simfil::NoTypeId;
        if (declared == simfil::NoTypeId)
            raise("Explicit feature schema has no declared feature type.");
        // Custom feature records are outside ModelPool's generic container-schema columns.
        (void)
            checkedContainerSchema(feature.typeId_.schemaId_, declared, simfil::ValueType::Object);
    }
}

Point PartitionFeatureLayer::geometryAnchor() const
{
    return impl_->geometryAnchor_;
}

void PartitionFeatureLayer::setGeometryAnchor(Point const& anchor)
{
    impl_->geometryAnchor_ = anchor;
}

PartitionFeatureLayer::~PartitionFeatureLayer() = default;

std::optional<std::string> const& PartitionFeatureLayer::glbAttachmentName() const
{
    return impl_->glbAttachmentName_;
}

void PartitionFeatureLayer::setGlbAttachmentName(std::optional<std::string> name)
{
    if (name && name->empty()) {
        raise("GLB attachment name must not be empty.");
    }
    impl_->glbAttachmentName_ = std::move(name);
}

Feature::ComplexData const*
PartitionFeatureLayer::featureComplexDataOrNull(uint32_t featureIndex) const
{
    if (featureIndex >= impl_->complexFeatureDataRefs_.size()) {
        return nullptr;
    }
    auto const addr = impl_->complexFeatureDataRefs_.at(featureIndex);
    if (!addr) {
        return nullptr;
    }
    if (addr.column() != ColumnId::FeatureComplexData) {
        raiseFmt("Invalid complex feature data address column {}.", addr.column());
    }
    if (addr.index() >= impl_->complexFeatureData_.size()) {
        raiseFmt("Complex feature data index {} is out of bounds.", addr.index());
    }
    return &impl_->complexFeatureData_.at(addr.index());
}

Feature::ComplexData* PartitionFeatureLayer::featureComplexDataOrNull(uint32_t featureIndex)
{
    return const_cast<Feature::ComplexData*>(
        static_cast<PartitionFeatureLayer const&>(*this).featureComplexDataOrNull(featureIndex));
}

Feature::ComplexData& PartitionFeatureLayer::ensureFeatureComplexData(uint32_t featureIndex)
{
    ensureFeatureComplexDataRefCapacity(impl_->complexFeatureDataRefs_, featureIndex);
    auto& addr = impl_->complexFeatureDataRefs_.at(featureIndex);
    if (!addr) {
        auto const complexIndex = static_cast<uint32_t>(impl_->complexFeatureData_.size());
        checkModelNodeIndex(impl_->complexFeatureData_.size());
        impl_->complexFeatureData_.emplace_back(Feature::ComplexData{});
        addr = simfil::ModelNodeAddress{ColumnId::FeatureComplexData, complexIndex};
    }
    if (addr.column() != ColumnId::FeatureComplexData) {
        raiseFmt("Invalid complex feature data address column {}.", addr.column());
    }
    return impl_->complexFeatureData_.at(addr.index());
}

namespace
{

/**
 * Create a string representation of the given id parts.
 */
std::string idPartsToString(KeyValueViewPairs const& idParts)
{
    fmt::memory_buffer result;
    fmt::format_to(std::back_inserter(result), FMT_STRING("{{"));
    for (auto i = 0; i < idParts.size(); ++i) {
        if (i > 0) {
            fmt::format_to(std::back_inserter(result), FMT_STRING(", "));
        }
        std::visit(
            [&result, key = idParts[i].first](auto&& value)
            {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, bool>) {
                    fmt::format_to(std::back_inserter(result), FMT_STRING("{}: {:d}"), key, value);
                }
                else {
                    fmt::format_to(std::back_inserter(result), FMT_STRING("{}: {}"), key, value);
                }
            },
            idParts[i].second);
    }
    fmt::format_to(std::back_inserter(result), FMT_STRING("}}"));
    return fmt::to_string(result);
}

/**
 * Remove id parts from a keysAndValues list which are optional under
 * the given composition. Note: The ordering of keys in the keysAndValues
 * list must match the ordering in the composition. E.g., if `areaId` comes
 * before `featureId`, it will only be recognized if this order is also
 * maintained in the keysAndValues list.
 */
KeyValueViewPairs stripOptionalIdParts(
    KeyValueViewPairs const& keysAndValues,
    FeatureIdentity::Composition composition)
{
    KeyValueViewPairs result;
    result.reserve(keysAndValues.size());
    auto parts = composition.parts();
    auto idPartIt = parts.begin();

    for (auto const& [key, value] : keysAndValues) {
        bool isOptional = true;
        while (idPartIt != parts.end()) {
            if (key == (*idPartIt).name()) {
                isOptional = (*idPartIt).optional();
                ++idPartIt;
                break;
            }
            ++idPartIt;
        }
        if (!isOptional)
            result.emplace_back(key, value);
    }

    return result;
}

/**
 * Materialize per-feature ID values aligned to the composition suffix that starts
 * after the tile-level common prefix. Omitted optional parts in that suffix are
 * stored as null sentinels to keep the local feature ID shape stable.
 */
simfil::ArrayIndex idPartValuesToArrayIndex(
    PartitionFeatureLayer& layer,
    FeatureIdentity::Composition composition,
    KeyValueViewPairs const& idParts,
    uint32_t compositionStartIndex = 0)
{
    auto idValues = layer.newArray(
        composition.parts().size() -
            std::min<
                uint32_t>(compositionStartIndex, static_cast<uint32_t>(composition.parts().size())),
        true);
    auto idPartsIter = idParts.begin();

    for (uint32_t compositionIndex = compositionStartIndex;
         compositionIndex < composition.parts().size();
         ++compositionIndex)
    {
        auto const& idPart = composition.parts()[compositionIndex];
        if (idPartsIter != idParts.end() && idPart.name() == idPartsIter->first) {
            // The feature exposes ID parts as named SIMFIL fields. Publish
            // their names while building the tile, even though its compact
            // storage only needs the corresponding schema slots and values.
            if (auto name = layer.strings()->emplace(idPart.name()); !name)
                raise(name.error().message);
            idValues->append(std::visit(
                [&](auto&& v) -> simfil::ModelNode::Ptr { return layer.newValue(v); },
                idPartsIter->second));
            ++idPartsIter;
            continue;
        }

        if (!idPart.optional()) {
            raiseFmt(
                "Missing non-optional ID part '{}' while materializing feature ID values.",
                idPart.name());
        }

        idValues->append(layer.resolve<simfil::ModelNode>(
            simfil::ModelNodeAddress{simfil::Model::Null, 1},
            simfil::ScalarValueType{}));
    }

    if (idPartsIter != idParts.end()) {
        raiseFmt(
            "Unexpected trailing ID part '{}' while materializing feature ID values.",
            idPartsIter->first);
    }

    return static_cast<simfil::ArrayIndex>(idValues->addr().index());
}

}  // namespace

simfil::model_ptr<Feature> PartitionFeatureLayer::newFeature(
    const std::string_view& typeId,
    const KeyValueViewPairs& featureIdParts)
{
    if (featureIdParts.empty()) {
        raise("Tried to create an empty feature ID.");
    }

    KeyValueViewPairs fullFeatureIdParts;
    KeyValueViewPairs prefixFeatureIdParts;
    if (auto const idPrefix = getIdPrefix()) {
        fullFeatureIdParts.reserve(idPrefix->size() + featureIdParts.size());
        prefixFeatureIdParts.reserve(idPrefix->size());
        for (auto const& [key, value] : idPrefix->fields()) {
            auto const keyStr = strings()->resolve(key);
            if (!keyStr || !value) {
                continue;
            }

            std::visit(
                [&](auto&& v)
                {
                    using T = std::decay_t<decltype(v)>;
                    if constexpr (
                        std::is_same_v<T, std::monostate> || std::is_same_v<T, double> ||
                        std::is_same_v<T, simfil::ByteArray>)
                    {
                    }
                    else if constexpr (
                        std::is_same_v<T, std::string_view> || std::is_same_v<T, std::string>) {
                        fullFeatureIdParts.emplace_back(*keyStr, std::string_view(v));
                        prefixFeatureIdParts.emplace_back(*keyStr, std::string_view(v));
                    }
                    else if constexpr (std::is_integral_v<T>) {
                        fullFeatureIdParts.emplace_back(*keyStr, static_cast<int64_t>(v));
                        prefixFeatureIdParts.emplace_back(*keyStr, static_cast<int64_t>(v));
                    }
                },
                value->value());
        }
    }
    // Validation runs against the full logical feature id, even though only the
    // non-prefix suffix is materialized into the compact feature storage.
    fullFeatureIdParts
        .insert(fullFeatureIdParts.end(), featureIdParts.begin(), featureIdParts.end());

    if (!layerInfo_->validFeatureId(typeId, fullFeatureIdParts, true)) {
        raise(fmt::format(
            "Could not find a matching ID composition of type {} with parts {}.",
            typeId,
            idPartsToString(fullFeatureIdParts)));
    }
    // Reject duplicates before allocating values, interning strings, or appending a root.
    if (auto existing = find(typeId, fullFeatureIdParts)) {
        throw DuplicateFeatureIdError(fmt::format(
            "Duplicate feature ID '{}' of type '{}' with rejected parts {} in partition '{}'.",
            existing->id()->toString(),
            typeId,
            idPartsToString(fullFeatureIdParts),
            partitionKey().toString()));
    }
    auto const& primaryIdComposition = getPrimaryIdComposition(typeId);

    // Stored feature ids omit the common tile prefix to save space, so we first
    // determine where the feature-local suffix starts within the composition.
    auto const localStartIndex = prefixFeatureIdParts.empty() ?
        0U :
        *primaryIdComposition.matchEndIndex(0, prefixFeatureIdParts, prefixFeatureIdParts.size());
    auto idPartValues =
        idPartValuesToArrayIndex(*this, primaryIdComposition, featureIdParts, localStartIndex);
    auto res = strings()->emplace(typeId);
    if (!res)
        raise(res.error().message);

    auto featureIndex = impl_->features_.size();
    checkModelNodeIndex(impl_->features_.size());
    impl_->features_.emplace_back(Feature::BasicData{
        Feature::TypeId{*res},
        idPartValues,
        ModelNodeAddress{Null, 0},
    });
    auto result = Feature(
        impl_->features_.back(),
        nullptr,
        shared_from_this(),
        ModelNodeAddress{ColumnId::Features, (uint32_t)featureIndex},
        mpKey_);

    // Add feature hash index entry.
    auto fullStrippedFeatureId =
        stripOptionalIdParts(result.id()->keyValuePairs(), primaryIdComposition);
    auto hash = static_cast<uint32_t>(Hash().mix(typeId).mix(fullStrippedFeatureId).value());
    impl_->featureHashIndex_.emplace(hash, result.addr());

    // Procedural feature views use the root ordinal as the feature-column index;
    // append roots in the same order as feature storage and do not add other roots.
    addRoot(ModelNode::Ptr(result));
    setInfo("Size/Features#features", numRoots());
    return result;
}

model_ptr<Relation>
PartitionFeatureLayer::newRelation(const std::string_view& name, const model_ptr<FeatureId>& target)
{
    auto relationIndex = impl_->relations_.size();
    auto nameStringId = strings()->emplace(name);
    if (!nameStringId)
        raise(nameStringId.error().message);
    checkModelNodeIndex(impl_->relations_.size());
    impl_->relations_
        .emplace_back(Relation::Data{.name_ = *nameStringId, .targetFeatureId_ = target->addr()});
    return Relation(
        &impl_->relations_.back(),
        shared_from_this(),
        {ColumnId::Relations, (uint32_t)relationIndex},
        mpKey_);
}

model_ptr<RelationReference>
PartitionFeatureLayer::newRelationReference(model_ptr<Relation> const& relation)
{
    if (!relation) {
        raise("Cannot create RelationReference for null relation.");
    }
    if (relation->addr().column() != ColumnId::Relations) {
        raise("RelationReference target must be a canonical Relation node.");
    }
    if (relation->owningModel().get() != this) {
        raise("RelationReference target must belong to this PartitionFeatureLayer.");
    }
    if (relation->addr().index() >= impl_->relations_.size()) {
        raise("RelationReference target index is out of range.");
    }
    return RelationReference(
        shared_from_this(),
        {ColumnId::RelationReferences, relation->addr().index()},
        mpKey_);
}

model_ptr<ValidityReference>
PartitionFeatureLayer::newValidityReference(model_ptr<Attribute> const& owner, uint32_t index)
{
    if (!owner || owner->borrowedModel() != this)
        raise("ValidityReference requires an attribute from the same layer.");
    auto collection = owner->validityOrNull();
    if (!collection || index >= collection->size())
        raiseFmt("No stored attribute validity at ordinal {}.", index);
    auto slot = impl_->validityReferences_.size();
    checkModelNodeIndex(slot);
    auto& data = impl_->validityReferences_.emplace_back(ValidityReference::Data{
        .attribute_ = owner->addr(),
        .index_ = index});
    return ValidityReference(
        data,
        shared_from_this(),
        {ColumnId::ValidityReferences, static_cast<uint32_t>(slot)},
        mpKey_);
}

model_ptr<AttrPointSequence> PartitionFeatureLayer::newAttrPointSequence(
    model_ptr<Feature> const& feature,
    model_ptr<Geometry> const& geometry)
{
    if (!feature || !geometry) {
        raise("AttrPointSequence requires a feature and geometry.");
    }
    if (feature->owningModel().get() != this || geometry->owningModel().get() != this) {
        raise("AttrPointSequence feature and geometry must belong to this PartitionFeatureLayer.");
    }
    if (geometry->geomType() != GeomType::Line) {
        raise("AttrPointSequence currently requires a line geometry.");
    }
    if (geometry->numPoints() < 2) {
        raise("AttrPointSequence requires a line with at least two shape points.");
    }

    bool geometryBelongsToFeature = false;
    if (auto geometries = feature->geomOrNull()) {
        geometries->forEachGeometry(
            [&](model_ptr<Geometry> const& candidate)
            {
                geometryBelongsToFeature = candidate->addr().value_ == geometry->addr().value_;
                return !geometryBelongsToFeature;
            });
    }
    if (!geometryBelongsToFeature) {
        raise("AttrPointSequence geometry must already be attached to its feature.");
    }

    auto const sequenceIndex = static_cast<uint32_t>(impl_->attrPointSequences_.size());
    checkModelNodeIndex(impl_->attrPointSequences_.size());
    impl_->attrPointSequences_.emplace_back(AttrPointSequence::Data{
        .featureId_ = feature->id()->addr(),
        .geometry_ = geometry->addr(),
        .firstAttrPoint_ = static_cast<uint32_t>(impl_->attrPoints_.size()),
    });
    return AttrPointSequence(
        shared_from_this(),
        {ColumnId::AttrPointSequences, sequenceIndex},
        mpKey_);
}

uint32_t PartitionFeatureLayer::numAttrPointSequences() const
{
    return static_cast<uint32_t>(impl_->attrPointSequences_.size());
}

model_ptr<AttrPointSequence> PartitionFeatureLayer::attrPointSequenceAt(uint32_t index) const
{
    if (index >= impl_->attrPointSequences_.size()) {
        raiseFmt(
            "AttrPointSequence index {} is out of range ({} sequences).",
            index,
            impl_->attrPointSequences_.size());
    }
    return AttrPointSequence(shared_from_this(), {ColumnId::AttrPointSequences, index}, mpKey_);
}

AttrPoint::Data const& PartitionFeatureLayer::attrPointData(uint32_t index) const
{
    if (index >= impl_->attrPoints_.size()) {
        raiseFmt(
            "AttrPoint index {} is out of range ({} points).",
            index,
            impl_->attrPoints_.size());
    }
    return impl_->attrPoints_.at(index);
}

AttrPointSequence::Data const& PartitionFeatureLayer::attrPointSequenceData(uint32_t index) const
{
    if (index >= impl_->attrPointSequences_.size()) {
        raiseFmt(
            "AttrPointSequence index {} is out of range ({} sequences).",
            index,
            impl_->attrPointSequences_.size());
    }
    return impl_->attrPointSequences_.at(index);
}

AttrPointSequence::Data& PartitionFeatureLayer::attrPointSequenceData(uint32_t index)
{
    return const_cast<AttrPointSequence::Data&>(
        static_cast<PartitionFeatureLayer const&>(*this).attrPointSequenceData(index));
}

model_ptr<AttrPoint> PartitionFeatureLayer::appendAttrPoint(
    uint32_t sequenceIndex,
    uint32_t logicalIndex,
    Point const& point,
    model_ptr<SourceDataReferenceCollection> const& sourceData)
{
    if (sourceData && sourceData->owningModel().get() != this) {
        raise("AttrPoint source-data references must belong to this PartitionFeatureLayer.");
    }
    auto& sequence = attrPointSequenceData(sequenceIndex);
    if (sequence.firstAttrPoint_ + sequence.attrPointCount_ != impl_->attrPoints_.size()) {
        raise("AttrPoints must be appended before another AttrPointSequence starts using storage.");
    }
    if (logicalIndex == 0) {
        raise("AttrPoint cannot replace the first geometry shape point.");
    }
    if (sequence.attrPointCount_ > 0) {
        auto const& previous =
            impl_->attrPoints_.at(sequence.firstAttrPoint_ + sequence.attrPointCount_ - 1U);
        if (logicalIndex <= previous.index_) {
            raise("AttrPoints must be appended in strictly increasing logical-index order.");
        }
    }

    auto const geometry = resolve<Geometry>(sequence.geometry_);
    auto const maximumInteriorIndex = static_cast<uint64_t>(geometry->numPoints()) +
        sequence.attrPointCount_ - 1U;
    if (logicalIndex > maximumInteriorIndex) {
        raiseFmt(
            "AttrPoint index {} is outside the interwoven sequence's interior range 1..{}.",
            logicalIndex,
            maximumInteriorIndex);
    }

    auto const anchor = geometryAnchor();
    auto const pointIndex = static_cast<uint32_t>(impl_->attrPoints_.size());
    checkModelNodeIndex(impl_->attrPoints_.size());
    impl_->attrPoints_.emplace_back(AttrPoint::Data{
        .index_ = logicalIndex,
        .point_ =
            glm::fvec3{
                static_cast<float>(point.x - anchor.x),
                static_cast<float>(point.y - anchor.y),
                static_cast<float>(point.z - anchor.z)},
        .sourceData_ = sourceData ? sourceData->addr() : ModelNodeAddress{},
    });
    ++sequence.attrPointCount_;
    return AttrPoint(shared_from_this(), {ColumnId::AttrPoints, pointIndex}, mpKey_);
}

model_ptr<Object> PartitionFeatureLayer::getIdPrefix()
{
    return static_cast<PartitionFeatureLayer const&>(*this).getIdPrefix();
}

model_ptr<Object> PartitionFeatureLayer::getIdPrefix() const
{
    if (impl_->featureIdPrefix_)
        return resolve<simfil::Object>(impl_->featureIdPrefix_);
    return {};
}

model_ptr<Attribute> PartitionFeatureLayer::newAttribute(
    const std::string_view& name,
    size_t initialCapacity,
    bool fixedSize)
{
    auto attrIndex = impl_->attributes_.size();
    auto nameStringId = strings()->emplace(name);
    if (!nameStringId)
        raise(nameStringId.error().message);
    checkModelNodeIndex(impl_->attributes_.size());
    impl_->attributes_.emplace_back(Attribute::Data{
        {Null, 0},
        newModelArray(objectMemberStorage(), initialCapacity, fixedSize),
        *nameStringId,
    });
    return Attribute(
        &impl_->attributes_.back(),
        shared_from_this(),
        {ColumnId::Attributes, (uint32_t)attrIndex},
        mpKey_);
}

model_ptr<AttributeLayer>
PartitionFeatureLayer::newAttributeLayer(size_t initialCapacity, bool fixedSize)
{
    auto layerIndex = impl_->attrLayers_.size();
    checkModelNodeIndex(impl_->attrLayers_.size());
    impl_->attrLayers_
        .emplace_back(newModelArray(objectMemberStorage(), initialCapacity, fixedSize));
    return AttributeLayer(
        impl_->attrLayers_.back(),
        shared_from_this(),
        {ColumnId::AttributeLayers, (uint32_t)layerIndex},
        mpKey_);
}

model_ptr<AttributeLayerList>
PartitionFeatureLayer::newAttributeLayers(size_t initialCapacity, bool fixedSize)
{
    auto listIndex = impl_->attrLayerLists_.size();
    checkModelNodeIndex(impl_->attrLayerLists_.size());
    impl_->attrLayerLists_
        .emplace_back(newModelArray(objectMemberStorage(), initialCapacity, fixedSize));
    return AttributeLayerList(
        impl_->attrLayerLists_.back(),
        shared_from_this(),
        {ColumnId::AttributeLayerLists, (uint32_t)listIndex},
        mpKey_);
}

model_ptr<GeometryCollection>
PartitionFeatureLayer::newGeometryCollection(size_t initialCapacity, bool fixedSize)
{
    auto listIndex = newModelArray(arrayMemberStorage(), initialCapacity, fixedSize);
    return GeometryCollection(
        shared_from_this(),
        {ColumnId::GeometryCollections, (uint32_t)listIndex},
        mpKey_);
}

model_ptr<Geometry>
PartitionFeatureLayer::newGeometry(GeomType geomType, size_t initialCapacity, bool fixedSize)
{
    initialCapacity = std::max<size_t>(1, initialCapacity);

    auto makeGeometry = [this](uint8_t column, simfil::ArrayIndex vertexArray)
    {
        auto const geometryAddress =
            simfil::ModelNodeAddress{column, static_cast<uint32_t>(vertexArray)};
        return Geometry(shared_from_this(), geometryAddress, mpKey_);
    };

    switch (geomType) {
    case GeomType::Points: {
        auto const vertexArray = newModelArray(pointBuffers_, initialCapacity, fixedSize);
        return makeGeometry(ColumnId::PointGeometries, vertexArray);
    }
    case GeomType::Line: {
        auto const vertexArray = newModelArray(pointBuffers_, initialCapacity, fixedSize);
        return makeGeometry(ColumnId::LineGeometries, vertexArray);
    }
    case GeomType::Polygon: {
        auto const vertexArray = newModelArray(pointBuffers_, initialCapacity, fixedSize);
        return makeGeometry(ColumnId::PolygonGeometries, vertexArray);
    }
    case GeomType::Mesh: {
        auto const vertexArray = newModelArray(pointBuffers_, initialCapacity, fixedSize);
        return makeGeometry(ColumnId::MeshGeometries, vertexArray);
    }
    case GeomType::AABB: {
        auto const vertexArray = newModelArray(pointBuffers_, 2, true);
        return makeGeometry(ColumnId::AabbGeometries, vertexArray);
    }
    case GeomType::GltfNodeIndex: {
        auto const vertexArray = newModelArray(pointBuffers_, 3, true);
        return makeGeometry(ColumnId::GltfNodeIndexGeometries, vertexArray);
    }
    }

    raise("Unsupported geometry type.");
    return {};
}

model_ptr<Geometry> PartitionFeatureLayer::newGeometryView(
    GeomType geomType,
    uint32_t offset,
    uint32_t size,
    const model_ptr<Geometry>& base)
{
    if (geomType == GeomType::AABB || geomType == GeomType::GltfNodeIndex) {
        raise("Geometry views are only supported for point-buffer-backed geometries.");
    }
    if (base->geomType() == GeomType::AABB || base->geomType() == GeomType::GltfNodeIndex) {
        raise("Geometry views cannot reference AABB or GltfNodeIndex geometries.");
    }
    checkModelNodeIndex(geomViews_.size());
    geomViews_.emplace_back(geomType, offset, size, base->addr());
    return Geometry(
        &geomViews_.back(),
        shared_from_this(),
        {ColumnId::GeometryViews, (uint32_t)geomViews_.size() - 1},
        mpKey_);
}

model_ptr<SourceDataReferenceCollection> PartitionFeatureLayer::newSourceDataReferenceCollection(
    std::span<QualifiedSourceDataReference> list)
{
    auto& arena = sourceDataReferences_;
    const auto index = arena.size();
    const auto size = list.size();

    arena.insert(arena.end(), list.begin(), list.end());

    return {SourceDataReferenceCollection(
        index,
        size,
        shared_from_this(),
        ModelNodeAddress(
            ColumnId::SourceDataReferenceCollections,
            sourceDataAddressListToModelAddress(index, size)),
        mpKey_)};
}

model_ptr<Validity> PartitionFeatureLayer::newValidity()
{
    checkModelNodeIndex(impl_->validities_.size());
    impl_->validities_.emplace_back();
    return Validity(
        &impl_->validities_.back(),
        shared_from_this(),
        {ColumnId::Validities, (uint32_t)impl_->validities_.size() - 1},
        mpKey_);
}

model_ptr<MultiValidity>
PartitionFeatureLayer::newValidityCollection(size_t initialCapacity, bool fixedSize)
{
    auto validityArrId = newModelArray(arrayMemberStorage(), initialCapacity, fixedSize);
    return MultiValidity(
        shared_from_this(),
        {ColumnId::ValidityCollections, (uint32_t)validityArrId},
        mpKey_);
}

ModelNodeAddress PartitionFeatureLayer::materializeSimpleValidity(
    ModelNodeAddress simpleAddress,
    simfil::ArrayIndex ownerMembers,
    uint32_t ownerElementIndex,
    Validity::Direction direction)
{
    if (simpleAddress.column() != ColumnId::SimpleValidity) {
        raise("Cannot materialize non-simple validity node.");
    }
    auto memberAddress = arrayMemberStorage().at(ownerMembers, ownerElementIndex);
    if (!memberAddress) {
        raise("Simple validity owner slot could not be resolved.");
    }
    if (memberAddress->get().value_ != simpleAddress.value_) {
        raise("Simple validity owner slot no longer points at the expected simple validity.");
    }

    checkModelNodeIndex(impl_->validities_.size());
    impl_->validities_.emplace_back();
    auto upgradedAddress = ModelNodeAddress{
        ColumnId::Validities,
        static_cast<uint32_t>(impl_->validities_.size() - 1)};
    auto& upgraded = impl_->validities_.back();
    upgraded.direction_ = direction;
    memberAddress->get() = upgradedAddress;
    return upgradedAddress;
}

// Short aliases to keep resolve hook signatures compact.
using simfil::ModelNode;
using simfil::res::tag;

template <>
model_ptr<AttributeLayer>
resolveInternal(tag<AttributeLayer>, PartitionFeatureLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionFeatureLayer::ColumnId::AttributeLayers)
        raise("Cannot cast this node to an AttributeLayer.");
    return AttributeLayer(
        model.impl_->attrLayers_[node.addr().index()],
        model.shared_from_this(),
        node.addr(),
        model.mpKey_);
}

template <>
model_ptr<AttributeLayerList>
resolveInternal(tag<AttributeLayerList>, PartitionFeatureLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionFeatureLayer::ColumnId::AttributeLayerLists &&
        node.addr().column() != PartitionFeatureLayer::ColumnId::FeatureAttributeLayerListView)
        raise("Cannot cast this node to an AttributeLayerList.");
    return AttributeLayerList(
        node.addr().column() == PartitionFeatureLayer::ColumnId::AttributeLayerLists ?
            model.impl_->attrLayerLists_[node.addr().index()] :
            simfil::InvalidArrayIndex,
        model.shared_from_this(),
        node.addr(),
        model.mpKey_);
}

template <>
model_ptr<Attribute>
resolveInternal(tag<Attribute>, PartitionFeatureLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionFeatureLayer::ColumnId::Attributes)
        raise("Cannot cast this node to an Attribute.");
    return Attribute(
        &model.impl_->attributes_[node.addr().index()],
        model.shared_from_this(),
        node.addr(),
        model.mpKey_);
}

template <>
model_ptr<Feature>
resolveInternal(tag<Feature>, PartitionFeatureLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionFeatureLayer::ColumnId::Features) {
        raise("Cannot cast this node to a Feature.");
    }
    auto* complexData =
        const_cast<PartitionFeatureLayer&>(model).featureComplexDataOrNull(node.addr().index());
    model_ptr<Feature> result = Feature(
        model.impl_->features_[node.addr().index()],
        complexData,
        model.shared_from_this(),
        node.addr(),
        model.mpKey_);

    return result;
}

template <>
model_ptr<RelationArrayView>
resolveInternal(tag<RelationArrayView>, PartitionFeatureLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionFeatureLayer::ColumnId::FeatureRelationsView)
        raise("Cannot cast this node to a RelationArrayView.");

    auto result = RelationArrayView(model.shared_from_this(), node.addr(), model.mpKey_);
    return result;
}

model_ptr<FeatureId> PartitionFeatureLayer::resolveFeatureIdNode(ModelNode const& node) const
{
    switch (node.addr().column()) {
    case PartitionFeatureLayer::ColumnId::FeatureIds: {
        auto const featureIndex = node.addr().index();
        if (featureIndex >= impl_->features_.size()) {
            raiseFmt(
                "Cannot cast FeatureIds node {} to a FeatureId: feature index out of range ({} "
                "features).",
                featureIndex,
                impl_->features_.size());
        }
        auto const& featureData = impl_->features_.at(featureIndex);
        return FeatureId(
            FeatureId::Data{
                true,
                0,
                featureData.typeId_.typeId_,
                {simfil::ModelPool::ColumnId::Arrays,
                 static_cast<uint32_t>(featureData.idPartValues_)},
                simfil::StringPool::Empty},
            shared_from_this(),
            node.addr(),
            mpKey_);
    }
    case PartitionFeatureLayer::ColumnId::ExternalFeatureIds: {
        auto const featureIdIndex = node.addr().index();
        if (featureIdIndex >= featureIds_.size()) {
            raiseFmt(
                "Cannot cast ExternalFeatureIds node {} to a FeatureId: external feature-id index "
                "out of range ({} feature ids).",
                featureIdIndex,
                featureIds_.size());
        }
        return FeatureId(featureIds_.at(featureIdIndex), shared_from_this(), node.addr(), mpKey_);
    }
    default: raise("Cannot cast this node to a FeatureId.");
    }
}

template <>
model_ptr<Relation>
resolveInternal(tag<Relation>, PartitionFeatureLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionFeatureLayer::ColumnId::Relations)
        raise("Cannot cast this node to a Relation.");
    if (node.addr().index() >= model.impl_->relations_.size())
        raise("Relation index is out of range.");
    return Relation(
        &model.impl_->relations_[node.addr().index()],
        model.shared_from_this(),
        node.addr(),
        model.mpKey_);
}

template <>
model_ptr<ValidityReference>
resolveInternal(tag<ValidityReference>, PartitionFeatureLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionFeatureLayer::ColumnId::ValidityReferences ||
        node.addr().index() >= model.impl_->validityReferences_.size())
        raise("Invalid attribute validity reference.");
    return ValidityReference(
        model.impl_->validityReferences_.at(node.addr().index()),
        model.shared_from_this(),
        node.addr(),
        model.mpKey_);
}

template <>
model_ptr<RelationReference>
resolveInternal(tag<RelationReference>, PartitionFeatureLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionFeatureLayer::ColumnId::RelationReferences)
        raise("Cannot cast this node to a RelationReference.");
    if (node.addr().index() >= model.impl_->relations_.size())
        raise("RelationReference target index is out of range.");
    return RelationReference(model.shared_from_this(), node.addr(), model.mpKey_);
}

template <>
model_ptr<AttrPoint>
resolveInternal(tag<AttrPoint>, PartitionFeatureLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionFeatureLayer::ColumnId::AttrPoints) {
        raise("Cannot cast this node to an AttrPoint.");
    }
    (void)model.attrPointData(node.addr().index());
    return AttrPoint(model.shared_from_this(), node.addr(), model.mpKey_);
}

template <>
model_ptr<AttrPointArray>
resolveInternal(tag<AttrPointArray>, PartitionFeatureLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionFeatureLayer::ColumnId::AttrPointArrayView) {
        raise("Cannot cast this node to an AttrPointArray.");
    }
    (void)model.attrPointSequenceData(node.addr().index());
    return AttrPointArray(model.shared_from_this(), node.addr(), model.mpKey_);
}

template <>
model_ptr<AttrPointSequence>
resolveInternal(tag<AttrPointSequence>, PartitionFeatureLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionFeatureLayer::ColumnId::AttrPointSequences) {
        raise("Cannot cast this node to an AttrPointSequence.");
    }
    (void)model.attrPointSequenceData(node.addr().index());
    return AttrPointSequence(model.shared_from_this(), node.addr(), model.mpKey_);
}

template <>
model_ptr<AttrPointSequenceReference> resolveInternal(
    tag<AttrPointSequenceReference>,
    PartitionFeatureLayer const& model,
    ModelNode const& node)
{
    if (node.addr().column() != PartitionFeatureLayer::ColumnId::AttrPointSequenceReferences) {
        raise("Cannot cast this node to an AttrPointSequenceReference.");
    }
    (void)model.attrPointSequenceData(node.addr().index());
    return AttrPointSequenceReference(model.shared_from_this(), node.addr(), model.mpKey_);
}

template <>
model_ptr<AttrPointIndex>
resolveInternal(tag<AttrPointIndex>, PartitionFeatureLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionFeatureLayer::ColumnId::AttrPointIndexView) {
        raise("Cannot cast this node to an AttrPointIndex.");
    }
    if (node.addr().index() >= model.impl_->validities_.size() ||
        model.impl_->validities_.at(node.addr().index()).geomDescrType_ !=
            Validity::AttrPointIndexValidity)
    {
        raise("AttrPointIndex view does not reference an AttrPointIndex validity.");
    }
    return AttrPointIndex(model.shared_from_this(), node.addr(), model.mpKey_);
}

template <>
model_ptr<AttrPointIndexRange>
resolveInternal(tag<AttrPointIndexRange>, PartitionFeatureLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionFeatureLayer::ColumnId::AttrPointIndexRangeView) {
        raise("Cannot cast this node to an AttrPointIndexRange.");
    }
    if (node.addr().index() >= model.impl_->validities_.size() ||
        model.impl_->validities_.at(node.addr().index()).geomDescrType_ !=
            Validity::AttrPointIndexRangeValidity)
    {
        raise("AttrPointIndexRange view does not reference an AttrPointIndexRange validity.");
    }
    return AttrPointIndexRange(model.shared_from_this(), node.addr(), model.mpKey_);
}

model_ptr<PointNode> PartitionFeatureLayer::resolvePointNode(ModelNode const& node) const
{
    switch (node.addr().column()) {
    case PartitionFeatureLayer::ColumnId::Points:
        return PointNode(node, static_cast<simfil::ArrayIndex>(node.addr().index()), mpKey_);
    case PartitionFeatureLayer::ColumnId::ValidityPoints:
        return PointNode(node, &impl_->validities_.at(node.addr().index()), mpKey_);
    case PartitionFeatureLayer::ColumnId::GeometryPointView: return PointNode(node, mpKey_);
    default: raise("Cannot cast this node to a Point.");
    }
}

template <>
model_ptr<Validity>
resolveInternal(tag<Validity>, PartitionFeatureLayer const& model, ModelNode const& node)
{
    switch (node.addr().column()) {
    case PartitionFeatureLayer::ColumnId::MarkerValidityView:
        return Validity(node, model.mpKey_);
    case PartitionFeatureLayer::ColumnId::Validities: {
        auto const validityIndex = node.addr().index();
        if (validityIndex >= model.impl_->validities_.size()) {
            raiseFmt(
                "Cannot cast Validities node {} to a Validity: validity index out of range ({} "
                "validities).",
                validityIndex,
                model.impl_->validities_.size());
        }
        return Validity(
            &model.impl_->validities_.at(validityIndex),
            model.shared_from_this(),
            node.addr(),
            model.mpKey_);
    }
    case PartitionFeatureLayer::ColumnId::SimpleValidity: {
        auto const direction = static_cast<Validity::Direction>(node.addr().index());
        if (direction < Validity::Empty || direction > Validity::None) {
            raiseFmt(
                "Cannot cast this node to a Validity: invalid simple validity direction value {}.",
                node.addr().index());
        }
        return Validity(
            direction,
            model.shared_from_this(),
            node.addr(),
            node.runtimeData(),
            model.mpKey_);
    }
    default: raise("Cannot cast this node to a Validity.");
    }
}

tl::expected<void, simfil::Error>
PartitionFeatureLayer::resolve(const ModelNode& n, const simfil::Model::ResolveFn& cb) const
{
    // Merged views may return nodes copied from overlay tiles. Resolve those
    // through their owner instead of interpreting overlay addresses locally.
    if (auto owner = n.owningModel(); owner && owner.get() != this) {
        return owner->resolve(n, cb);
    }

    switch (n.addr().column()) {
    case ColumnId::Features: cb(*resolve<Feature>(n)); return {};
    case ColumnId::FeatureProperties: {
        auto rootResult = root(n.addr().index());
        if (!rootResult || !*rootResult) {
            raise("FeatureProperties index out of bounds.");
        }
        cb(Feature::FeaturePropertyView(resolve<Feature>(**rootResult), mpKey_));
        return {};
    }
    case ColumnId::FeatureRelationsView: cb(*resolve<RelationArrayView>(n)); return {};
    case ColumnId::FeatureGeometryCollectionView: cb(*resolve<GeometryCollection>(n)); return {};
    case ColumnId::FeatureGeometryArrayView: cb(*resolve<GeometryArrayView>(n)); return {};
    case ColumnId::FeatureAttributeLayerListView: cb(*resolve<AttributeLayerList>(n)); return {};
    case ColumnId::FeatureIds:
    case ColumnId::ExternalFeatureIds: cb(*resolve<FeatureId>(n)); return {};
    case ColumnId::Attributes: cb(*resolve<Attribute>(n)); return {};
    case ColumnId::AttributeLayers: cb(*resolve<AttributeLayer>(n)); return {};
    case ColumnId::AttributeLayerLists: cb(*resolve<AttributeLayerList>(n)); return {};
    case ColumnId::Relations: cb(*resolve<Relation>(n)); return {};
    case ColumnId::ValidityReferences: cb(*resolve<ValidityReference>(n)); return {};
    case ColumnId::RelationReferences: cb(*resolve<RelationReference>(n)); return {};
    case ColumnId::AttrPoints: cb(*resolve<AttrPoint>(n)); return {};
    case ColumnId::AttrPointSequences: cb(*resolve<AttrPointSequence>(n)); return {};
    case ColumnId::AttrPointArrayView: cb(*resolve<AttrPointArray>(n)); return {};
    case ColumnId::AttrPointSequenceReferences:
        cb(*resolve<AttrPointSequenceReference>(n));
        return {};
    case ColumnId::AttrPointIndexView: cb(*resolve<AttrPointIndex>(n)); return {};
    case ColumnId::AttrPointIndexRangeView: cb(*resolve<AttrPointIndexRange>(n)); return {};
    case ColumnId::Points: cb(*resolve<PointNode>(n)); return {};
    case ColumnId::PointBuffers:
    case ColumnId::PointBuffersView: cb(*resolve<PointBufferNode>(n)); return {};
    case ColumnId::GeometryPointView: cb(*resolve<PointNode>(n)); return {};
    case ColumnId::PointGeometries:
    case ColumnId::LineGeometries:
    case ColumnId::PolygonGeometries:
    case ColumnId::MeshGeometries:
    case ColumnId::AabbGeometries:
    case ColumnId::GltfNodeIndexGeometries:
    case ColumnId::GeometryViews: cb(*resolve<Geometry>(n)); return {};
    case ColumnId::GeometryCollections: cb(*resolve<GeometryCollection>(n)); return {};
    case ColumnId::GeometryArrayView: cb(*resolve<GeometryArrayView>(n)); return {};
    case ColumnId::GeometryBoundsInfoView: cb(*resolve<BoundsInfoNode>(n)); return {};
    case ColumnId::GeometryBoundsPolygonCoordinatesView:
        cb(*resolve<BoundsPolygonCoordinatesNode>(n));
        return {};
    case ColumnId::GeometryBoundsRingView: cb(*resolve<BoundsRingNode>(n)); return {};
    case ColumnId::Polygon: cb(*resolve<PolygonNode>(n)); return {};
    case ColumnId::Mesh: cb(*resolve<MeshNode>(n)); return {};
    case ColumnId::MeshTriangleCollection: cb(*resolve<MeshTriangleCollectionNode>(n)); return {};
    case ColumnId::MeshTriangleLinearRing: cb(*resolve<LinearRingNode>(n)); return {};
    case ColumnId::LinearRing: cb(*resolve<LinearRingNode>(n)); return {};
    case ColumnId::SourceDataReferenceCollections:
        cb(*resolve<SourceDataReferenceCollection>(n));
        return {};
    case ColumnId::SourceDataReferences: cb(*resolve<SourceDataReferenceItem>(n)); return {};
    case ColumnId::Validities:
    case ColumnId::MarkerValidityView:
    case ColumnId::SimpleValidity: cb(*resolve<Validity>(n)); return {};
    case ColumnId::ValidityPoints: cb(*resolve<PointNode>(n)); return {};
    case ColumnId::ValidityCollections: cb(*resolve<MultiValidity>(n)); return {};
    }

    return ModelPool::resolve(n, cb);
}

tl::expected<PartitionFeatureLayer::QueryResult, simfil::Error> PartitionFeatureLayer::evaluate(
    std::string_view query,
    ModelNode const& node,
    bool anyMode,
    bool autoWildcard)
{
    auto const rewriteMode = autoWildcard && node.schema() != simfil::NoTypeId ?
        simfil::RewriteMode::Schema :
        simfil::RewriteMode::None;
    simfil::CompileOptions options{
        .any = anyMode,
        .rewriteMode = rewriteMode,
        .rootSchema = node.schemaType(),
    };
    auto ast = impl_->compiledExpression(query, options);
    if (!ast) {
        return tl::unexpected(ast.error());
    }

    // Environment traces and warnings are evaluation-local observable state.
    // Serialize this legacy tile API; filter workers use independent evaluators.
    std::lock_guard lock(impl_->expressionEvaluationMutex_);
    impl_->expressionEnvironment_->warnings.clear();
    impl_->expressionEnvironment_->traces.clear();
    simfil::BoundExpression expression(*ast, *impl_->expressionEnvironment_);
    QueryResult result;
    PointQueryError::Capture pointErrors;
    auto values = expression.eval(node, &result.diagnostics);
    try {
        pointErrors.rethrowIfFailed();
    }
    catch (PointQueryError const& e) {
        impl_->expressionEnvironment_->traces.clear();
        return tl::unexpected(simfil::Error(simfil::Error::RuntimeError, e.what()));
    }
    if (!values) {
        impl_->expressionEnvironment_->traces.clear();
        return tl::unexpected(values.error());
    }
    result.values = std::move(*values);
    result.traces = std::move(impl_->expressionEnvironment_->traces);
    impl_->expressionEnvironment_->traces.clear();
    return result;
}

tl::expected<PartitionFeatureLayer::QueryResult, simfil::Error>
PartitionFeatureLayer::evaluate(std::string_view query, bool anyMode, bool autoWildcard)
{
    auto rootResult = root(0);
    if (!rootResult) {
        return tl::unexpected(rootResult.error());
    }
    return evaluate(query, **rootResult, anyMode, autoWildcard);
}

tl::expected<std::vector<simfil::Diagnostics::Message>, simfil::Error> PartitionFeatureLayer::
    collectQueryDiagnostics(std::string_view query, const simfil::Diagnostics& diag, bool anyMode)
{
    auto rootResult = root(0);
    auto rootSchema = rootResult && *rootResult ?
        (*rootResult)->schemaType() :
        simfil::SchemaType{};
    simfil::CompileOptions options{
        .any = anyMode,
        .rewriteMode = !rootSchema ? simfil::RewriteMode::None : simfil::RewriteMode::Schema,
        .rootSchema = rootSchema,
    };
    auto ast = impl_->compiledExpression(query, options);
    if (!ast) {
        return tl::unexpected(ast.error());
    }
    return simfil::diagnostics(diag);
}

tl::expected<std::vector<simfil::CompletionCandidate>, simfil::Error>
PartitionFeatureLayer::complete(
    std::string_view query,
    int point,
    ModelNode const& node,
    simfil::CompletionOptions const& opts)
{
    auto completionStrings = std::make_shared<simfil::StringPool>(*strings());
    auto completionEnv =
        Impl::makeSchemaAwareEnvironment(std::move(completionStrings), impl_->layerSchema_);
    return simfil::complete(*completionEnv, query, point, node, opts);
}

void PartitionFeatureLayer::setIdPrefix(const KeyValueViewPairs& prefix)
{
    // The prefix must be set, before any feature is added.
    if (numRoots() > 0)
        throw std::runtime_error("Cannot set feature id prefix after a feature was added.");

    // Check that the prefix is compatible with all primary id composites.
    // The primary id composition is the first one in the list.
    for (auto const& name : layerInfo_->layerSchema()->featureTypes()) {
        auto featureType = layerInfo_->getTypeInfo(name);
        for (auto candidateComposition : featureType.compositions()) {
            std::string error;
            auto compositionMatched =
                candidateComposition.matches(0, prefix, prefix.size(), false, &error);
            if (!compositionMatched) {
                raise(fmt::format(
                    "Tile feature ID prefix is not compatible with an id composite in type {}: {}",
                    featureType.name(),
                    error));
            }
            break;
        }
    }

    auto idPrefix = newObject(prefix.size(), true);
    for (auto const& [k, v] : prefix) {
        auto&& kk = k;
        std::visit([&](auto&& x) { idPrefix->addField(kk, x); }, v);
    }
    impl_->featureIdPrefix_ = idPrefix->addr();
}

PartitionFeatureLayer::Iterator PartitionFeatureLayer::begin() const
{
    return PartitionFeatureLayer::Iterator{*this, 0};
}

PartitionFeatureLayer::Iterator PartitionFeatureLayer::end() const
{
    return PartitionFeatureLayer::Iterator{*this, size()};
}

tl::expected<void, simfil::Error> PartitionFeatureLayer::write(std::ostream& outputStream)
{
    PartitionLayer::write(outputStream);
    bitsery::Serializer<bitsery::OutputStreamAdapter> s(outputStream);
    impl_->readWrite(s);
    readWriteCommonColumns(s);
    return ModelPool::write(outputStream);
}

nlohmann::json PartitionFeatureLayer::toJson() const
{
    auto result = nlohmann::json::object();

    result["type"] = "FeatureCollection";
    result["partition"] = partitionId_.toJson();
    if (partitionId_.kind() == PartitionKind::Tile)
        result["mapgetTileId"] = partitionId_.value();
    result["mapId"] = mapId_;
    result["mapgetLayerId"] = layerInfo_->layerId_;
    result["geometryAnchor"] =
        {impl_->geometryAnchor_.x, impl_->geometryAnchor_.y, impl_->geometryAnchor_.z};

    if (impl_->glbAttachmentName_) {
        result["glbAttachmentName"] = *impl_->glbAttachmentName_;
    }

    // Preserve the binary timestamp representation exactly in strict JSON.
    result["timestamp"] =
        std::chrono::duration_cast<std::chrono::microseconds>(timestamp_.time_since_epoch())
            .count();

    // Add TTL if set (in milliseconds)
    if (ttl_)
        result["ttl"] = ttl_->count();

    addDiagnosticsToJson(result);

    // Add features
    auto features = nlohmann::json::array();
    for (auto f : *this)
        features.push_back(f->toJson());
    result["features"] = features;

    if (!impl_->attrPointSequences_.empty()) {
        auto sequences = nlohmann::json::array();
        for (uint32_t index = 0; index < numAttrPointSequences(); ++index) {
            sequences.push_back(attrPointSequenceAt(index)->toJson());
        }
        result["attrPointSequences"] = std::move(sequences);
    }

    return result;
}

void PartitionFeatureLayer::validateSchema() const
{
    if (!layerInfo_ || !layerInfo_->layerSchema()) {
        raise("PartitionFeatureLayer::validateSchema: layer has no featureModelSchema.");
    }

    nlohmann::json_schema::json_validator validator;
    validator.set_root_schema(layerInfo_->layerSchema()->toJsonSchema());
    for (auto const& feature : *this) {
        validator.validate(feature->toJson());
    }
}

std::vector<std::string> PartitionFeatureLayer::checkForErrors() const
{
    auto errors = ModelPool::checkForErrors();
    if (impl_->featureHashIndex_.size() != impl_->features_.size())
        errors.emplace_back("Feature ID index entry count does not match feature count.");

    // Full identity validation can resolve nodes; binary construction checks index structure
    // and explicit types directly, before shared node ownership exists.
    for (uint32_t i = 0; i < impl_->features_.size(); ++i) {
        try {
            auto feature = resolve<Feature>(ModelNodeAddress{ColumnId::Features, i});
            auto id = feature->id();
            auto parts = id->keyValuePairs();
            if (!layerInfo_->validFeatureId(id->typeId(), parts, true)) {
                errors.emplace_back(fmt::format("Invalid feature ID at feature {}.", i));
                continue;
            }
            (void)checkedContainerSchema(
                feature->schema(),
                featureSchemaId(id->typeId()),
                simfil::ValueType::Object);
            auto const& composition = getPrimaryIdComposition(id->typeId());
            auto requiredParts = stripOptionalIdParts(parts, composition);
            auto hash = static_cast<uint32_t>(Hash().mix(id->typeId()).mix(requiredParts).value());
            auto const [begin, end] = impl_->featureHashIndex_.equal_range(hash);
            size_t references = 0;
            for (auto entry = begin; entry != end; ++entry) {
                if (entry->second.value_ == feature->addr().value_) {
                    ++references;
                }
                // Report each duplicate pair once, while allowing unrelated identities with equal
                // hashes.
                else if (entry->second.index() > i) {
                    auto otherId = resolve<Feature>(entry->second)->id();
                    if (otherId->typeId() == id->typeId() &&
                        stripOptionalIdParts(otherId->keyValuePairs(), composition) ==
                            requiredParts)
                    {
                        errors.emplace_back(fmt::format(
                            "Duplicate feature ID '{}' at features {} and {}.",
                            id->toString(),
                            i,
                            entry->second.index()));
                    }
                }
            }
            // This also detects missing entries, duplicated addresses, and hashes that disagree
            // with storage.
            if (references != 1) {
                errors.emplace_back(fmt::format(
                    "Feature ID index must reference feature {} exactly once under its correct "
                    "hash.",
                    i));
            }
        }
        catch (std::exception const& error) {
            errors
                .emplace_back(fmt::format("Invalid feature ID at feature {}: {}", i, error.what()));
        }
    }
    return errors;
}

simfil::model_ptr<LayerSchema> PartitionFeatureLayer::layerSchema() const
{
    return impl_->layerSchema_;
}

void PartitionFeatureLayer::rebindSchema(std::shared_ptr<LayerInfo> const& info)
{
    if (!info || !info->schemaOwner() || info->layerId_ != layerInfo_->layerId_ ||
        info->type_ != layerInfo_->type_ || info->partitionKind_ != layerInfo_->partitionKind_)
        throw std::invalid_argument(
            "Schema composition cannot change a partition's layer identity.");
    if (info->schemaOwner()->schemaId() == schemaId()) {
        setLayerInfo(info);
        return;
    }
    if (!hasDirectSchemaPool(schemaId()))
        throw std::invalid_argument("Native feature model does not match its schema header.");
    auto owner = info->schemaOwner();
    (void)owner->schemaRemap(schemaId());

    std::vector<simfil::TypeId> featureTypes;
    featureTypes.reserve(impl_->features_.size());
    for (auto const& feature : impl_->features_) {
        auto id = owner->remapSchema(schemaId(), feature.typeId_.schemaId_);
        if (id != simfil::NoTypeId && !owner->schemaType(id).hasAffinity(simfil::ValueType::Object))
            throw std::invalid_argument("Composed feature type must remain an object.");
        featureTypes.push_back(id);
    }
    auto layerSchema = info->layerSchema();
    auto environment = Impl::makeSchemaAwareEnvironment(strings(), layerSchema);

    // All throwing validation/allocation precedes committing the custom feature
    // column. The common remapper handles object/array/scalar types transactionally.
    remapSchemas(
        owner,
        [owner](simfil::SchemaType const& reference)
        {
            return reference ?
                owner
                    ->schemaType(owner->remapSchema(reference.pool()->identity(), reference.id())) :
                simfil::SchemaType{};
        });
    for (size_t i = 0; i < featureTypes.size(); ++i)
        impl_->features_.at(i).typeId_.schemaId_ = featureTypes[i];
    layerInfo_ = info;
    setSchemaResolver({});
    impl_->layerSchema_ = std::move(layerSchema);
    impl_->expressionEnvironment_ = std::move(environment);
    impl_->expressionCache_.clear();
}

simfil::TypeId PartitionFeatureLayer::featureSchemaId(std::string_view featureType) const
{
    return impl_->layerSchema_ ? impl_->layerSchema_->featureSchema(featureType) : simfil::NoTypeId;
}

simfil::TypeId PartitionFeatureLayer::featurePropertiesSchemaId(std::string_view featureType) const
{
    return impl_->layerSchema_ ?
        impl_->layerSchema_->featurePropertiesSchema(featureType) :
        simfil::NoTypeId;
}

simfil::TypeId PartitionFeatureLayer::attributeLayerMapSchemaId(std::string_view featureType) const
{
    return impl_->layerSchema_ ?
        impl_->layerSchema_->attributeLayerMapSchema(featureType) :
        simfil::NoTypeId;
}

simfil::TypeId PartitionFeatureLayer::schemaIdForKey(std::string_view key) const
{
    return impl_->layerSchema_ ? impl_->layerSchema_->schemaId(key) : simfil::NoTypeId;
}

simfil::TypeId PartitionFeatureLayer::childSchemaId(
    simfil::TypeId parent,
    std::string_view fieldName,
    std::optional<simfil::SchemaType::Kind> preferredKind) const
{
    return impl_->layerSchema_ ?
        impl_->layerSchema_->childSchema(parent, fieldName, preferredKind) :
        simfil::NoTypeId;
}

simfil::TypeId PartitionFeatureLayer::childSchemaId(
    simfil::TypeId parent,
    simfil::StringId field,
    std::optional<simfil::SchemaType::Kind> preferredKind) const
{
    if (!impl_->layerSchema_) {
        return simfil::NoTypeId;
    }
    auto fieldName = strings()->resolve(field);
    return fieldName ?
        impl_->layerSchema_->childSchema(parent, *fieldName, preferredKind) :
        simfil::NoTypeId;
}

void PartitionFeatureLayer::applyObjectSchema(simfil::Object& object, simfil::TypeId schemaId) const
{
    if (object.owningModel().get() != this)
        throw std::invalid_argument("Cannot bind a foreign object to this partition's schema.");
    auto target = checkedContainerSchema(object.schema(), schemaId, simfil::ValueType::Object);
    if (target == object.schema())
        return;
    if (auto result = object.setSchema(target); !result)
        raise(result.error().message);
}

void PartitionFeatureLayer::applyArraySchema(simfil::Array& array, simfil::TypeId schemaId) const
{
    if (array.owningModel().get() != this)
        throw std::invalid_argument("Cannot bind a foreign array to this partition's schema.");
    auto target = checkedContainerSchema(array.schema(), schemaId, simfil::ValueType::Array);
    if (target == array.schema())
        return;
    if (auto result = array.setSchema(target); !result)
        raise(result.error().message);
}

simfil::TypeId PartitionFeatureLayer::checkedContainerSchema(
    simfil::TypeId concrete,
    simfil::TypeId declared,
    simfil::ValueType type) const
{
    auto const& graph = layerInfo_->schemaOwner();
    for (auto id : {concrete, declared}) {
        if (id == simfil::NoTypeId)
            continue;
        auto schemaType = graph->schemaType(id);
        if (!schemaType || !schemaType.hasAffinity(type))
            throw std::invalid_argument(
                "Container schema is absent or has incompatible structure.");
    }
    if (declared == simfil::NoTypeId || concrete == declared)
        return concrete;
    if (concrete == simfil::NoTypeId)
        return declared;

    // Accept explicit alternatives, not guessed structural subtyping. A broad parent must not
    // erase an exact producer binding, but an unrelated numeric ID is not a valid refinement.
    std::vector<simfil::TypeId> pending{declared};
    std::set<simfil::TypeId> visited;
    while (!pending.empty()) {
        auto id = pending.back();
        pending.pop_back();
        if (id == concrete)
            return concrete;
        if (!visited.insert(id).second)
            continue;
        auto schemaType = graph->schemaType(id);
        if (!schemaType)
            continue;
        auto kind = simfil::SchemaType::kindNameId(schemaType.kind());
        if (kind == simfil::StringPool::SchemaUnknown || kind == simfil::StringPool::SchemaAny)
            return concrete;
        if (schemaType.composition() == simfil::SchemaType::Composition::AnyOf ||
            schemaType.composition() == simfil::SchemaType::Composition::OneOf)
        {
            auto alternatives = schemaType.alternatives();
            pending.insert(pending.end(), alternatives.begin(), alternatives.end());
        }
    }
    throw std::invalid_argument(
        "Concrete container schema is not an alternative of its parent declaration.");
}

nlohmann::json PartitionFeatureLayer::serializationSizeStats() const
{
    auto featureLayer = nlohmann::json::object();

    featureLayer["features"] = impl_->features_.byte_size();
    featureLayer["feature-complex-data"] = impl_->complexFeatureData_.byte_size();
    featureLayer["feature-complex-data-refs"] = impl_->complexFeatureDataRefs_.byte_size();
    featureLayer["attributes"] = impl_->attributes_.byte_size();
    featureLayer["validity-references"] = impl_->validityReferences_.byte_size();
    featureLayer["validities"] = impl_->validities_.byte_size();
    featureLayer["feature-ids"] = featureIds_.byte_size();
    featureLayer["attribute-layers"] = impl_->attrLayers_.byte_size();
    featureLayer["attribute-layer-lists"] = impl_->attrLayerLists_.byte_size();
    featureLayer["relations"] = impl_->relations_.byte_size();
    featureLayer["attr-points"] = impl_->attrPoints_.byte_size();
    featureLayer["attr-point-sequences"] = impl_->attrPointSequences_.byte_size();
    featureLayer["feature-hash-index"] = impl_->featureHashIndex_.size() * 8ULL;
    featureLayer["point-geometries"] = 0;
    featureLayer["geometries"] = geomViews_.byte_size();
    featureLayer["geometry-source-data-references"] = geomSourceDataRefs_.byte_size();
    featureLayer["geometry-name-indices"] = geomNameIndices_.byte_size();
    featureLayer["geometry-names"] = std::accumulate(
        geometryNames_.begin(),
        geometryNames_.end(),
        size_t{0},
        [](size_t total, std::string const& name) { return total + name.size(); });
    featureLayer["geometry-views"] = geomViews_.byte_size();
    featureLayer["polygon-ring-start-refs"] = polygonRingStartRefs_.byte_size();
    featureLayer["polygon-ring-starts"] = polygonRingStarts_.byte_size();
    featureLayer["point-buffers"] = pointBuffers_.byte_size();
    featureLayer["source-data-references"] = sourceDataReferences_.byte_size();
    featureLayer["glb-attachment-present"] = impl_->glbAttachmentName_.has_value();
    featureLayer["glb-attachment-name"] = impl_->glbAttachmentName_ ?
        impl_->glbAttachmentName_->size() :
        0;

    auto singletonStatsToJson = [](auto const& stats)
    {
        return nlohmann::json::object({
            {"handles", stats.handleCount},
            {"occupied", stats.occupiedCount},
            {"empty", stats.emptyCount},
            {"singleton-storage-bytes", stats.singletonStorageBytes},
            {"hypothetical-regular-bytes", stats.hypotheticalRegularBytes},
            {"estimated-saved-bytes", stats.estimatedSavedBytes},
        });
    };

    auto pointBufferSingletonStats = pointBuffers_.singleton_stats();
    auto objectMemberSingletonStats = objectMemberStorage().singleton_stats();
    auto arrayMemberSingletonStats = arrayMemberStorage().singleton_stats();
    auto arrayArenaSingletons = nlohmann::json::object({
        {"point-buffers", singletonStatsToJson(pointBufferSingletonStats)},
        {"object-members", singletonStatsToJson(objectMemberSingletonStats)},
        {"array-members", singletonStatsToJson(arrayMemberSingletonStats)},
    });

    auto geometryUsage = nlohmann::json::object({
        {"total", 0},
        {"base", 0},
        {"view", 0},
        {"with-source-data-references", 0},
        {"base-vertex-buffer-allocated", 0},
        {"by-type",
         nlohmann::json::object({
             {"points", 0},
             {"line", 0},
             {"polygon", 0},
             {"mesh", 0},
             {"aabb", 0},
             {"gltf-node-index", 0},
         })},
        {"base-by-type",
         nlohmann::json::object({
             {"points", 0},
             {"line", 0},
             {"polygon", 0},
             {"mesh", 0},
             {"aabb", 0},
             {"gltf-node-index", 0},
         })},
        {"view-by-type",
         nlohmann::json::object({
             {"points", 0},
             {"line", 0},
             {"polygon", 0},
             {"mesh", 0},
             {"aabb", 0},
             {"gltf-node-index", 0},
         })},
    });

    auto validityUsage = nlohmann::json::object({
        {"total", 0},
        {"simple-column", 0},
        {"direction-only", 0},
        {"with-direction", 0},
        {"with-geometry-name", 0},
        {"with-feature-id", 0},
        {"simple-geometry-with-address", 0},
        {"by-direction",
         nlohmann::json::object({
             {"empty", 0},
             {"positive", 0},
             {"negative", 0},
             {"both", 0},
             {"none", 0},
         })},
        {"by-geometry-description",
         nlohmann::json::object({
             {"none", 0},
             {"simple-geometry", 0},
             {"offset-point", 0},
             {"offset-range", 0},
         })},
        {"by-offset-type",
         nlohmann::json::object({
             {"invalid", 0},
             {"geo-pos", 0},
             {"buffer", 0},
             {"relative-length", 0},
             {"metric-length", 0},
         })},
    });

    auto increment = [](nlohmann::json& obj, std::string_view key)
    {
        obj[std::string(key)] = obj[std::string(key)].get<int64_t>() + 1;
    };

    std::unordered_set<uint32_t> countedGeometryAddresses;
    auto countGeometryAddress = [&](auto&& self, simfil::ModelNodeAddress geometryAddress) -> void
    {
        if (!geometryAddress) {
            return;
        }

        if (geometryAddress.column() == ColumnId::GeometryCollections) {
            auto collection = resolve<GeometryCollection>(geometryAddress);
            if (!collection) {
                return;
            }
            collection->forEachGeometry(
                [&](auto&& geometry)
                {
                    self(self, geometry->addr());
                    return true;
                });
            return;
        }

        if (!isBaseGeometryColumn(geometryAddress.column()) &&
            geometryAddress.column() != ColumnId::GeometryViews)
        {
            return;
        }

        if (!countedGeometryAddresses.insert(geometryAddress.value_).second) {
            return;
        }

        auto geometryType = geometryAddress.column() == ColumnId::GeometryViews ?
            geomViews_.at(geometryAddress.index()).type_ :
            geometryTypeForColumn(geometryAddress.column());
        auto typeKey = geometryTypeName(geometryType);

        increment(geometryUsage, "total");
        increment(geometryUsage["by-type"], typeKey);
        if (geometrySourceDataReferences(geometryAddress)) {
            increment(geometryUsage, "with-source-data-references");
        }

        if (geometryAddress.column() == ColumnId::GeometryViews) {
            increment(geometryUsage, "view");
            increment(geometryUsage["view-by-type"], typeKey);
            return;
        }

        increment(geometryUsage, "base");
        increment(geometryUsage["base-by-type"], typeKey);
        increment(geometryUsage, "base-vertex-buffer-allocated");
    };

    // Geometry counts cover distinct addresses directly attached to features;
    // they are not a census of every allocated buffer or validity-only geometry.
    for (auto const& feature : *this) {
        if (auto geometry = feature->geomOrNull()) {
            geometry->forEachGeometry(
                [&](auto&& geometryEntry)
                {
                    countGeometryAddress(countGeometryAddress, geometryEntry->addr());
                    return true;
                });
        }
    }

    for (auto const& validity : impl_->validities_) {
        increment(validityUsage, "total");

        switch (validity.direction_) {
        case Validity::Empty: increment(validityUsage["by-direction"], "empty"); break;
        case Validity::Positive: increment(validityUsage["by-direction"], "positive"); break;
        case Validity::Negative: increment(validityUsage["by-direction"], "negative"); break;
        case Validity::Both: increment(validityUsage["by-direction"], "both"); break;
        case Validity::None: increment(validityUsage["by-direction"], "none"); break;
        }

        if (validity.direction_ != Validity::Empty) {
            increment(validityUsage, "with-direction");
        }
        if (validity.referencedGeometryName_ != 0) {
            increment(validityUsage, "with-geometry-name");
        }
        if (validity.featureAddress_) {
            increment(validityUsage, "with-feature-id");
        }

        switch (validity.geomDescrType_) {
        case Validity::NoGeometry:
            increment(validityUsage["by-geometry-description"], "none");
            break;
        case Validity::SimpleGeometry:
            increment(validityUsage["by-geometry-description"], "simple-geometry");
            if (validity.geomDescr_.simpleGeometry_) {
                increment(validityUsage, "simple-geometry-with-address");
            }
            break;
        case Validity::OffsetPointValidity:
            increment(validityUsage["by-geometry-description"], "offset-point");
            break;
        case Validity::OffsetRangeValidity:
            increment(validityUsage["by-geometry-description"], "offset-range");
            break;
        case Validity::FeatureTransition:
            increment(validityUsage["by-geometry-description"], "feature-transition");
            break;
        case Validity::AttrPointIndexValidity:
            increment(validityUsage["by-geometry-description"], "attr-point-index");
            break;
        case Validity::AttrPointIndexRangeValidity:
            increment(validityUsage["by-geometry-description"], "attr-point-index-range");
            break;
        }

        switch (validity.geomOffsetType_) {
        case Validity::InvalidOffsetType:
            increment(validityUsage["by-offset-type"], "invalid");
            break;
        case Validity::GeoPosOffset: increment(validityUsage["by-offset-type"], "geo-pos"); break;
        case Validity::BufferOffset: increment(validityUsage["by-offset-type"], "buffer"); break;
        case Validity::RelativeLengthOffset:
            increment(validityUsage["by-offset-type"], "relative-length");
            break;
        case Validity::MetricLengthOffset:
            increment(validityUsage["by-offset-type"], "metric-length");
            break;
        }

        if (validity.direction_ != Validity::Empty &&
            validity.geomDescrType_ == Validity::NoGeometry &&
            validity.geomOffsetType_ == Validity::InvalidOffsetType &&
            validity.referencedGeometryName_ == 0 && !validity.featureAddress_)
        {
            increment(validityUsage, "direction-only");
        }
    }

    auto countSimpleValidity = [&](Validity::Direction direction)
    {
        increment(validityUsage, "total");
        increment(validityUsage, "simple-column");

        switch (direction) {
        case Validity::Empty: increment(validityUsage["by-direction"], "empty"); break;
        case Validity::Positive: increment(validityUsage["by-direction"], "positive"); break;
        case Validity::Negative: increment(validityUsage["by-direction"], "negative"); break;
        case Validity::Both: increment(validityUsage["by-direction"], "both"); break;
        case Validity::None: increment(validityUsage["by-direction"], "none"); break;
        }
        if (direction != Validity::Empty) {
            increment(validityUsage, "with-direction");
        }

        increment(validityUsage["by-geometry-description"], "none");
        increment(validityUsage["by-offset-type"], "invalid");
        increment(validityUsage, "direction-only");
    };

    std::unordered_set<uint32_t> seenValidityCollections;
    auto collectSimpleValidities = [&](simfil::ModelNodeAddress const& validityCollectionAddress)
    {
        if (!validityCollectionAddress) {
            return;
        }
        if (!seenValidityCollections.insert(validityCollectionAddress.value_).second) {
            return;
        }

        auto collection = resolve<MultiValidity>(validityCollectionAddress);
        if (!collection) {
            return;
        }

        for (auto const& validity : *collection) {
            auto const validityAddress = validity->addr();
            if (validityAddress.column() != ColumnId::SimpleValidity) {
                continue;
            }
            if (validityAddress.index() > static_cast<uint32_t>(Validity::None)) {
                continue;
            }
            countSimpleValidity(static_cast<Validity::Direction>(validityAddress.index()));
        }
    };

    for (auto const& attribute : impl_->attributes_) {
        collectSimpleValidities(attribute.validities_);
    }
    for (auto const& relation : impl_->relations_) {
        collectSimpleValidities(relation.sourceValidity_);
        collectSimpleValidities(relation.targetValidity_);
    }

    int64_t featureLayerTotal = 0;
    for (const auto& [_, value] : featureLayer.items()) {
        if (value.is_number_integer())
            featureLayerTotal += value.get<int64_t>();
    }

    auto modelStats = ModelPool::serializationSizeStats();
    auto modelPool = nlohmann::json::object({
        {"roots", static_cast<int64_t>(modelStats.rootsBytes)},
        {"int64", static_cast<int64_t>(modelStats.int64Bytes)},
        {"double", static_cast<int64_t>(modelStats.doubleBytes)},
        {"string-data", static_cast<int64_t>(modelStats.stringDataBytes)},
        {"string-ranges", static_cast<int64_t>(modelStats.stringRangeBytes)},
        {"object-members", static_cast<int64_t>(modelStats.objectMemberBytes)},
        {"array-members", static_cast<int64_t>(modelStats.arrayMemberBytes)},
    });

    int64_t modelPoolTotal = static_cast<int64_t>(modelStats.totalBytes());

    return {
        {"feature-layer", featureLayer},
        {"geometry-usage", geometryUsage},
        {"validity-usage", validityUsage},
        {"array-arena-singletons", arrayArenaSingletons},
        {"model-pool", modelPool},
        {"feature-layer-total-bytes", featureLayerTotal},
        {"model-pool-total-bytes", modelPoolTotal},
        {"total-bytes", featureLayerTotal + modelPoolTotal}};
}

MemoryUsageBreakdown PartitionFeatureLayer::memoryUsage() const
{
    auto result = PartitionFeatureModelLayerBase::memoryUsage();
    result.add(
        "feature-layer-object",
        {
            sizeof(PartitionFeatureLayer) - sizeof(PartitionFeatureModelLayerBase),
            sizeof(PartitionFeatureLayer) - sizeof(PartitionFeatureModelLayerBase),
        });
    result.add("feature-layer-impl", {sizeof(Impl), sizeof(Impl)});
    result.add("feature-layer.features", impl_->features_.memory_usage());
    result.add("feature-layer.complex-data", impl_->complexFeatureData_.memory_usage());
    result.add("feature-layer.complex-data-refs", impl_->complexFeatureDataRefs_.memory_usage());
    result.add("feature-layer.attributes", impl_->attributes_.memory_usage());
    result.add("feature-layer.validity-references", impl_->validityReferences_.memory_usage());
    result.add("feature-layer.validities", impl_->validities_.memory_usage());
    result.add("feature-layer.attribute-layers", impl_->attrLayers_.memory_usage());
    result.add("feature-layer.attribute-layer-lists", impl_->attrLayerLists_.memory_usage());
    result.add("feature-layer.relations", impl_->relations_.memory_usage());
    result.add("feature-layer.attr-points", impl_->attrPoints_.memory_usage());
    result.add("feature-layer.attr-point-sequences", impl_->attrPointSequences_.memory_usage());
    auto const& index = impl_->featureHashIndex_;
    auto const entryBytes = index.size() * sizeof(decltype(Impl::featureHashIndex_)::value_type);
    // Account for buckets and per-node links/hash storage; allocator bookkeeping is not observable.
    result.add(
        "feature-layer.feature-hash-index",
        {entryBytes,
         entryBytes + index.size() * 2 * sizeof(void*) + index.bucket_count() * sizeof(void*)});
    if (impl_->glbAttachmentName_) {
        result.add(
            "feature-layer.glb-attachment-name",
            stringMemoryUsage(*impl_->glbAttachmentName_));
    }
    result.add("feature-layer.expression-cache", impl_->expressionCache_.memoryUsage());
    return result;
}

size_t PartitionFeatureLayer::size() const
{
    return numRoots();
}

uint64_t PartitionFeatureLayer::numVertices() const
{
    return geometryVertexCount();
}

model_ptr<Feature> PartitionFeatureLayer::at(size_t i) const
{
    auto rootResult = root(i);
    if (!rootResult)
        return {};
    return resolve<Feature>(**rootResult);
}

model_ptr<Feature>
PartitionFeatureLayer::find(const std::string_view& type, const KeyValueViewPairs& queryIdParts)
    const
{
    auto const& primaryIdComposition = getPrimaryIdComposition(type);
    auto queryIdPartsStripped = stripOptionalIdParts(queryIdParts, primaryIdComposition);
    auto hash = static_cast<uint32_t>(Hash().mix(type).mix(queryIdPartsStripped).value());

    auto const [begin, end] = impl_->featureHashIndex_.equal_range(hash);
    // A hash collision is not an identity collision: compare the actual required parts.
    for (auto it = begin; it != end; ++it) {
        auto feature = resolve<Feature>(it->second);
        if (feature->id()->typeId() == type) {
            auto featureIdParts =
                stripOptionalIdParts(feature->id()->keyValuePairs(), primaryIdComposition);
            if (featureIdParts == queryIdPartsStripped)
                return feature;
        }
    }

    return {};
}

model_ptr<Feature>
PartitionFeatureLayer::find(const std::string_view& type, const KeyValuePairs& queryIdParts) const
{
    return find(type, castToKeyValueView(queryIdParts));
}

FeatureIdentity::Composition
PartitionFeatureLayer::getPrimaryIdComposition(const std::string_view& typeId) const
{
    auto definition = layerInfo_->getTypeInfo(typeId);
    if (definition.compositions().empty()) {
        raise(fmt::format("No composition for feature type {}!", typeId));
    }
    return definition.compositions().front();
}

tl::expected<void, simfil::Error>
PartitionFeatureLayer::setStrings(std::shared_ptr<simfil::StringPool> const& newDict)
{
    auto oldDict = strings();
    // String IDs are environment-local, so discard both bound runtime state and
    // schema rewrites compiled against the prior pool.
    {
        std::lock_guard lock(impl_->expressionEvaluationMutex_);
        impl_->expressionCache_.clear();
        impl_->expressionEnvironment_ =
            Impl::makeSchemaAwareEnvironment(newDict, impl_->layerSchema_);
    }
    if (auto res = ModelPool::setStrings(newDict); !res)
        return tl::unexpected<simfil::Error>(std::move(res.error()));

    if (!oldDict || *newDict == *oldDict)
        return {};

    if (auto result = impl_->registerPointNames(*newDict); !result)
        return result;
    for (auto& validity : impl_->validities_) {
        if (validity.tag_) {
            auto name = oldDict->resolve(validity.tag_);
            if (!name)
                return tl::unexpected(simfil::Error{
                    simfil::Error::FieldNotFound,
                    "Validity tag is missing from the tile dictionary."});
            auto id = newDict->emplace(*name);
            if (!id)
                return tl::unexpected<simfil::Error>(id.error());
            validity.tag_ = *id;
        }
    }
    // Re-map old string IDs to new string IDs
    for (auto& attr : impl_->attributes_) {
        if (auto resolvedName = oldDict->resolve(attr.name_)) {
            if (auto res = newDict->emplace(*resolvedName))
                attr.name_ = *res;
            else
                return tl::unexpected<simfil::Error>(res.error());
        }
    }
    for (auto& fid : featureIds_) {
        if (auto resolvedName = oldDict->resolve(fid.typeId_)) {
            if (auto res = newDict->emplace(*resolvedName))
                fid.typeId_ = *res;
            else
                return tl::unexpected<simfil::Error>(res.error());
        }
        if (fid.extMapId_ != simfil::StringPool::Empty) {
            if (auto resolvedName = oldDict->resolve(fid.extMapId_)) {
                if (auto res = newDict->emplace(*resolvedName))
                    fid.extMapId_ = *res;
                else
                    return tl::unexpected<simfil::Error>(res.error());
            }
        }
    }
    std::unordered_set<simfil::StringId> copiedIdLayouts;
    for (auto& feature : impl_->features_) {
        if (auto resolvedName = oldDict->resolve(feature.typeId_.typeId_)) {
            auto res = newDict->emplace(*resolvedName);
            if (!res)
                return tl::unexpected<simfil::Error>(res.error());
            feature.typeId_.typeId_ = *res;
            if (copiedIdLayouts.insert(*res).second) {
                // Compact feature IDs store values, not field names. Preserve
                // those schema names explicitly when combining dictionaries.
                auto const composition = getPrimaryIdComposition(*resolvedName);
                for (auto const& part : composition.parts()) {
                    if (auto key = newDict->emplace(part.name()); !key)
                        return tl::unexpected<simfil::Error>(key.error());
                }
            }
        }
    }
    for (auto& rel : impl_->relations_) {
        if (auto resolvedName = oldDict->resolve(rel.name_)) {
            if (auto res = newDict->emplace(*resolvedName))
                rel.name_ = *res;
            else
                return tl::unexpected<simfil::Error>(res.error());
        }
    }
    return {};
}

ModelNode::Ptr PartitionFeatureLayer::clone(
    CloneCache& cache,
    const PartitionFeatureLayer::Ptr& otherLayer,
    const ModelNode::Ptr& otherNode)
{
    return cloneNode({}, cache, otherLayer, otherNode);
}

simfil::SchemaType PartitionFeatureLayer::remapSchemaType(simfil::SchemaType const& reference) const
{
    if (!reference)
        return {};
    auto const& owner = layerInfo_->schemaOwner();
    return owner->schemaType(owner->remapSchema(reference.pool()->identity(), reference.id()));
}

ModelNode::Ptr PartitionFeatureLayer::cloneNode(
    CloneContext const& context,
    CloneCache& cache,
    PartitionFeatureLayer::Ptr const& otherLayer,
    ModelNode::Ptr const& otherNode)
{
    auto const targetFeatureAddress = context.targetFeature_ ?
        context.targetFeature_->addr().value_ :
        0U;
    auto const cacheKey =
        CloneCacheKey{otherLayer.get(), otherNode->addr().value_, targetFeatureAddress};
    auto it = cache.find(cacheKey);
    if (it != cache.end()) {
        return it->second;
    }

    using namespace simfil;
    // Publish container addresses before descending so shared/cyclic children
    // reuse them. Failure can leave this cache and destination partly populated.
    ModelNode::Ptr& newCacheNode = cache[cacheKey];
    auto copiedSchema = [this, &otherNode]
    {
        auto reference = otherNode->schemaType();
        if (!reference)
            return simfil::NoTypeId;
        reference = remapSchemaType(reference);
        auto schemaType = importSchema(reference);
        if (!schemaType)
            throw std::runtime_error(schemaType.error().message);
        return *schemaType;
    };
    auto cloneSourceDataReferences =
        [this, &context, &cache, &otherLayer](auto const& source, auto& target)
    {
        if (auto refs = source->sourceDataReferences()) {
            target->setSourceDataReferences(cloneNode(context, cache, otherLayer, refs));
        }
    };
    switch (otherNode->addr().column()) {
    case Objects: {
        auto resolved = otherLayer->resolve<simfil::Object>(otherNode);
        auto created = tryNewObject(resolved->size(), true);
        if (!created)
            throw std::length_error(created.error().message);
        auto newNode = *created;
        if (auto assigned = newNode->setSchema(copiedSchema()); !assigned)
            throw std::runtime_error(assigned.error().message);
        newCacheNode = newNode;
        for (auto [key, value] : resolved->fields()) {
            if (auto keyStr = otherLayer->strings()->resolve(key)) {
                newNode->addField(*keyStr, cloneNode(context, cache, otherLayer, value));
            }
        }
        break;
    }
    case Arrays: {
        auto resolved = otherLayer->resolve<simfil::Array>(otherNode);
        auto created = tryNewArray(resolved->size(), true);
        if (!created)
            throw std::length_error(created.error().message);
        auto newNode = *created;
        if (auto assigned = newNode->setSchema(copiedSchema()); !assigned)
            throw std::runtime_error(assigned.error().message);
        newCacheNode = newNode;
        for (auto value : *resolved) {
            newNode->append(cloneNode(context, cache, otherLayer, value));
        }
        break;
    }
    case ColumnId::GeometryArrayView:
    case ColumnId::FeatureGeometryArrayView: {
        auto resolved = otherLayer->resolve<GeometryArrayView>(*otherNode);
        auto created = tryNewArray(resolved->size(), true);
        if (!created)
            throw std::length_error(created.error().message);
        auto newNode = *created;
        newCacheNode = newNode;
        for (auto value : *resolved) {
            newNode->append(cloneNode(context, cache, otherLayer, value));
        }
        break;
    }
    case ColumnId::PointGeometries:
    case ColumnId::LineGeometries:
    case ColumnId::PolygonGeometries:
    case ColumnId::MeshGeometries:
    case ColumnId::AabbGeometries:
    case ColumnId::GltfNodeIndexGeometries:
    case ColumnId::GeometryViews: {
        // Materialize the visible geometry into destination-owned storage. A view
        // loses its shared base/range representation, but keeps its exposed points.
        auto resolved = otherLayer->resolve<Geometry>(*otherNode);
        auto newNode = newGeometry(resolved->geomType(), resolved->numPoints(), true);
        newCacheNode = newNode;
        switch (resolved->geomType()) {
        case GeomType::GltfNodeIndex:
            newNode->setGltfNodeIndex(resolved->gltfNodeIndex());
            newNode
                ->setGltfNodeBounds(resolved->gltfNodeAabbOrigin(), resolved->gltfNodeAabbSize());
            break;
        case GeomType::AABB: newNode->setAabb(resolved->aabbOrigin(), resolved->aabbSize()); break;
        default:
            resolved->forEachPoint(
                [&newNode](auto&& pt)
                {
                    newNode->append(pt);
                    return true;
                });
            if (resolved->geomType() == GeomType::Polygon && resolved->numPolygonRings() > 1) {
                std::vector<uint32_t> ringStarts;
                ringStarts.reserve(resolved->numPolygonRings());
                for (uint32_t ringIndex = 0; ringIndex < resolved->numPolygonRings(); ++ringIndex) {
                    ringStarts.push_back(resolved->polygonRingStart(ringIndex));
                }
                newNode->setPolygonRingStarts(ringStarts);
            }
            break;
        }
        newNode->setName(resolved->name());
        cloneSourceDataReferences(resolved, newNode);
        break;
    }
    case ColumnId::GeometryCollections:
    case ColumnId::FeatureGeometryCollectionView: {
        auto resolved = otherLayer->resolve<GeometryCollection>(*otherNode);
        auto newNode = newGeometryCollection(resolved->numGeometries(), true);
        newCacheNode = newNode;
        resolved->forEachGeometry(
            [this, &newNode, &context, &cache, &otherLayer](auto&& geom)
            {
                newNode
                    ->addGeometry(resolve<Geometry>(*cloneNode(context, cache, otherLayer, geom)));
                return true;
            });
        break;
    }
    case Int64:
    case Double:
    case String:
    case PooledString:
    case ByteArray:
    case TypedScalar:
    case Bitmask: {
        // Persistent scalar columns belong to the source pool. The common copier
        // preserves exact types and copies bytes instead of reusing foreign indices.
        auto copied = copyNode(
            *otherNode,
            {.schemaRemap = [this](auto const& reference)
             {
                 return remapSchemaType(reference);
             }});
        if (!copied)
            throw std::runtime_error(copied.error().message);
        newCacheNode = *copied;
        break;
    }
    case ColumnId::Features:
    case ColumnId::FeatureProperties: {
        raise("Cannot clone entire feature yet.");
    }
    case ColumnId::FeatureRelationsView: {
        auto resolved = otherLayer->resolve<RelationArrayView>(*otherNode);
        auto created = tryNewArray(resolved->size(), true);
        if (!created)
            throw std::length_error(created.error().message);
        auto newNode = *created;
        newCacheNode = newNode;
        for (auto value : *resolved) {
            newNode->append(cloneNode(context, cache, otherLayer, value));
        }
        break;
    }
    case ColumnId::FeatureIds: {
        auto resolved = otherLayer->resolve<FeatureId>(*otherNode);
        auto newNode =
            newFeatureId(resolved->typeId(), resolved->keyValuePairs(), resolved->externalMapId());
        newCacheNode = newNode;
        break;
    }
    case ColumnId::ExternalFeatureIds: {
        auto resolved = otherLayer->resolve<FeatureId>(*otherNode);
        auto newNode =
            newFeatureId(resolved->typeId(), resolved->keyValuePairs(), resolved->externalMapId());
        newCacheNode = newNode;
        break;
    }
    case ColumnId::Attributes: {
        auto resolved = otherLayer->resolve<Attribute>(*otherNode);
        auto newNode = newAttribute(resolved->name());
        if (auto assigned = newNode->setSchema(copiedSchema()); !assigned)
            throw std::runtime_error(assigned.error().message);
        newCacheNode = newNode;
        if (resolved->validityOrNull()) {
            newNode->setValidity(resolve<MultiValidity>(
                *cloneNode(context, cache, otherLayer, resolved->validityOrNull())));
        }
        resolved->forEachField(
            [this, &newNode, &context, &cache, &otherLayer](auto&& key, auto&& value)
            {
                newNode->addField(key, cloneNode(context, cache, otherLayer, value));
                return true;
            });
        cloneSourceDataReferences(resolved, newNode);
        break;
    }
    case ColumnId::Validities: {
        auto resolved = otherLayer->resolve<Validity>(*otherNode);
        auto newNode = newValidity();
        newCacheNode = newNode;
        newNode->setDirection(resolved->direction());
        switch (resolved->geometryDescriptionType()) {
        case Validity::NoGeometry: break;
        case Validity::SimpleGeometry:
            newNode->setSimpleGeometry(resolve<Geometry>(
                *cloneNode(context, cache, otherLayer, resolved->simpleGeometry())));
            break;
        case Validity::OffsetPointValidity:
            if (resolved->geometryOffsetType() == Validity::GeoPosOffset) {
                newNode->setOffsetPoint(*resolved->offsetPoint());
            }
            else {
                newNode->setOffsetPoint(resolved->geometryOffsetType(), resolved->offsetPoint()->x);
            }
            break;
        case Validity::OffsetRangeValidity:
            if (resolved->geometryOffsetType() == Validity::GeoPosOffset) {
                newNode->setOffsetRange(
                    resolved->offsetRange()->first,
                    resolved->offsetRange()->second);
            }
            else {
                newNode->setOffsetRange(
                    resolved->geometryOffsetType(),
                    resolved->offsetRange()->first.x,
                    resolved->offsetRange()->second.x);
            }
            break;
        case Validity::FeatureTransition:
            newNode->setFeatureTransition(
                resolve<FeatureId>(
                    *cloneNode(context, cache, otherLayer, resolved->transitionFromFeatureId())),
                *resolved->transitionFromConnectedEnd(),
                resolve<FeatureId>(
                    *cloneNode(context, cache, otherLayer, resolved->transitionToFeatureId())),
                *resolved->transitionToConnectedEnd(),
                *resolved->transitionNumber());
            break;
        case Validity::AttrPointIndexValidity: {
            auto value = resolved->attrPointIndex();
            auto sequence = resolve<AttrPointSequence>(
                *cloneNode(context, cache, otherLayer, value->sequence()));
            newNode->setAttrPointIndex(sequence, value->index());
            break;
        }
        case Validity::AttrPointIndexRangeValidity: {
            auto value = resolved->attrPointIndexRange();
            auto sequence = resolve<AttrPointSequence>(
                *cloneNode(context, cache, otherLayer, value->sequence()));
            newNode->setAttrPointIndexRange(sequence, value->start(), value->end());
            break;
        }
        }
        newNode->setGeometryName(resolved->geometryName());
        if (auto tag = resolved->tag())
            newNode->setTag(*tag);
        // An AttrPointSequence also exposes its host ID through featureId().
        // Copy only an explicitly stored selector. The cloned sequence already
        // resolves its own host, even when an add-on remaps that feature's ID.
        if (resolved->data_->featureAddress_) {
            auto id = resolved->featureId();
            if (context.sourceFeatureId_ && context.targetFeature_ && !id->externalMapId() &&
                id->toString() == context.sourceFeatureId_->toString()) {
                newNode->setFeatureId(context.targetFeature_->id());
            } else {
                newNode->setFeatureId(resolve<FeatureId>(*cloneNode(context, cache, otherLayer, id)));
            }
        }
        break;
    }
    case ColumnId::SimpleValidity: {
        auto resolved = otherLayer->resolve<Validity>(*otherNode);
        newCacheNode = model_ptr<ModelNode>::make(
            shared_from_this(),
            ModelNodeAddress{
                ColumnId::SimpleValidity,
                static_cast<uint32_t>(resolved->direction())});
        break;
    }
    case ColumnId::ValidityCollections: {
        auto resolved = otherLayer->resolve<MultiValidity>(*otherNode);
        auto newNode = newValidityCollection(resolved->size(), true);
        newCacheNode = newNode;
        for (auto value : *resolved) {
            newNode->append(resolve<Validity>(*cloneNode(context, cache, otherLayer, value)));
        }
        break;
    }
    case ColumnId::AttributeLayers: {
        auto resolved = otherLayer->resolve<AttributeLayer>(*otherNode);
        auto newNode = newAttributeLayer(resolved->size(), true);
        if (auto assigned = newNode->setSchema(copiedSchema()); !assigned)
            throw std::runtime_error(assigned.error().message);
        newCacheNode = newNode;
        for (auto [key, value] : resolved->fields()) {
            if (auto keyStr = otherLayer->strings()->resolve(key)) {
                if (*keyStr == AttributeLayer::InstanceIdField) {
                    auto const idValue = value->value();
                    if (auto const* signedId = std::get_if<int64_t>(&idValue);
                        signedId && *signedId >= 0) {
                        newNode->setId(static_cast<uint64_t>(*signedId));
                    }
                    continue;
                }
                auto cloned = cloneNode(context, cache, otherLayer, value);
                newNode->addField(*keyStr, resolve<Attribute>(*cloned));
            }
        }
        break;
    }
    case ColumnId::AttributeLayerLists:
    case ColumnId::FeatureAttributeLayerListView: {
        auto resolved = otherLayer->resolve<AttributeLayerList>(*otherNode);
        auto newNode = newAttributeLayers(resolved->size(), true);
        if (auto assigned = newNode->setObjectSchema(copiedSchema()); !assigned)
            throw std::runtime_error(assigned.error().message);
        newCacheNode = newNode;
        for (auto [key, value] : resolved->fields()) {
            if (auto keyStr = otherLayer->strings()->resolve(key)) {
                auto cloned = cloneNode(context, cache, otherLayer, value);
                newNode->addLayer(*keyStr, resolve<AttributeLayer>(*cloned));
            }
        }
        break;
    }
    case ColumnId::Relations: {
        auto resolved = otherLayer->resolve<Relation>(*otherNode);
        auto newNode = newRelation(
            resolved->name(),
            resolve<FeatureId>(*cloneNode(context, cache, otherLayer, resolved->target())));
        newCacheNode = newNode;
        if (resolved->sourceValidityOrNull()) {
            newNode->setSourceValidity(resolve<MultiValidity>(
                *cloneNode(context, cache, otherLayer, resolved->sourceValidityOrNull())));
        }
        if (resolved->targetValidityOrNull()) {
            newNode->setTargetValidity(resolve<MultiValidity>(
                *cloneNode(context, cache, otherLayer, resolved->targetValidityOrNull())));
        }
        cloneSourceDataReferences(resolved, newNode);
        break;
    }
    case ColumnId::ValidityReferences: {
        auto ref = otherLayer->resolve<ValidityReference>(*otherNode);
        // Publish the reference before following its owner: the owner's property tree can
        // point right back at us, including when the reference itself is the clone root.
        auto slot = impl_->validityReferences_.size();
        checkModelNodeIndex(slot);
        auto& data = impl_->validityReferences_.emplace_back(ValidityReference::Data{
            .attribute_ = {},
            .index_ = ref->index()});
        newCacheNode = resolve<ValidityReference>(ModelNodeAddress{
            ColumnId::ValidityReferences,
            static_cast<uint32_t>(slot)});
        auto owner = otherLayer->resolve<Attribute>(ref->data_->attribute_);
        data.attribute_ = cloneNode(context, cache, otherLayer, owner)->addr();
        break;
    }
    case ColumnId::RelationReferences: {
        auto resolved = otherLayer->resolve<RelationReference>(*otherNode);
        auto newNode = newRelationReference(
            resolve<Relation>(*cloneNode(context, cache, otherLayer, resolved->relation())));
        newCacheNode = newNode;
        break;
    }
    case ColumnId::AttrPointSequences: {
        auto resolved = otherLayer->resolve<AttrPointSequence>(*otherNode);
        auto sourceFeatureId = resolved->featureId();
        model_ptr<Feature> host;
        if (context.targetFeature_ && context.sourceFeatureId_ &&
            context.sourceFeatureId_->toString() == sourceFeatureId->toString())
        {
            // A feature clone may change its ID. Keep feature-local sequence
            // references attached to that exact destination feature.
            host = context.targetFeature_;
        }
        else {
            host = find(sourceFeatureId->typeId(), sourceFeatureId->keyValuePairs());
        }
        if (!host) {
            // An unselected feature can own a selected attribute's source sequence.
            auto parts = sourceFeatureId->keyValuePairs();
            if (auto prefix = getIdPrefix(); prefix && parts.size() >= prefix->size())
                parts.erase(parts.begin(), parts.begin() + prefix->size());
            host = newFeature(sourceFeatureId->typeId(), parts);
        }

        auto const hostContext = CloneContext{sourceFeatureId, host};
        auto const geometry = resolved->geometry();
        auto const geometryKey = CloneCacheKey{
            otherLayer.get(), geometry->addr().value_, host->addr().value_};
        if (!cache.contains(geometryKey)) {
            auto sourceHost = otherLayer->find(sourceFeatureId->typeId(), sourceFeatureId->keyValuePairs());
            if (!sourceHost)
                raise("Attribute-point sequence has no source geometry host.");
            cloneFeatureGeometries(hostContext, cache, *sourceHost);
        }
        auto clonedGeometry = resolve<Geometry>(*cloneNode(hostContext, cache, otherLayer, geometry));
        auto newNode = newAttrPointSequence(host, clonedGeometry);
        newCacheNode = newNode;
        for (uint32_t index = 0; index < resolved->attrPointCount(); ++index) {
            auto sourcePoint = resolved->attrPoints()->attrPointAt(index);
            model_ptr<SourceDataReferenceCollection> sourceData;
            if (auto refs = sourcePoint->sourceDataReferences()) {
                sourceData = resolve<SourceDataReferenceCollection>(
                    *cloneNode(context, cache, otherLayer, refs));
            }
            newNode->appendAttrPoint(sourcePoint->index(), sourcePoint->point(), sourceData);
        }
        if (auto refs = resolved->sourceDataReferences()) {
            newNode->setSourceDataReferences(resolve<SourceDataReferenceCollection>(
                *cloneNode(context, cache, otherLayer, refs)));
        }
        break;
    }
    case ColumnId::AttrPointSequenceReferences: {
        auto resolved = otherLayer->resolve<AttrPointSequenceReference>(*otherNode);
        auto sequence = resolve<AttrPointSequence>(
            *cloneNode(context, cache, otherLayer, resolved->sequence()));
        newCacheNode = resolve<AttrPointSequenceReference>(simfil::ModelNodeAddress{
            ColumnId::AttrPointSequenceReferences,
            sequence->addr().index()});
        break;
    }
    case ColumnId::SourceDataReferenceCollections: {
        auto resolved = otherLayer->resolve<SourceDataReferenceCollection>(*otherNode);
        std::vector<QualifiedSourceDataReference> items;
        items.reserve(resolved->size());
        resolved->forEachReference(
            [this, &items](SourceDataReferenceItem const& ref)
            {
                items.push_back(QualifiedSourceDataReference{
                    .address_ = ref.address(),
                    .layerId_ = strings()->emplace(ref.layerId()).value(),
                    .qualifier_ = strings()->emplace(ref.qualifier()).value(),
                });
            });
        newCacheNode = newSourceDataReferenceCollection({items.begin(), items.end()});
        break;
    }
    case ColumnId::Points:
    case ColumnId::Mesh:
    case ColumnId::MeshTriangleCollection:
    case ColumnId::MeshTriangleLinearRing:
    case ColumnId::Polygon:
    case ColumnId::LinearRing:
    case ColumnId::PointBuffers:
    case ColumnId::PointBuffersView:
    case ColumnId::SourceDataReferences:
    case ColumnId::ValidityPoints:
    case ColumnId::AttrPoints:
    case ColumnId::AttrPointArrayView:
    case ColumnId::AttrPointIndexView:
    case ColumnId::AttrPointIndexRangeView:
        raiseFmt("Encountered unexpected column type {} in clone().", otherNode->addr().column());
    default: {
        newCacheNode = resolve(otherNode->addr());
    }
    }
    cache.insert({cacheKey, newCacheNode});
    return newCacheNode;
}

void PartitionFeatureLayer::cloneFeatureGeometries(
    CloneContext const& context, CloneCache& cache, Feature const& feature)
{
    auto geometries = feature.geomOrNull();
    if (!geometries)
        return;

    // Merging a partially populated host must reuse its existing slots.
    // Counting them preserves two original slots that share the very same
    // geometry buffer, which a set or coordinate-based comparison loses.
    auto host = context.targetFeature_;
    std::unordered_map<uint32_t, uint32_t> existing;
    if (auto attached = host->geomOrNull()) {
        attached->forEachGeometry(
            [&existing](auto const& geometry)
            {
                ++existing[geometry->addr().value_];
                return true;
            });
    }
    geometries->forEachGeometry([&](auto const& geometry) {
        // Merged feature views may expose a node owned by a different layer.
        auto owner = std::static_pointer_cast<PartitionFeatureLayer>(geometry->model().shared_from_this());
        auto copy = resolve<Geometry>(*cloneNode(context, cache, owner, geometry));
        auto it = existing.find(copy->addr().value_);
        if (it != existing.end() && it->second > 0)
            --it->second;
        else
            host->addGeometry(copy);
        return true;
    });
}

void PartitionFeatureLayer::clone(
    CloneCache& clonedModelNodes,
    const PartitionFeatureLayer::Ptr& otherLayer,
    const Feature& otherFeature,
    const std::string_view& type,
    KeyValueViewPairs idParts)
{
    auto cloneTarget = find(type, idParts);
    if (!cloneTarget) {
        // Remove tile ID prefix from idParts to create a new feature.
        if (auto idPrefix = getIdPrefix(); idPrefix && idParts.size() >= idPrefix->size()) {
            idParts = KeyValueViewPairs(idParts.begin() + idPrefix->size(), idParts.end());
        }
        cloneTarget = newFeature(type, idParts);
        auto schemaType = importSchema(remapSchemaType(otherFeature.schemaType()));
        if (!schemaType)
            throw std::runtime_error(schemaType.error().message);
        cloneTarget->setSchema(*schemaType);
    }

    auto const context = CloneContext{
        .sourceFeatureId_ = otherFeature.id(),
        .targetFeature_ = cloneTarget,
    };
    auto lookupOrClone = [&](ModelNode::Ptr const& n) -> ModelNode::Ptr
    {
        return cloneNode(context, clonedModelNodes, otherLayer, n);
    };

    auto owningLayer = [](auto const& nodePtr) -> PartitionFeatureLayer::Ptr
    {
        return std::static_pointer_cast<PartitionFeatureLayer>(nodePtr->model().shared_from_this());
    };

    if (auto refs = otherFeature.sourceDataReferences()) {
        cloneTarget->setSourceDataReferences(lookupOrClone(refs));
    }

    // Some attribute validities reference a later geometry. Install all original
    // slots first so those references cannot move their geometry to slot zero.
    cloneFeatureGeometries(context, clonedModelNodes, otherFeature);

    // Adopt attributes
    if (auto attrs = otherFeature.attributesOrNull()) {
        auto baseAttrs = cloneTarget->attributes();
        if (auto reference = attrs->schemaType()) {
            auto imported = importSchema(remapSchemaType(reference));
            if (!imported)
                throw std::runtime_error(imported.error().message);
            auto schemaType = checkedContainerSchema(
                *imported,
                childSchemaId(cloneTarget->schema(), "properties"),
                simfil::ValueType::Object);
            if (schemaType != baseAttrs->schema()) {
                // Inline scalars inherit meaning from this container, not the broad root union.
                // Rebinding populated properties would also reinterpret already merged values.
                if (baseAttrs->size())
                    throw std::invalid_argument(
                        "Cannot merge properties with different schema types.");
                if (auto result = baseAttrs->setSchema(schemaType); !result)
                    throw std::runtime_error(result.error().message);
            }
        }
        for (auto const& [key, value] : attrs->fields()) {
            if (auto keyStr = otherLayer->strings()->resolve(key)) {
                baseAttrs->addField(*keyStr, lookupOrClone(value));
            }
        }
    }

    // Adopt attribute layers
    if (auto attrLayers = otherFeature.attributeLayersOrNull()) {
        auto baseAttrLayers = cloneTarget->attributeLayers();
        attrLayers->forEachLayer(
            [this,
             &baseAttrLayers,
             &context,
             &clonedModelNodes,
             &owningLayer](std::string_view layerName, model_ptr<AttributeLayer> const& layer)
            {
                auto cloned =
                    cloneNode(context, clonedModelNodes, owningLayer(layer), ModelNode::Ptr(layer));
                baseAttrLayers->addLayer(layerName, resolve<AttributeLayer>(*cloned));
                return true;
            });
    }

    // Adopt relations
    if (otherFeature.numRelations()) {
        otherFeature.forEachRelation(
            [this, &cloneTarget, &context, &clonedModelNodes, &owningLayer](auto&& rel)
            {
                auto newRel = resolve<Relation>(
                    *cloneNode(context, clonedModelNodes, owningLayer(rel), ModelNode::Ptr(rel)));
                cloneTarget->addRelation(newRel);
                return true;
            });
    }
}

model_ptr<Feature> PartitionFeatureLayer::find(const std::string_view& featureId) const
{
    ParsedFeatureId parsed;
    if (!parseFeatureIdString(featureId, *layerInfo_, parsed)) {
        return {};
    }
    return find(parsed.typeId_, parsed.keyValuePairs_);
}

}  // namespace mapget
