#include "subsetlayer.h"
#include "mapschema-pointquery.h"
#include "mapschema.h"
#include "shapepoint-context.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <set>
#include <sstream>
#include <type_traits>
#include <utility>
#include <variant>

#include <bitsery/adapter/buffer.h>
#include <bitsery/adapter/stream.h>
#include <bitsery/bitsery.h>
#include <bitsery/ext/std_bitset.h>
#include <bitsery/ext/std_optional.h>
#include <bitsery/traits/string.h>
#include <bitsery/traits/vector.h>

#include "featurelayer.h"
#include "mapget/log.h"
#include "pointnode.h"
#include "simfil/model/bitsery-traits.h"
#include "sourcedatareference.h"
#include "stringpool.h"

namespace bitsery
{

/** Store each packed vertex component as a 32-bit float in x/y/z order. */
template <typename S>
void serialize(S& s, glm::vec3& value)
{
    s.value4b(value.x);
    s.value4b(value.y);
    s.value4b(value.z);
}

} // namespace bitsery

namespace mapget
{
namespace
{

/** Wire prelude record; parse its canonical partition key after decoding. */
struct DependencyWire
{
    std::string sourceTileKey_;
    uint32_t sourceFeatureCount_ = 0;
    std::string sourceId_;
};

/** String-based issue record readable before the model pool is hydrated. */
struct IssueWire
{
    std::string channelId_;
    std::string expression_;
    Scope scope_ = Scope::Feature;
    std::string message_;
    uint64_t occurrenceCount_ = 1;
};

/** Export array elements in order; absent arrays become [], absent elements null. */
nlohmann::json arrayToJson(model_ptr<Array> const& array)
{
    auto result = nlohmann::json::array();
    if (!array) {
        return result;
    }
    for (uint32_t index = 0; index < array->size(); ++index) {
        auto value = array->at(index);
        result.push_back(value ? value->toJson() : nlohmann::json());
    }
    return result;
}

/** Derive human-readable messages from retained evaluation diagnostics. */
nlohmann::json diagnosticsToJson(simfil::Diagnostics const& diagnostics)
{
    auto result = nlohmann::json::array();
    auto messages = simfil::diagnostics(diagnostics);
    if (!messages) {
        return result;
    }
    for (auto const& message : *messages) {
        auto item = nlohmann::json::object({
            {"message", message.message},
            {"location", {
                {"offset", message.location.offset},
                {"size", message.location.size},
            }},
        });
        if (message.fix) {
            item["fix"] = *message.fix;
        }
        result.push_back(std::move(item));
    }
    return result;
}

/** Saturate the query-facing signed counter; JSON export retains the uint64 value. */
int64_t traceCounterToInt64(uint64_t value)
{
    auto const max = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    return value > max ? std::numeric_limits<int64_t>::max() : static_cast<int64_t>(value);
}

/** Preserve the diagnostic wire order and its uint16 counts/255-byte field-name limits. */
template<typename S>
void readWriteDiagnostics(S& serializer, simfil::Diagnostics& data)
{
    serializer.container(
        data.exprIndex_,
        std::numeric_limits<uint16_t>::max(),
        [](auto& nested, uint32_t& value) {
            nested.value4b(value);
        });
    serializer.container(
        data.fieldData_,
        std::numeric_limits<uint16_t>::max(),
        [](auto& nested, simfil::Diagnostics::FieldExprData& value) {
            nested.value4b(value.location.offset);
            nested.value4b(value.location.size);
            nested.value4b(value.hits);
            nested.value4b(value.evaluations);
            nested.text1b(value.name, 0xff);
        });
    serializer.container(
        data.comparisonData_,
        std::numeric_limits<uint16_t>::max(),
        [](auto& nested, simfil::Diagnostics::ComparisonExprData& value) {
            nested.value4b(value.location.offset);
            nested.value4b(value.location.size);
            nested.ext(value.leftTypes.flags, bitsery::ext::StdBitset{});
            nested.ext(value.rightTypes.flags, bitsery::ext::StdBitset{});
            nested.value4b(value.evaluations);
            nested.value4b(value.trueResults);
            nested.value4b(value.falseResults);
        });
}

/** Share dependency encoding with full and bounded metadata-prefix readers. */
template<typename S>
void readWriteDependencyWire(S& serializer, DependencyWire& dependency,
                             size_t maxTextBytes = std::numeric_limits<uint32_t>::max())
{
    serializer.text1b(
        dependency.sourceTileKey_,
        maxTextBytes);
    serializer.value4b(dependency.sourceFeatureCount_);
    serializer.text1b(dependency.sourceId_, maxTextBytes);
}

/** Both readers must identify the same unique, ordered set of source partitions. */
std::vector<TileSubsetDependency> decodeDependencies(std::vector<DependencyWire> wire)
{
    std::vector<TileSubsetDependency> result;
    result.reserve(wire.size());
    for (auto& dependency : wire) {
        MapPartitionKey key(dependency.sourceTileKey_);
        if (!result.empty() && !(result.back().sourceTileKey_ < key))
            raise("Duplicate or unordered source dependency in PartitionSubsetLayer.");
        result.push_back({
            std::move(key), dependency.sourceFeatureCount_,
            std::move(dependency.sourceId_)});
    }
    return result;
}

/** Share issue encoding with full and bounded metadata-prefix readers. */
template<typename S>
void readWriteIssueWire(S& serializer, IssueWire& issue,
                        size_t maxTextBytes = std::numeric_limits<uint32_t>::max())
{
    serializer.text1b(issue.channelId_, maxTextBytes);
    serializer.text1b(issue.expression_, maxTextBytes);
    serializer.value1b(issue.scope_);
    serializer.text1b(issue.message_, maxTextBytes);
    serializer.value8b(issue.occurrenceCount_);
}

/** Resolve a layer-local array index, with the invalid index representing absence. */
model_ptr<Array> arrayAt(PartitionSubsetLayer const& layer, simfil::ArrayIndex index)
{
    if (index == simfil::InvalidArrayIndex) {
        return {};
    }
    return layer.resolve<Array>({
        simfil::ModelPool::ColumnId::Arrays,
        static_cast<uint32_t>(index),
    });
}

/** Copy string values directly; use JSON spelling for other nodes and empty for absence. */
std::string nodeStringValue(simfil::ModelNode::Ptr const& node)
{
    if (!node) {
        return {};
    }
    auto value = node->value();
    if (auto string = std::get_if<std::string>(&value)) {
        return *string;
    }
    if (auto string = std::get_if<std::string_view>(&value)) {
        return std::string(*string);
    }
    return node->toJson().dump();
}

/**
 * Test membership by local address. The caller must separately validate model
 * ownership before accepting a matching address from another node handle.
 */
bool arrayContainsAddress(
    model_ptr<Array> const& array,
    simfil::ModelNodeAddress address)
{
    if (!array) {
        return false;
    }
    for (uint32_t index = 0; index < array->size(); ++index) {
        auto node = array->at(index);
        if (node && node->addr() == address) {
            return true;
        }
    }
    return false;
}

} // namespace

FilterTrace::FilterTrace(
    Data* data,
    simfil::ModelConstPtr pool,
    simfil::ModelNodeAddress address,
    simfil::detail::mp_key key)
    : simfil::ProceduralObject<4, FilterTrace, PartitionSubsetLayer>(std::move(pool), address, key),
      data_(data)
{
    fields_.emplace_back(StringPool::NameStr, [](FilterTrace const& self) {
        return self.model().resolve(self.data_->name_);
    });
    fields_.emplace_back(StringPool::CallsStr, [](FilterTrace const& self) {
        return self.model().newValue(traceCounterToInt64(self.data_->calls_));
    });
    fields_.emplace_back(StringPool::TotalUsStr, [](FilterTrace const& self) {
        return self.model().newValue(self.data_->totalUs_);
    });
    fields_.emplace_back(StringPool::ValuesStr, [](FilterTrace const& self) {
        return self.values();
    });
}

std::string FilterTrace::name() const
{
    return nodeStringValue(model().resolve(data_->name_));
}

uint64_t FilterTrace::calls() const
{
    return data_->calls_;
}

std::chrono::microseconds FilterTrace::totalUs() const
{
    return std::chrono::microseconds{data_->totalUs_};
}

model_ptr<Array> FilterTrace::values() const
{
    return data_->values_ ? model().resolve<Array>(data_->values_) : model_ptr<Array>{};
}

nlohmann::json FilterTrace::toJson() const
{
    return {
        {"type", "FilterTrace"},
        {"name", name()},
        {"calls", calls()},
        {"totalus", totalUs().count()},
        {"values", arrayToJson(values())},
    };
}

FeatureEntry::FeatureEntry(
    Data* data,
    simfil::ModelConstPtr pool,
    simfil::ModelNodeAddress address,
    simfil::detail::mp_key key)
    : simfil::MandatoryDerivedModelNodeBase<PartitionSubsetLayer>(std::move(pool), address, key),
      data_(data)
{
}

model_ptr<FeatureId> FeatureEntry::featureId() const
{
    return model().resolve<FeatureId>(data_->featureId_);
}

model_ptr<GeometryCollection> FeatureEntry::geometry() const
{
    return model().resolve<GeometryCollection>(data_->geometry_);
}

model_ptr<Array> FeatureEntry::values() const
{
    return model().resolve<Array>(data_->values_);
}

std::vector<ProjectedValueError> FeatureEntry::valueErrors() const
{
    return model().readValueErrors(data_->valueErrors_);
}

nlohmann::json FeatureEntry::toJson() const
{
    return {
        {"type", "FeatureEntry"},
        {"featureId", featureId() ? featureId()->toJson() : nlohmann::json("")},
        {"geometry", geometry() ? geometry()->toJson() : nlohmann::json()},
        {"values", arrayToJson(values())},
        {"valueErrors", arrayToJson(model().resolve<Array>(data_->valueErrors_))},
    };
}

simfil::ValueType FeatureEntry::type() const
{
    return simfil::ValueType::Object;
}

simfil::ModelNode::Ptr FeatureEntry::at(int64_t index) const
{
    return get(keyAt(index));
}

uint32_t FeatureEntry::size() const
{
    return 4;
}

simfil::ModelNode::Ptr FeatureEntry::get(simfil::StringId const& field) const
{
    if (field == StringPool::ValueErrorsStr) return model().resolve(data_->valueErrors_);
    if (field == StringPool::FeatureIdStr) return featureId();
    if (field == StringPool::GeometryStr) return geometry();
    if (field == StringPool::ValuesStr) return values();
    return {};
}

simfil::StringId FeatureEntry::keyAt(int64_t index) const
{
    switch (index) {
    case 3: return StringPool::ValueErrorsStr;
    case 0: return StringPool::FeatureIdStr;
    case 1: return StringPool::GeometryStr;
    case 2: return StringPool::ValuesStr;
    default: return simfil::StringPool::Empty;
    }
}

bool FeatureEntry::iterate(IterCallback const& callback) const
{
    for (uint32_t index = 0; index < size(); ++index) {
        if (auto value = at(index); value && !callback(*value)) {
            return false;
        }
    }
    return true;
}

ShapePointEntry::ShapePointEntry(
    Data const* data,
    simfil::ModelConstPtr pool,
    simfil::ModelNodeAddress address,
    simfil::detail::mp_key key)
    : simfil::MandatoryDerivedModelNodeBase<PartitionSubsetLayer>(std::move(pool), address, key),
      data_(data)
{
}

ShapePointEntry::GeometryData const& ShapePointEntry::geometryRecord() const
{
    return model().shapePointGeometries_.at(data_->geometryRecord_);
}

model_ptr<FeatureId> ShapePointEntry::featureId() const
{
    return model().resolve<FeatureId>(geometryRecord().featureId_);
}

uint32_t ShapePointEntry::geometryOrdinal() const
{
    return geometryRecord().geometryOrdinal_;
}

GeomType ShapePointEntry::sourceGeometryType() const
{
    return geometryRecord().sourceGeometryType_;
}

std::optional<std::string> ShapePointEntry::geometryName() const
{
    auto name = model().decodeGeometryName(geometryRecord().geometryNameIndex_);
    return name ? std::optional<std::string>(*name) : std::nullopt;
}

uint32_t ShapePointEntry::pointIndex() const
{
    return data_->pointIndex_;
}

bool ShapePointEntry::sameVertex(ShapePointEntry const& other) const
{
    return borrowedModel() == other.borrowedModel() &&
        data_->geometryRecord_ == other.data_->geometryRecord_ &&
        data_->pointIndex_ == other.data_->pointIndex_;
}

std::optional<ShapePointSampleLocator> ShapePointEntry::sampleLocator() const
{
    auto const& samples = model().shapePointSamples_;
    if (samples.empty())
        return {};
    auto row = addr().index();
    auto i = std::lower_bound(
        samples.begin(),
        samples.end(),
        row,
        [](auto const& sample, uint32_t index) { return sample.row_ < index; });
    if (i == samples.end() || i->row_ != row)
        return {};
    auto name = model().strings()->resolve(i->field_);
    if (!name)
        raise("Unknown sample locator field in subset dictionary.");
    return ShapePointSampleLocator{i->attributeIndex_, std::string(*name), i->candidateIndex_};
}

Point ShapePointEntry::position() const
{
    return model().geometryAnchor() + glm::dvec3(data_->offset_);
}

model_ptr<Array> ShapePointEntry::hostValues() const
{
    return model().resolve<Array>(geometryRecord().hostValues_);
}

model_ptr<Array> ShapePointEntry::values() const
{
    return model().resolve<Array>(data_->values_);
}

std::vector<ProjectedValueError> ShapePointEntry::hostValueErrors() const
{
    return model().readValueErrors(geometryRecord().hostValueErrors_);
}

std::vector<ProjectedValueError> ShapePointEntry::valueErrors() const
{
    return model().readValueErrors(data_->valueErrors_);
}

nlohmann::json ShapePointEntry::toJson() const
{
    nlohmann::json result{
        {"type", "ShapePointEntry"},
        {"featureId", featureId()->toJson()},
        {"geometryOrdinal", geometryOrdinal()},
        {"sourceGeometryType", geometryTypeName(sourceGeometryType())},
        {"pointIndex", pointIndex()},
        {"position", position()},
        {"hostValues", arrayToJson(hostValues())},
        {"hostValueErrors", arrayToJson(model().resolve<Array>(geometryRecord().hostValueErrors_))},
        {"values", arrayToJson(values())},
        {"valueErrors", arrayToJson(model().resolve<Array>(data_->valueErrors_))},
    };
    if (auto name = geometryName())
        result["geometryName"] = *name;
    if (auto sample = sampleLocator())
        result["sampleLocator"] = {
            {"attributeIndex", sample->attributeIndex_},
            {"fieldName", sample->fieldName_},
            {"candidateIndex", sample->candidateIndex_}};
    return result;
}

simfil::ValueType ShapePointEntry::type() const
{
    return simfil::ValueType::Object;
}

uint32_t ShapePointEntry::size() const
{
    return 9 + (geometryRecord().geometryNameIndex_ != 0) + sampleLocator().has_value();
}

simfil::StringId ShapePointEntry::keyAt(int64_t index) const
{
    static constexpr simfil::StringId keys[] = {
        StringPool::FeatureIdStr,
        StringPool::GeometryOrdinalStr,
        StringPool::SourceGeometryTypeStr,
        StringPool::PointIndexStr,
        StringPool::PositionStr,
        StringPool::HostValuesStr,
        StringPool::HostValueErrorsStr,
        StringPool::ValuesStr,
        StringPool::ValueErrorsStr,
        StringPool::GeometryNameStr,
    };
    if (index >= 0 && index < 9 + (geometryRecord().geometryNameIndex_ != 0))
        return keys[index];
    if (index == 9 + (geometryRecord().geometryNameIndex_ != 0) && sampleLocator())
        return StringPool::SampleLocatorStr;
    return simfil::StringPool::Empty;
}

simfil::ModelNode::Ptr ShapePointEntry::at(int64_t index) const
{
    return get(keyAt(index));
}

simfil::ModelNode::Ptr ShapePointEntry::get(simfil::StringId const& field) const
{
    switch (field) {
    case StringPool::FeatureIdStr: return featureId();
    case StringPool::GeometryOrdinalStr:
        return simfil::model_ptr<simfil::ValueNode>::make(int64_t{geometryOrdinal()}, model_);
    case StringPool::SourceGeometryTypeStr:
        return simfil::model_ptr<simfil::ValueNode>::make(
            std::string_view(geometryTypeName(sourceGeometryType())),
            model_);
    case StringPool::GeometryNameStr:
        if (auto name = model().decodeGeometryName(geometryRecord().geometryNameIndex_)) {
            return simfil::model_ptr<simfil::ValueNode>::make(*name, model_);
        }
        return {};
    case StringPool::PointIndexStr:
        return simfil::model_ptr<simfil::ValueNode>::make(int64_t{pointIndex()}, model_);
    case StringPool::SampleLocatorStr: {
        auto locator = sampleLocator();
        if (!locator)
            return {};
        using shape::Context;
        return Context::object(
            model().strings(),
            {{StringPool::AttributeIndexStr,
              [i = locator->attributeIndex_]
              {
                  return Context::scalar(int64_t(i));
              }},
             {StringPool::CandidateIndexStr,
              [i = locator->candidateIndex_]
              {
                  return Context::scalar(int64_t(i));
              }},
             {StringPool::FieldNameStr,
              [name = locator->fieldName_]
              {
                  return Context::scalar(name);
              }}});
    }
    case StringPool::PositionStr:
        return model()
            .resolve({PartitionSubsetLayer::ColumnId::ShapePointPositions, addr().index()});
    case StringPool::HostValuesStr: return hostValues();
    case StringPool::HostValueErrorsStr: return model().resolve(geometryRecord().hostValueErrors_);
    case StringPool::ValuesStr: return values();
    case StringPool::ValueErrorsStr: return model().resolve(data_->valueErrors_);
    default: return {};
    }
}

bool ShapePointEntry::iterate(IterCallback const& callback) const
{
    for (uint32_t index = 0; index < size(); ++index) {
        if (!callback(*at(index)))
            return false;
    }
    return true;
}

AttributeValidityEntry::AttributeValidityEntry(
    Data* data,
    simfil::ModelConstPtr pool,
    simfil::ModelNodeAddress address,
    simfil::detail::mp_key key)
    : simfil::MandatoryDerivedModelNodeBase<PartitionSubsetLayer>(std::move(pool), address, key),
      data_(data)
{
}

model_ptr<FeatureId> AttributeValidityEntry::featureId() const
{
    return model().resolve<FeatureId>(data_->featureId_);
}

model_ptr<GeometryCollection> AttributeValidityEntry::geometry() const
{
    return model().resolve<GeometryCollection>(data_->geometry_);
}

model_ptr<Array> AttributeValidityEntry::hostValues() const
{
    return model().resolve<Array>(data_->hostValues_);
}

std::vector<ProjectedValueError> AttributeValidityEntry::hostValueErrors() const
{
    return model().readValueErrors(data_->hostValueErrors_);
}

model_ptr<Array> AttributeValidityEntry::values() const
{
    return model().resolve<Array>(data_->values_);
}

std::vector<ProjectedValueError> AttributeValidityEntry::valueErrors() const
{
    return model().readValueErrors(data_->valueErrors_);
}

std::optional<std::string> AttributeValidityEntry::attributeLayer() const
{
    if (!data_->attributeLayer_) {
        return std::nullopt;
    }
    return nodeStringValue(model().resolve(data_->attributeLayer_));
}

std::optional<std::string> AttributeValidityEntry::attributeName() const
{
    if (!data_->attributeName_) {
        return std::nullopt;
    }
    return nodeStringValue(model().resolve(data_->attributeName_));
}

std::optional<uint32_t> AttributeValidityEntry::attributeIndex() const
{
    return data_->attributeIndex_ == InvalidAttributeIndex
        ? std::nullopt
        : std::optional<uint32_t>{data_->attributeIndex_};
}

bool AttributeValidityEntry::hasValidity() const
{
    return data_->hasValidity_;
}

uint32_t AttributeValidityEntry::validityIndex() const
{
    return data_->validityIndex_;
}

uint32_t AttributeValidityEntry::validityCount() const
{
    return data_->validityCount_;
}

AttributeValidityEntry::GeometryDescriptionType
AttributeValidityEntry::geometryDescriptionType() const
{
    return data_->geometryDescriptionType_;
}

bool AttributeValidityEntry::isFeatureTransition() const
{
    return geometryDescriptionType() == ValidityData::FeatureTransition;
}

model_ptr<FeatureId> AttributeValidityEntry::transitionFromFeatureId() const
{
    return isFeatureTransition()
        ? model().resolve<FeatureId>(data_->transitionFromFeatureId_)
        : model_ptr<FeatureId>{};
}

model_ptr<FeatureId> AttributeValidityEntry::transitionToFeatureId() const
{
    return isFeatureTransition()
        ? model().resolve<FeatureId>(data_->transitionToFeatureId_)
        : model_ptr<FeatureId>{};
}

std::optional<AttributeValidityEntry::TransitionEnd>
AttributeValidityEntry::transitionFromConnectedEnd() const
{
    if (!isFeatureTransition()) {
        return std::nullopt;
    }
    return (data_->transitionConnectedEnds_ & 0x1U) != 0
        ? ValidityData::End
        : ValidityData::Start;
}

std::optional<AttributeValidityEntry::TransitionEnd>
AttributeValidityEntry::transitionToConnectedEnd() const
{
    if (!isFeatureTransition()) {
        return std::nullopt;
    }
    return (data_->transitionConnectedEnds_ & 0x2U) != 0
        ? ValidityData::End
        : ValidityData::Start;
}

std::optional<uint32_t> AttributeValidityEntry::transitionPivotIndex() const
{
    return isFeatureTransition() &&
        data_->transitionPivotIndex_ != InvalidTransitionPivotIndex
        ? std::optional<uint32_t>{data_->transitionPivotIndex_}
        : std::nullopt;
}

nlohmann::json AttributeValidityEntry::toJson() const
{
    auto result = nlohmann::json::object({
        {"type", "AttributeValidityEntry"},
        {"featureId", featureId() ? featureId()->toJson() : nlohmann::json("")},
        {"geometry", geometry() ? geometry()->toJson() : nlohmann::json()},
        {"hostValues", arrayToJson(hostValues())},
        {"values", arrayToJson(values())},
        {"valueErrors", arrayToJson(model().resolve<Array>(data_->valueErrors_))},
        {"hostValueErrors", arrayToJson(model().resolve<Array>(data_->hostValueErrors_))},
        {"hasValidity", hasValidity()},
        {"validityIndex", validityIndex()},
        {"validityCount", validityCount()},
    });
    if (auto index = attributeIndex()) result["attributeIndex"] = *index;
    if (auto layer = attributeLayer()) result["attributeLayer"] = *layer;
    if (auto name = attributeName()) result["attributeName"] = *name;
    if (isFeatureTransition()) {
        auto const from = transitionFromFeatureId();
        auto const to = transitionToFeatureId();
        result["geometryDescriptionType"] = "feature-transition";
        result["transitionFromFeatureId"] = from ? from->toJson() : nlohmann::json("");
        result["transitionToFeatureId"] = to ? to->toJson() : nlohmann::json("");
        result["transitionFromConnectedEnd"] =
            transitionFromConnectedEnd() == ValidityData::End ? "end" : "start";
        result["transitionToConnectedEnd"] =
            transitionToConnectedEnd() == ValidityData::End ? "end" : "start";
        if (auto pivot = transitionPivotIndex()) {
            result["transitionPivotIndex"] = *pivot;
        }
    }
    return result;
}

simfil::ValueType AttributeValidityEntry::type() const
{
    return simfil::ValueType::Object;
}

simfil::ModelNode::Ptr AttributeValidityEntry::at(int64_t index) const
{
    return get(keyAt(index));
}

uint32_t AttributeValidityEntry::size() const
{
    return 12;
}

simfil::ModelNode::Ptr AttributeValidityEntry::get(simfil::StringId const& field) const
{
    if (field == StringPool::ValueErrorsStr) return model().resolve(data_->valueErrors_);
    if (field == StringPool::HostValueErrorsStr) return model().resolve(data_->hostValueErrors_);
    if (field == StringPool::FeatureIdStr) return featureId();
    if (field == StringPool::GeometryStr) return geometry();
    if (field == StringPool::HostValuesStr) return hostValues();
    if (field == StringPool::ValuesStr) return values();
    if (field == StringPool::AttributeIndexStr) {
        if (auto index = attributeIndex()) return model().newValue(static_cast<int64_t>(*index));
        return {};
    }
    if (field == StringPool::AttributeLayerStr) {
        return data_->attributeLayer_ ? model().resolve(data_->attributeLayer_) : simfil::ModelNode::Ptr{};
    }
    if (field == StringPool::AttributeNameStr) {
        return data_->attributeName_ ? model().resolve(data_->attributeName_) : simfil::ModelNode::Ptr{};
    }
    if (field == StringPool::HasValidityStr) return model().newSmallValue(hasValidity());
    if (field == StringPool::ValidityIndexStr) {
        return model().newValue(static_cast<int64_t>(validityIndex()));
    }
    if (field == StringPool::ValidityCountStr) {
        return model().newValue(static_cast<int64_t>(validityCount()));
    }
    return {};
}

simfil::StringId AttributeValidityEntry::keyAt(int64_t index) const
{
    switch (index) {
    case 10: return StringPool::HostValueErrorsStr;
    case 11: return StringPool::ValueErrorsStr;
    case 0: return StringPool::FeatureIdStr;
    case 1: return StringPool::GeometryStr;
    case 2: return StringPool::HostValuesStr;
    case 3: return StringPool::ValuesStr;
    case 4: return StringPool::AttributeIndexStr;
    case 5: return StringPool::AttributeLayerStr;
    case 6: return StringPool::AttributeNameStr;
    case 7: return StringPool::HasValidityStr;
    case 8: return StringPool::ValidityIndexStr;
    case 9: return StringPool::ValidityCountStr;
    default: return simfil::StringPool::Empty;
    }
}

bool AttributeValidityEntry::iterate(IterCallback const& callback) const
{
    for (uint32_t index = 0; index < size(); ++index) {
        if (auto value = at(index); value && !callback(*value)) {
            return false;
        }
    }
    return true;
}

RelationEntry::RelationEntry(
    Data* data,
    simfil::ModelConstPtr pool,
    simfil::ModelNodeAddress address,
    simfil::detail::mp_key key)
    : simfil::MandatoryDerivedModelNodeBase<PartitionSubsetLayer>(std::move(pool), address, key),
      data_(data)
{
}

std::string RelationEntry::relationId() const
{
    return nodeStringValue(model().resolve(data_->relationId_));
}

std::string RelationEntry::name() const
{
    return nodeStringValue(model().resolve(data_->name_));
}

std::string RelationEntry::provenance() const
{
    return nodeStringValue(model().resolve(data_->provenance_));
}

RelationDirection RelationEntry::direction() const
{
    return data_->direction_;
}

bool RelationEntry::twoway() const
{
    return data_->twoway_;
}

model_ptr<FeatureEntry> RelationEntry::source() const
{
    return model().resolve<FeatureEntry>(data_->source_);
}

model_ptr<FeatureEntry> RelationEntry::target() const
{
    return model().resolve<FeatureEntry>(data_->target_);
}

model_ptr<GeometryCollection> RelationEntry::sourceGeometry() const
{
    return model().resolve<GeometryCollection>(data_->sourceGeometry_);
}

model_ptr<GeometryCollection> RelationEntry::targetGeometry() const
{
    return model().resolve<GeometryCollection>(data_->targetGeometry_);
}

model_ptr<Array> RelationEntry::values() const
{
    return model().resolve<Array>(data_->values_);
}

std::vector<ProjectedValueError> RelationEntry::valueErrors() const
{
    return model().readValueErrors(data_->valueErrors_);
}

nlohmann::json RelationEntry::toJson() const
{
    return {
        {"type", "RelationEntry"},
        {"relationId", relationId()},
        {"name", name()},
        {"provenance", provenance()},
        {"direction", direction()},
        {"twoway", twoway()},
        {"source", source() ? source()->toJson() : nlohmann::json()},
        {"target", target() ? target()->toJson() : nlohmann::json()},
        {"sourceGeometry", sourceGeometry() ? sourceGeometry()->toJson() : nlohmann::json()},
        {"targetGeometry", targetGeometry() ? targetGeometry()->toJson() : nlohmann::json()},
        {"values", arrayToJson(values())},
        {"valueErrors", arrayToJson(model().resolve<Array>(data_->valueErrors_))},
    };
}

simfil::ValueType RelationEntry::type() const
{
    return simfil::ValueType::Object;
}

simfil::ModelNode::Ptr RelationEntry::at(int64_t index) const
{
    return get(keyAt(index));
}

uint32_t RelationEntry::size() const
{
    return 11;
}

simfil::ModelNode::Ptr RelationEntry::get(simfil::StringId const& field) const
{
    if (field == StringPool::ValueErrorsStr) return model().resolve(data_->valueErrors_);
    if (field == StringPool::RelationIdStr) return model().resolve(data_->relationId_);
    if (field == StringPool::NameStr) return model().resolve(data_->name_);
    if (field == StringPool::ProvenanceStr) return model().resolve(data_->provenance_);
    if (field == StringPool::DirectionStr) {
        return model().newValue(nlohmann::json(direction()).get<std::string>());
    }
    if (field == StringPool::TwowayStr) return model().newSmallValue(twoway());
    if (field == StringPool::SourceStr) return source();
    if (field == StringPool::TargetStr) return target();
    if (field == StringPool::SourceGeometryStr) return sourceGeometry();
    if (field == StringPool::TargetGeometryStr) return targetGeometry();
    if (field == StringPool::ValuesStr) return values();
    return {};
}

simfil::StringId RelationEntry::keyAt(int64_t index) const
{
    switch (index) {
    case 10: return StringPool::ValueErrorsStr;
    case 0: return StringPool::RelationIdStr;
    case 1: return StringPool::NameStr;
    case 2: return StringPool::ProvenanceStr;
    case 3: return StringPool::DirectionStr;
    case 4: return StringPool::TwowayStr;
    case 5: return StringPool::SourceStr;
    case 6: return StringPool::TargetStr;
    case 7: return StringPool::SourceGeometryStr;
    case 8: return StringPool::TargetGeometryStr;
    case 9: return StringPool::ValuesStr;
    default: return simfil::StringPool::Empty;
    }
}

bool RelationEntry::iterate(IterCallback const& callback) const
{
    for (uint32_t index = 0; index < size(); ++index) {
        if (auto value = at(index); value && !callback(*value)) {
            return false;
        }
    }
    return true;
}

GroupEntry::GroupEntry(
    Data* data,
    simfil::ModelConstPtr pool,
    simfil::ModelNodeAddress address,
    simfil::detail::mp_key key)
    : simfil::MandatoryDerivedModelNodeBase<PartitionSubsetLayer>(std::move(pool), address, key),
      data_(data)
{
}

simfil::ModelNode::Ptr GroupEntry::groupKey() const
{
    return model().resolve(data_->groupKey_);
}

model_ptr<FeatureId> GroupEntry::representativeFeatureId() const
{
    return model().resolve<FeatureId>(data_->representativeFeatureId_);
}

model_ptr<GeometryCollection> GroupEntry::geometry() const
{
    return model().resolve<GeometryCollection>(data_->geometry_);
}

model_ptr<Array> GroupEntry::values() const
{
    return model().resolve<Array>(data_->values_);
}

std::vector<ProjectedValueError> GroupEntry::valueErrors() const
{
    return model().readValueErrors(data_->valueErrors_);
}

model_ptr<Array> GroupEntry::memberFeatureIds() const
{
    return model().resolve<Array>(data_->memberFeatureIds_);
}

nlohmann::json GroupEntry::toJson() const
{
    return {
        {"type", "GroupEntry"},
        {"groupKey", groupKey() ? groupKey()->toJson() : nlohmann::json()},
        {"representativeFeatureId",
         representativeFeatureId() ? representativeFeatureId()->toJson() : nlohmann::json("")},
        {"geometry", geometry() ? geometry()->toJson() : nlohmann::json()},
        {"values", arrayToJson(values())},
        {"valueErrors", arrayToJson(model().resolve<Array>(data_->valueErrors_))},
        {"memberFeatureIds", arrayToJson(memberFeatureIds())},
    };
}

simfil::ValueType GroupEntry::type() const
{
    return simfil::ValueType::Object;
}

simfil::ModelNode::Ptr GroupEntry::at(int64_t index) const
{
    return get(keyAt(index));
}

uint32_t GroupEntry::size() const
{
    return 6;
}

simfil::ModelNode::Ptr GroupEntry::get(simfil::StringId const& field) const
{
    if (field == StringPool::ValueErrorsStr) return model().resolve(data_->valueErrors_);
    if (field == StringPool::GroupKeyStr) return groupKey();
    if (field == StringPool::RepresentativeFeatureIdStr) return representativeFeatureId();
    if (field == StringPool::GeometryStr) return geometry();
    if (field == StringPool::ValuesStr) return values();
    if (field == StringPool::MemberFeatureIdsStr) return memberFeatureIds();
    return {};
}

simfil::StringId GroupEntry::keyAt(int64_t index) const
{
    switch (index) {
    case 5: return StringPool::ValueErrorsStr;
    case 0: return StringPool::GroupKeyStr;
    case 1: return StringPool::RepresentativeFeatureIdStr;
    case 2: return StringPool::GeometryStr;
    case 3: return StringPool::ValuesStr;
    case 4: return StringPool::MemberFeatureIdsStr;
    default: return simfil::StringPool::Empty;
    }
}

bool GroupEntry::iterate(IterCallback const& callback) const
{
    for (uint32_t index = 0; index < size(); ++index) {
        if (auto value = at(index); value && !callback(*value)) {
            return false;
        }
    }
    return true;
}

TileSubsetChannel::TileSubsetChannel(
    Data* data,
    simfil::ModelConstPtr pool,
    simfil::ModelNodeAddress address,
    simfil::detail::mp_key key)
    : simfil::MandatoryDerivedModelNodeBase<PartitionSubsetLayer>(std::move(pool), address, key),
      data_(data)
{
}

std::string TileSubsetChannel::channelId() const
{
    return nodeStringValue(model().resolve(data_->channelId_));
}

Scope TileSubsetChannel::scope() const
{
    return data_->scope_;
}

uint32_t TileSubsetChannel::geometryTypes() const
{
    return data_->geometryTypes_;
}

bool TileSubsetChannel::hasWildcardGeometryName() const
{
    return !data_->geometryName_;
}

std::optional<std::string> TileSubsetChannel::geometryName() const
{
    if (hasWildcardGeometryName()) {
        return std::nullopt;
    }
    return nodeStringValue(model().resolve(data_->geometryName_));
}

size_t TileSubsetChannel::featureFieldCount() const
{
    auto fields = arrayAt(model(), data_->featureFields_);
    return fields ? fields->size() : 0;
}

std::string TileSubsetChannel::featureField(size_t index) const
{
    auto fields = arrayAt(model(), data_->featureFields_);
    if (!fields || index >= fields->size()) {
        raiseFmt("Feature field index {} is out of range.", index);
    }
    return nodeStringValue(fields->at(static_cast<int64_t>(index)));
}

std::vector<std::string> TileSubsetChannel::featureFields() const
{
    std::vector<std::string> result;
    result.reserve(featureFieldCount());
    for (size_t index = 0; index < featureFieldCount(); ++index) {
        result.push_back(featureField(index));
    }
    return result;
}

size_t TileSubsetChannel::entryFieldCount() const
{
    auto fields = arrayAt(model(), data_->entryFields_);
    return fields ? fields->size() : 0;
}

std::string TileSubsetChannel::entryField(size_t index) const
{
    auto fields = arrayAt(model(), data_->entryFields_);
    if (!fields || index >= fields->size()) {
        raiseFmt("Entry field index {} is out of range.", index);
    }
    return nodeStringValue(fields->at(static_cast<int64_t>(index)));
}

std::vector<std::string> TileSubsetChannel::entryFields() const
{
    std::vector<std::string> result;
    result.reserve(entryFieldCount());
    for (size_t index = 0; index < entryFieldCount(); ++index) {
        result.push_back(entryField(index));
    }
    return result;
}

size_t TileSubsetChannel::featureEntryCount() const
{
    auto entries = arrayAt(model(), data_->featureEntries_);
    return entries ? entries->size() : 0;
}

size_t TileSubsetChannel::attributeValidityEntryCount() const
{
    auto entries = arrayAt(model(), data_->attributeValidityEntries_);
    return entries ? entries->size() : 0;
}

size_t TileSubsetChannel::relationEntryCount() const
{
    auto entries = arrayAt(model(), data_->relationEntries_);
    return entries ? entries->size() : 0;
}

size_t TileSubsetChannel::groupEntryCount() const
{
    auto entries = arrayAt(model(), data_->groupEntries_);
    return entries ? entries->size() : 0;
}

size_t TileSubsetChannel::shapePointEntryCount() const
{
    auto entries = arrayAt(model(), data_->shapePointEntries_);
    return entries ? entries->size() : 0;
}

model_ptr<ShapePointEntry> TileSubsetChannel::shapePointEntryAt(size_t ordinal) const
{
    auto const entries = arrayAt(model(), data_->shapePointEntries_);
    if (!entries || ordinal >= entries->size())
        return {};
    return model().resolve<ShapePointEntry>(*entries->at(ordinal));
}

TileSubsetChannel::ShapePointHost TileSubsetChannel::newShapePointHost(
    model_ptr<FeatureId> const& featureId,
    std::span<simfil::ModelNode::Ptr const> values,
    std::span<ProjectedValueError const> valueErrors)
{
    if (scope() != Scope::ShapePoint || values.size() != featureFieldCount()) {
        raise("A shape-point host requires a shape-point channel and one slot per feature field.");
    }
    model().validateOwnedNode(featureId, "shape-point host feature ID");
    ShapePointHost host;
    host.channel_ = simfil::ModelNode::Ptr(*this);
    host.featureId_ = featureId->addr();
    host.values_ = model().newValueArray(values)->addr();
    host.errors_ = model().newValueErrors(valueErrors, values.size())->addr();
    return host;
}

TileSubsetChannel::ShapePointGeometry TileSubsetChannel::newShapePointGeometry(
    ShapePointHost const& host,
    uint32_t geometryOrdinal,
    GeomType sourceGeometryType,
    std::optional<std::string_view> geometryName)
{
    model().validateOwnedNode(host.channel_, "shape-point host channel");
    if (host.channel_->addr() != addr())
        raise("Shape-point host belongs to another channel.");
    if (sourceGeometryType > GeomType::Mesh) {
        raise("A bounds representation has no original shape points.");
    }
    if ((geometryTypes() & (1U << static_cast<unsigned>(sourceGeometryType))) == 0 ||
        (!hasWildcardGeometryName() && this->geometryName() != geometryName))
    {
        raise("Original geometry does not match the shape-point channel selector.");
    }
    auto& records = model().shapePointGeometries_;
    if (!simfil::ModelNodeAddress::checkIndex(records.size())) {
        raise<std::length_error>("Too many shape-point geometry records.");
    }
    ShapePointGeometry geometry;
    geometry.channel_ = host.channel_;
    geometry.record_ = static_cast<uint32_t>(records.size());
    records.emplace_back(ShapePointEntry::GeometryData{
        host.featureId_,
        host.values_,
        host.errors_,
        geometryOrdinal,
        sourceGeometryType,
        model().encodeGeometryName(geometryName),
    });
    return geometry;
}

model_ptr<ShapePointEntry> TileSubsetChannel::newShapePointEntry(
    ShapePointGeometry const& geometry,
    uint32_t pointIndex,
    Point const& position,
    std::span<simfil::ModelNode::Ptr const> values,
    std::span<ProjectedValueError const> valueErrors,
    std::optional<ShapePointSampleLocator> const& sample)
{
    model().validateOwnedNode(geometry.channel_, "shape-point geometry channel");
    if (geometry.channel_->addr() != addr() || values.size() != entryFieldCount()) {
        raise("Shape-point row requires its original channel and one slot per entry field.");
    }
    auto& rows = model().shapePointEntries_;
    if (!simfil::ModelNodeAddress::checkIndex(rows.size())) {
        raise<std::length_error>("Too many shape-point subset rows.");
    }
    auto index = static_cast<uint32_t>(rows.size());
    if (sample) {
        auto field = model().strings()->get(sample->fieldName_);
        if (!field)
            raise("Sample field was not registered by the source schema.");
        model().shapePointSamples_.emplace_back(ShapePointEntry::SampleData{
            index,
            sample->attributeIndex_,
            sample->candidateIndex_,
            field});
    }
    rows.emplace_back(ShapePointEntry::Data{
        geometry.record_,
        pointIndex,
        glm::vec3(position - model().geometryAnchor()),
        model().newValueArray(values)->addr(),
        model().newValueErrors(valueErrors, values.size())->addr(),
    });
    auto row = model().resolve<ShapePointEntry>(
        {PartitionSubsetLayer::ColumnId::ShapePointEntries, index});
    arrayAt(model(), data_->shapePointEntries_)->append(row);
    // newChannel initialized these counters. Increment the terminal count directly
    // to avoid rescanning unrelated channels at every vertex of a long source line.
    model().setInfo("Filter/Entries/ShapePoints#count", rows.size());
    auto& total = model().info_["Filter/Entries/Total#count"];
    if (total.is_number_unsigned()) {
        ++total.get_ref<nlohmann::json::number_unsigned_t&>();
    }
    else {
        model().updateEntryStatistics();
    }
    return row;
}

bool TileSubsetChannel::forEachShapePointEntry(
    std::function<bool(model_ptr<ShapePointEntry> const&)> const& callback) const
{
    return model().forEachEntry(data_->shapePointEntries_, callback);
}

size_t TileSubsetChannel::entryCount() const
{
    switch (scope()) {
    case Scope::Feature: return featureEntryCount();
    case Scope::Attribute: return attributeValidityEntryCount();
    case Scope::Relation: return relationEntryCount();
    case Scope::Group: return groupEntryCount();
    case Scope::ShapePoint: return shapePointEntryCount();
    }
    return 0;
}

model_ptr<FeatureEntry> TileSubsetChannel::newFeatureEntry(
    model_ptr<FeatureId> const& featureId,
    model_ptr<GeometryCollection> const& geometry,
    std::span<simfil::ModelNode::Ptr const> values,
    std::span<ProjectedValueError const> valueErrors)
{
    if (scope() != Scope::Feature && scope() != Scope::Relation) {
        raise("Feature entries are valid only in feature and relation channels.");
    }
    if (values.size() != featureFieldCount()) {
        raiseFmt(
            "Feature entry has {} values for {} feature fields.",
            values.size(),
            featureFieldCount());
    }
    auto entry = model().newFeatureEntry(featureId, geometry, values, valueErrors);
    arrayAt(model(), data_->featureEntries_)->append(entry);
    model().updateEntryStatistics();
    return entry;
}

model_ptr<AttributeValidityEntry> TileSubsetChannel::newAttributeValidityEntry(
    model_ptr<FeatureId> const& featureId,
    model_ptr<GeometryCollection> const& geometry,
    uint32_t attributeIndex,
    bool hasValidity,
    uint32_t validityIndex,
    uint32_t validityCount,
    std::span<simfil::ModelNode::Ptr const> hostValues,
    std::span<simfil::ModelNode::Ptr const> values,
    std::optional<std::string_view> attributeLayer,
    std::optional<std::string_view> attributeName,
    AttributeValidityEntry::GeometryDescriptionType geometryDescriptionType,
    model_ptr<FeatureId> const& transitionFromFeatureId,
    AttributeValidityEntry::TransitionEnd transitionFromConnectedEnd,
    model_ptr<FeatureId> const& transitionToFeatureId,
    AttributeValidityEntry::TransitionEnd transitionToConnectedEnd,
    uint32_t transitionPivotIndex,
    std::span<ProjectedValueError const> hostValueErrors,
    std::span<ProjectedValueError const> valueErrors)
{
    if (scope() != Scope::Attribute) {
        raise("Attribute-validity entries are valid only in attribute channels.");
    }
    if (hostValues.size() != featureFieldCount()) {
        raiseFmt(
            "Attribute-validity entry has {} host values for {} feature fields.",
            hostValues.size(),
            featureFieldCount());
    }
    if (values.size() != entryFieldCount()) {
        raiseFmt(
            "Attribute-validity entry has {} values for {} entry fields.",
            values.size(),
            entryFieldCount());
    }
    auto entry = model().newAttributeValidityEntry(
        featureId,
        geometry,
        attributeIndex,
        hasValidity,
        validityIndex,
        validityCount,
        hostValues,
        values,
        attributeLayer,
        attributeName,
        geometryDescriptionType,
        transitionFromFeatureId,
        transitionFromConnectedEnd,
        transitionToFeatureId,
        transitionToConnectedEnd,
        transitionPivotIndex,
        hostValueErrors,
        valueErrors);
    arrayAt(model(), data_->attributeValidityEntries_)->append(entry);
    model().updateEntryStatistics();
    return entry;
}

model_ptr<RelationEntry> TileSubsetChannel::newRelationEntry(
    std::string_view relationId,
    std::string_view name,
    std::string_view provenance,
    RelationDirection direction,
    bool twoway,
    model_ptr<FeatureEntry> const& source,
    model_ptr<FeatureEntry> const& target,
    model_ptr<GeometryCollection> const& sourceGeometry,
    model_ptr<GeometryCollection> const& targetGeometry,
    std::span<simfil::ModelNode::Ptr const> values,
    std::span<ProjectedValueError const> valueErrors)
{
    if (scope() != Scope::Relation) {
        raise("Relation entries are valid only in relation channels.");
    }
    if (values.size() != entryFieldCount()) {
        raiseFmt(
            "Relation entry has {} values for {} entry fields.",
            values.size(),
            entryFieldCount());
    }

    // Channel membership and layer ownership are separate checks: the layer
    // factory below rejects foreign handles even if their local addresses match.
    auto supportingEntries = arrayAt(model(), data_->featureEntries_);
    if (!source || !arrayContainsAddress(supportingEntries, source->addr()) ||
        !target || !arrayContainsAddress(supportingEntries, target->addr()))
    {
        raise("Relation endpoints must be supporting FeatureEntries of the same channel.");
    }

    auto entry = model().newRelationEntry(
        relationId,
        name,
        provenance,
        direction,
        twoway,
        source,
        target,
        sourceGeometry,
        targetGeometry,
        values,
        valueErrors);
    arrayAt(model(), data_->relationEntries_)->append(entry);
    model().updateEntryStatistics();
    return entry;
}

model_ptr<GroupEntry> TileSubsetChannel::newGroupEntry(
    simfil::ModelNode::Ptr const& groupKey,
    model_ptr<FeatureId> const& representativeFeatureId,
    model_ptr<GeometryCollection> const& geometry,
    std::span<simfil::ModelNode::Ptr const> values,
    std::span<model_ptr<FeatureId> const> memberFeatureIds,
    std::span<ProjectedValueError const> valueErrors)
{
    if (scope() != Scope::Group) {
        raise("Group entries are valid only in group channels.");
    }
    if (values.size() != entryFieldCount()) {
        raiseFmt(
            "Group entry has {} values for {} entry fields.",
            values.size(),
            entryFieldCount());
    }
    auto entry = model().newGroupEntry(
        groupKey,
        representativeFeatureId,
        geometry,
        values,
        memberFeatureIds,
        valueErrors);
    arrayAt(model(), data_->groupEntries_)->append(entry);
    model().updateEntryStatistics();
    return entry;
}

bool TileSubsetChannel::forEachFeatureEntry(
    std::function<bool(model_ptr<FeatureEntry> const&)> const& callback) const
{
    return model().forEachEntry(data_->featureEntries_, callback);
}

bool TileSubsetChannel::forEachAttributeValidityEntry(
    std::function<bool(model_ptr<AttributeValidityEntry> const&)> const& callback) const
{
    return model().forEachEntry(data_->attributeValidityEntries_, callback);
}

bool TileSubsetChannel::forEachRelationEntry(
    std::function<bool(model_ptr<RelationEntry> const&)> const& callback) const
{
    return model().forEachEntry(data_->relationEntries_, callback);
}

bool TileSubsetChannel::forEachGroupEntry(
    std::function<bool(model_ptr<GroupEntry> const&)> const& callback) const
{
    return model().forEachEntry(data_->groupEntries_, callback);
}

nlohmann::json TileSubsetChannel::toJson() const
{
    auto result = nlohmann::json::object({
        {"type", "TileSubsetChannel"},
        {"channelId", channelId()},
        {"scope", scope()},
        {"geometryTypes", geometryTypes()},
        {"geometryName", geometryName() ? nlohmann::json(*geometryName()) : nlohmann::json("*")},
        {"featureFields", featureFields()},
        {"entryFields", entryFields()},
        {"featureEntries", nlohmann::json::array()},
        {"attributeValidityEntries", nlohmann::json::array()},
        {"relationEntries", nlohmann::json::array()},
        {"groupEntries", nlohmann::json::array()},
    });
    if (scope() == Scope::ShapePoint) {
        result["shapePointEntries"] = nlohmann::json::array();
        forEachShapePointEntry(
            [&result](auto const& entry)
            {
                result["shapePointEntries"].push_back(entry->toJson());
                return true;
            });
    }
    forEachFeatureEntry([&](auto const& entry) {
        result["featureEntries"].push_back(entry->toJson());
        return true;
    });
    forEachAttributeValidityEntry([&](auto const& entry) {
        result["attributeValidityEntries"].push_back(entry->toJson());
        return true;
    });
    forEachRelationEntry([&](auto const& entry) {
        result["relationEntries"].push_back(entry->toJson());
        return true;
    });
    forEachGroupEntry([&](auto const& entry) {
        result["groupEntries"].push_back(entry->toJson());
        return true;
    });
    return result;
}

simfil::ValueType TileSubsetChannel::type() const
{
    return simfil::ValueType::Object;
}

simfil::ModelNode::Ptr TileSubsetChannel::at(int64_t index) const
{
    return get(keyAt(index));
}

uint32_t TileSubsetChannel::size() const
{
    return scope() == Scope::ShapePoint ? 11 : 10;
}

simfil::ModelNode::Ptr TileSubsetChannel::get(simfil::StringId const& field) const
{
    if (field == StringPool::ChannelIdStr) return model().resolve(data_->channelId_);
    if (field == StringPool::ScopeStr) {
        return model().newValue(nlohmann::json(scope()).get<std::string>());
    }
    if (field == StringPool::GeometryTypesStr) {
        return model().newValue(static_cast<int64_t>(geometryTypes()));
    }
    if (field == StringPool::GeometryNameStr) {
        return hasWildcardGeometryName()
            ? model().newValue("*")
            : model().resolve(data_->geometryName_);
    }
    if (field == StringPool::FeatureFieldsStr) return arrayAt(model(), data_->featureFields_);
    if (field == StringPool::EntryFieldsStr) return arrayAt(model(), data_->entryFields_);
    if (field == StringPool::FeatureEntriesStr) return arrayAt(model(), data_->featureEntries_);
    if (field == StringPool::AttributeValidityEntriesStr) {
        return arrayAt(model(), data_->attributeValidityEntries_);
    }
    if (field == StringPool::RelationEntriesStr) return arrayAt(model(), data_->relationEntries_);
    if (field == StringPool::ShapePointEntriesStr)
        return arrayAt(model(), data_->shapePointEntries_);
    if (field == StringPool::GroupEntriesStr) return arrayAt(model(), data_->groupEntries_);
    return {};
}

simfil::StringId TileSubsetChannel::keyAt(int64_t index) const
{
    switch (index) {
    case 0: return StringPool::ChannelIdStr;
    case 1: return StringPool::ScopeStr;
    case 2: return StringPool::GeometryTypesStr;
    case 3: return StringPool::GeometryNameStr;
    case 4: return StringPool::FeatureFieldsStr;
    case 5: return StringPool::EntryFieldsStr;
    case 6: return StringPool::FeatureEntriesStr;
    case 7: return StringPool::AttributeValidityEntriesStr;
    case 8: return StringPool::RelationEntriesStr;
    case 9: return StringPool::GroupEntriesStr;
    case 10:
        if (scope() == Scope::ShapePoint)
            return StringPool::ShapePointEntriesStr;
        return simfil::StringPool::Empty;
    default: return simfil::StringPool::Empty;
    }
}

bool TileSubsetChannel::iterate(IterCallback const& callback) const
{
    for (uint32_t index = 0; index < size(); ++index) {
        if (auto value = at(index); value && !callback(*value)) {
            return false;
        }
    }
    return true;
}

PartitionSubsetLayer::PartitionSubsetLayer(
    PartitionId tileId,
    std::string const& stringPoolId,
    std::string const& mapId,
    std::shared_ptr<LayerInfo> const& layerInfo,
    std::shared_ptr<simfil::StringPool> const& strings,
    std::string filterId,
    uint64_t generation)
    : PartitionFeatureModelLayerBase(tileId, stringPoolId, mapId, layerInfo, strings),
      geometryAnchor_(
          tileId.kind() == PartitionKind::Tile ?
              tileId.tileId().centerWgs84() :
              std::pair<double, double>{}),
      filterId_(std::move(filterId)),
      generation_(generation)
{
}

PartitionSubsetLayer::PartitionSubsetLayer(
    std::vector<uint8_t> const& input,
    LayerInfoResolveFun const& layerInfoResolveFun,
    StringPoolResolveFun const& stringPoolGetter,
    SchemaResolveFun const& schemas)
    : PartitionFeatureModelLayerBase(
          input,
          layerInfoResolveFun,
          stringPoolGetter,
          &deserializationOffsetBytes_,
          schemas),
      geometryAnchor_(
          partitionId_.kind() == PartitionKind::Tile ?
              partitionId_.tileId().centerWgs84() :
              std::pair<double, double>{})
{
    using Adapter = bitsery::InputBufferAdapter<std::vector<uint8_t>>;
    if (deserializationOffsetBytes_ > input.size()) {
        raise("Failed to read PartitionSubsetLayer: invalid deserialization offset.");
    }
    bitsery::Deserializer<Adapter> serializer(Adapter(
        input.begin() + static_cast<std::ptrdiff_t>(deserializationOffsetBytes_),
        input.end()));

    // Keep this prelude aligned with write(), readFilterIdentity() and
    // readMetadata(); callers can inspect it without resolving model columns.
    serializer.text1b(filterId_, std::numeric_limits<uint32_t>::max());
    serializer.value8b(generation_);
    serializer.value8b(geometryAnchor_.x);
    serializer.value8b(geometryAnchor_.y);
    serializer.value8b(geometryAnchor_.z);

    std::vector<DependencyWire> dependencyWire;
    serializer.container(
        dependencyWire,
        input.size(),
        [&input](auto& nested, DependencyWire& dependency)
        { readWriteDependencyWire(nested, dependency, input.size()); });
    std::vector<IssueWire> issueWire;
    serializer.container(
        issueWire,
        std::numeric_limits<uint32_t>::max(),
        [](auto& nested, IssueWire& issue) {
            readWriteIssueWire(nested, issue);
        });
    bool hasGlbAttachmentName = false;
    serializer.value1b(hasGlbAttachmentName);
    if (hasGlbAttachmentName) {
        std::string glbAttachmentName;
        serializer.text1b(
            glbAttachmentName,
            std::numeric_limits<uint32_t>::max());
        glbAttachmentName_ = std::move(glbAttachmentName);
    }
    readWriteDiagnostics(serializer, diagnostics_);
    serializer.object(channels_);
    serializer.object(featureEntries_);
    serializer.object(attributeValidityEntries_);
    serializer.object(relationEntries_);
    serializer.object(groupEntries_);
    serializer.object(shapePointGeometries_);
    serializer.object(shapePointEntries_);
    serializer.object(shapePointSamples_);
    serializer.object(traces_);
    readWriteCommonColumns(serializer);

    if (serializer.adapter().error() != bitsery::ReaderError::NoError) {
        raiseFmt(
            "Failed to read PartitionSubsetLayer: Error {}",
            static_cast<std::underlying_type_t<bitsery::ReaderError>>(
                serializer.adapter().error()));
    }

    dependencies_ = decodeDependencies(std::move(dependencyWire));
    issues_.reserve(issueWire.size());
    for (auto&& issue : issueWire) {
        issues_.push_back({
            std::move(issue.channelId_),
            std::move(issue.expression_),
            issue.scope_,
            std::move(issue.message_),
            issue.occurrenceCount_,
        });
    }

    std::optional<uint32_t> previous;
    for (auto const& sample : shapePointSamples_) {
        if (sample.row_ >= shapePointEntries_.size() || (previous && sample.row_ <= *previous) ||
            sample.reserved_ || !sample.field_ || !strings()->resolve(sample.field_))
            raise("Invalid sparse shape-point sample locator.");
        previous = sample.row_;
    }
    validateGeometryNameStorage();
    auto const modelOffset =
        deserializationOffsetBytes_ + serializer.adapter().currentReadPos();
    if (auto result = ModelPool::read(input, modelOffset); !result) {
        raise(result.error().message);
    }
    // Imported types already retain every graph; the transport resolver is construction-only.
    setSchemaResolver({});
}

PartitionSubsetLayer::~PartitionSubsetLayer() = default;

/** Read only the base header and filter identity; bytesRead stops before the anchor. */
FilterIdentity PartitionSubsetLayer::readFilterIdentity(
    std::vector<uint8_t> const& input,
    LayerInfoResolveFun const& layerInfoResolveFun,
    size_t* bytesRead)
{
    size_t offset = 0;
    PartitionLayer base(input, layerInfoResolveFun, &offset);
    using Adapter = bitsery::InputBufferAdapter<std::vector<uint8_t>>;
    if (offset > input.size()) {
        raise("Failed to read PartitionSubsetLayer identity: invalid base-layer offset.");
    }
    bitsery::Deserializer<Adapter> serializer(Adapter(
        input.begin() + static_cast<std::ptrdiff_t>(offset),
        input.end()));
    FilterIdentity result;
    serializer.text1b(result.filterId_, input.size());
    serializer.value8b(result.generation_);
    if (serializer.adapter().error() != bitsery::ReaderError::NoError) {
        raise("Failed to read PartitionSubsetLayer identity.");
    }
    if (bytesRead) {
        *bytesRead = offset + serializer.adapter().currentReadPos();
    }
    return result;
}

/**
 * Read dependency/issue/attachment metadata without decoding model columns or
 * requiring a string pool. bytesRead stops before diagnostics, not at payload end.
 */
TileSubsetLayerMetadata PartitionSubsetLayer::readMetadata(
    std::vector<uint8_t> const& input,
    LayerInfoResolveFun const& layerInfoResolveFun,
    size_t* bytesRead)
{
    size_t offset = 0;
    TileSubsetLayerMetadata result;
    result.identity_ = readFilterIdentity(
        input,
        layerInfoResolveFun,
        &offset);

    using Adapter = bitsery::InputBufferAdapter<std::vector<uint8_t>>;
    if (offset > input.size()) {
        raise("Failed to read PartitionSubsetLayer metadata: invalid prelude offset.");
    }
    bitsery::Deserializer<Adapter> serializer(Adapter(
        input.begin() + static_cast<std::ptrdiff_t>(offset),
        input.end()));

    // The anchor belongs to the prelude but is not part of this metadata result.
    Point ignoredGeometryAnchor;
    serializer.value8b(ignoredGeometryAnchor.x);
    serializer.value8b(ignoredGeometryAnchor.y);
    serializer.value8b(ignoredGeometryAnchor.z);

    std::vector<DependencyWire> dependencyWire;
    // Bound declared counts and text lengths by available bytes before allocating.
    serializer.container(
        dependencyWire,
        input.size() / 5,
        [&input](auto& nested, DependencyWire& dependency)
        { readWriteDependencyWire(nested, dependency, input.size()); });
    std::vector<IssueWire> issueWire;
    serializer.container(
        issueWire,
        input.size() / 12,
        [&](auto& nested, IssueWire& issue) {
            readWriteIssueWire(nested, issue, input.size());
        });
    bool hasGlbAttachmentName = false;
    serializer.value1b(hasGlbAttachmentName);
    if (hasGlbAttachmentName) {
        std::string glbAttachmentName;
        serializer.text1b(
            glbAttachmentName,
            input.size());
        result.glbAttachmentName_ = std::move(glbAttachmentName);
    }

    if (serializer.adapter().error() != bitsery::ReaderError::NoError) {
        raise("Failed to read PartitionSubsetLayer metadata.");
    }

    result.dependencies_ = decodeDependencies(std::move(dependencyWire));
    result.issues_.reserve(issueWire.size());
    for (auto&& issue : issueWire) {
        result.issues_.push_back({
            std::move(issue.channelId_),
            std::move(issue.expression_),
            issue.scope_,
            std::move(issue.message_),
            issue.occurrenceCount_,
        });
    }
    if (bytesRead) {
        *bytesRead = offset + serializer.adapter().currentReadPos();
    }
    return result;
}

std::string const& PartitionSubsetLayer::filterId() const
{
    return filterId_;
}

uint64_t PartitionSubsetLayer::generation() const
{
    return generation_;
}

void PartitionSubsetLayer::adoptSourceInfo(PartitionFeatureLayer const& source)
{
    setTimestamp(source.timestamp());
    setTtl(source.ttl());
    setInfo(source.info());
    setLegalInfo(source.legalInfo());
    setWarnings(source.warnings());
}

/**
 * Reject conflicting providers or feature counts for the same partition
 * before replacing the existing dependency vector.
 */
void PartitionSubsetLayer::setDependencies(std::vector<TileSubsetDependency> dependencies)
{
    std::sort(
        dependencies.begin(),
        dependencies.end(),
        [](auto const& left, auto const& right) {
            return left.sourceTileKey_ < right.sourceTileKey_;
        });
    std::vector<TileSubsetDependency> normalized;
    normalized.reserve(dependencies.size());
    for (auto&& dependency : dependencies) {
        if (!normalized.empty() &&
            normalized.back().sourceTileKey_ == dependency.sourceTileKey_)
        {
            if (normalized.back() != dependency)
            {
                raiseFmt(
                    "Conflicting source metadata for dependency {}.",
                    dependency.sourceTileKey_.toString());
            }
            continue;
        }
        normalized.push_back(std::move(dependency));
    }

    dependencies_ = std::move(normalized);
}

TileSubsetDependency TileSubsetDependency::fromSource(PartitionFeatureLayer const& source)
{
    if (source.size() > std::numeric_limits<uint32_t>::max())
        throw std::length_error("Feature count exceeds the subset dependency representation.");
    return {
        source.id(), static_cast<uint32_t>(source.size()),
        source.sourceId()};
}

void PartitionSubsetLayer::addDependency(TileSubsetDependency dependency)
{
    auto dependencies = dependencies_;
    dependencies.push_back(std::move(dependency));
    setDependencies(std::move(dependencies));
}

std::vector<TileSubsetDependency> const& PartitionSubsetLayer::dependencies() const
{
    return dependencies_;
}

TileSubsetDependency const* PartitionSubsetLayer::localSourceDependency() const
{
    auto const outputKey = id();
    auto found = std::find_if(
        dependencies_.begin(),
        dependencies_.end(),
        [&](auto const& dependency) {
            return dependency.sourceTileKey_ == outputKey;
        });
    return found == dependencies_.end() ? nullptr : std::to_address(found);
}

std::optional<uint32_t> PartitionSubsetLayer::localSourceFeatureCount() const
{
    if (auto const* dependency = localSourceDependency())
        return dependency->sourceFeatureCount_;
    return std::nullopt;
}

void PartitionSubsetLayer::addIssue(FilterIssue issue)
{
    issues_.push_back(std::move(issue));
}

std::vector<FilterIssue> const& PartitionSubsetLayer::issues() const
{
    return issues_;
}

void PartitionSubsetLayer::setDiagnostics(simfil::Diagnostics const& diagnostics)
{
    // Input must be independent of diagnostics_: replacement clears the
    // destination before append(), so a self-alias would also clear the source.
    diagnostics_.exprIndex_.clear();
    diagnostics_.fieldData_.clear();
    diagnostics_.comparisonData_.clear();
    diagnostics_.append(diagnostics);
}

simfil::Diagnostics const& PartitionSubsetLayer::diagnostics() const
{
    return diagnostics_;
}

tl::expected<model_ptr<Array>, simfil::Error> PartitionSubsetLayer::copyProjectedValues(
    std::span<simfil::Value const> values, bool mayContainPointTypes)
{
    simfil::ModelPool::CopyOptions options;
    if (mayContainPointTypes) {
        auto info = layerInfo();
        options.schemaRemap = [owner = info ? info->schemaOwner() : nullptr](simfil::SchemaType const& type)
        {
            if (owner)
                return owner->pointResultType(type);
            if (isPublishedPointQueryPool(type.pool()))
                throw std::invalid_argument("Cannot publish point values without their source schema.");
            return type;
        };
    }
    try {
        // Walking a projected compound may force an otherwise unread lazy point field.
        PointQueryError::Capture errors;
        auto result = copySequence(values, options);
        errors.rethrowIfFailed();
        return result;
    }
    catch (PointQueryError const& error) {
        return tl::unexpected(simfil::Error{simfil::Error::RuntimeError, error.what()});
    }
}

/**
 * Replace trace rows in name order and copy their values into this model. A failed
 * copy records an issue and keeps an empty value sequence for that trace.
 */
void PartitionSubsetLayer::setTraces(std::map<std::string, simfil::Trace> traces)
{
    traces_.clear();
    for (auto&& [name, trace] : traces) {
        auto values = copyProjectedValues(trace.values, true);
        if (!values) {
            addIssue({"", name, Scope::Feature,
                fmt::format("Trace materialization failure: {}", values.error().message), 1});
            values = newArray(1, true);
        }
        auto nameNode = newValue(name);
        traces_.emplace_back(FilterTrace::Data{
            nameNode->addr(),
            (*values)->addr(),
            static_cast<uint64_t>(trace.calls),
            static_cast<int64_t>(trace.totalus.count()),
        });
    }
}

size_t PartitionSubsetLayer::traceCount() const
{
    return traces_.size();
}

model_ptr<FilterTrace> PartitionSubsetLayer::traceAt(size_t index) const
{
    if (index >= traces_.size()) {
        return {};
    }
    return resolve<FilterTrace>({
        ColumnId::FilterTraces,
        static_cast<uint32_t>(index),
    });
}

void PartitionSubsetLayer::setGlbAttachmentName(std::optional<std::string> name)
{
    if (name && name->empty()) {
        raise("A GLB attachment name must not be empty.");
    }
    glbAttachmentName_ = std::move(name);
}

std::optional<std::string> const& PartitionSubsetLayer::glbAttachmentName() const
{
    return glbAttachmentName_;
}

/**
 * Store one already-owned result array per projected expression, without cloning
 * it. Empty projections share storage; validation failure does not roll back pool
 * allocations made earlier in this call.
 */
model_ptr<Array> PartitionSubsetLayer::newValueArray(std::span<simfil::ModelNode::Ptr const> values)
{
    if (values.empty()) {
        return sharedEmptyArray();
    }
    auto created = tryNewArray(values.size(), true);
    if (!created)
        raise<std::length_error>(created.error().message);
    auto array = *created;
    for (auto const& value : values) {
        if (!value || value->type() != simfil::ValueType::Array) {
            raise("Each projected expression requires a result sequence (array).");
        }
        validateOwnedNode(value, "projected value");
        array->append(value);
    }
    return array;
}

/** Materialize validated error records using the subset's fixed protocol field IDs. */
model_ptr<Array> PartitionSubsetLayer::newValueErrors(
    std::span<ProjectedValueError const> errors, size_t expressionCount)
{
    if (errors.empty()) {
        return sharedEmptyArray();
    }
    auto created = tryNewArray(errors.size(), true);
    if (!created)
        raise<std::length_error>(created.error().message);
    auto array = *created;
    for (auto const& error : errors) {
        if (error.expressionIndex_ >= expressionCount ||
            (error.stage_ != "compilation" && error.stage_ != "evaluation" &&
             error.stage_ != "materialization"))
        {
            raise("Invalid projected-value error index or stage.");
        }
        auto createdEntry = tryNewObject(3, true);
        if (!createdEntry)
            raise<std::length_error>(createdEntry.error().message);
        auto entry = *createdEntry;
        auto addValue = [&](std::string_view key, auto const& value)
        {
            auto node = tryNewValue(value);
            if (!node)
                raise<std::length_error>(node.error().message);
            if (auto added = entry->addField(key, *node); !added)
                raise(added.error().message);
        };
        addValue("expressionIndex", static_cast<int64_t>(error.expressionIndex_));
        addValue("stage", error.stage_);
        addValue("message", error.message_);
        array->append(entry);
    }
    return array;
}

/** Decode the error-record shape produced by newValueErrors; this is not a validator. */
std::vector<ProjectedValueError> PartitionSubsetLayer::readValueErrors(
    simfil::ModelNodeAddress address) const
{
    std::vector<ProjectedValueError> result;
    auto array = resolve<Array>(address);
    if (!array) return result;
    result.reserve(array->size());
    for (uint32_t index = 0; index < array->size(); ++index) {
        auto entry = array->at(index);
        result.push_back({
            static_cast<uint32_t>(std::get<int64_t>(entry->get(StringPool::ExpressionIndexStr)->value())),
            nodeStringValue(entry->get(StringPool::StageStr)),
            nodeStringValue(entry->get(StringPool::MessageStr)),
        });
    }
    return result;
}

model_ptr<Array> PartitionSubsetLayer::newStringArray(std::span<std::string const> values)
{
    if (values.empty()) {
        return sharedEmptyArray();
    }
    auto array = newArray(values.size(), true);
    for (auto const& value : values) {
        array->append(newValue(value));
    }
    return array;
}

/**
 * Reuse one empty array for absent fields, values and errors. Callers must treat
 * it as immutable because appending would change every record sharing its address.
 */
model_ptr<Array> PartitionSubsetLayer::sharedEmptyArray()
{
    if (!sharedEmptyArrayAddress_) {
        sharedEmptyArrayAddress_ = newArray(1, true)->addr();
    }
    return resolve<Array>(sharedEmptyArrayAddress_);
}

model_ptr<TileSubsetChannel> PartitionSubsetLayer::newChannel(
    std::string_view channelId,
    Scope scope,
    uint32_t geometryTypes,
    std::optional<std::string_view> geometryName,
    std::span<std::string const> featureFields,
    std::span<std::string const> entryFields)
{
    if (channelId.empty()) {
        raise("A subset channel requires a non-empty channelId.");
    }
    for (size_t index = 0; index < size(); ++index) {
        if (at(index)->channelId() == channelId) {
            raiseFmt("Duplicate subset channelId '{}'.", channelId);
        }
    }
    if (scope == Scope::Feature && !entryFields.empty()) {
        raise("Feature channels store all projections in featureFields.");
    }
    if (scope == Scope::Group && !featureFields.empty()) {
        raise("Group channels store all projections in entryFields.");
    }
    if (geometryName && geometryName->empty()) {
        raise("A concrete geometry-name selector must not be empty.");
    }

    auto channelIdNode = newValue(channelId);
    simfil::ModelNodeAddress geometryNameAddress;
    if (geometryName) {
        geometryNameAddress = newValue(*geometryName)->addr();
    }
    auto featureFieldArray = newStringArray(featureFields);
    auto entryFieldArray = newStringArray(entryFields);
    auto featureEntries = newArray(1);
    auto attributeEntries = newArray(1);
    auto relationEntries = newArray(1);
    auto groupEntries = newArray(1);
    auto shapePointEntries = scope == Scope::ShapePoint ?
        static_cast<simfil::ArrayIndex>(newArray(1)->addr().index()) :
        simfil::InvalidArrayIndex;

    if (!simfil::ModelNodeAddress::checkIndex(channels_.size()))
        raise<std::length_error>("Model node index exceeds its 24-bit representation");
    auto const index = static_cast<uint32_t>(channels_.size());
    channels_.emplace_back(TileSubsetChannel::Data{
        channelIdNode->addr(),
        geometryNameAddress,
        static_cast<simfil::ArrayIndex>(featureFieldArray->addr().index()),
        static_cast<simfil::ArrayIndex>(entryFieldArray->addr().index()),
        static_cast<simfil::ArrayIndex>(featureEntries->addr().index()),
        static_cast<simfil::ArrayIndex>(attributeEntries->addr().index()),
        static_cast<simfil::ArrayIndex>(relationEntries->addr().index()),
        static_cast<simfil::ArrayIndex>(groupEntries->addr().index()),
        shapePointEntries,
        geometryTypes,
        scope,
    });
    auto channel = TileSubsetChannel(
        &channels_.back(),
        shared_from_this(),
        {ColumnId::SubsetChannels, index},
        mpKey_);
    addRoot(simfil::ModelNode::Ptr(channel));
    updateEntryStatistics();
    return channel;
}

model_ptr<FeatureEntry> PartitionSubsetLayer::newFeatureEntry(
    model_ptr<FeatureId> const& featureId,
    model_ptr<GeometryCollection> const& geometry,
    std::span<simfil::ModelNode::Ptr const> values,
    std::span<ProjectedValueError const> valueErrors)
{
    validateOwnedNode(featureId, "feature entry id");
    validateOwnedNode(geometry, "feature entry geometry");
    auto valueArray = newValueArray(values);
    if (!simfil::ModelNodeAddress::checkIndex(featureEntries_.size()))
        raise<std::length_error>("Model node index exceeds its 24-bit representation");
    auto const index = static_cast<uint32_t>(featureEntries_.size());
    featureEntries_.emplace_back(FeatureEntry::Data{
        featureId->addr(),
        geometry->addr(),
        valueArray->addr(),
        newValueErrors(valueErrors, values.size())->addr(),
    });
    return FeatureEntry(
        &featureEntries_.back(),
        shared_from_this(),
        {ColumnId::FeatureEntries, index},
        mpKey_);
}

model_ptr<AttributeValidityEntry> PartitionSubsetLayer::newAttributeValidityEntry(
    model_ptr<FeatureId> const& featureId,
    model_ptr<GeometryCollection> const& geometry,
    uint32_t attributeIndex,
    bool hasValidity,
    uint32_t validityIndex,
    uint32_t validityCount,
    std::span<simfil::ModelNode::Ptr const> hostValues,
    std::span<simfil::ModelNode::Ptr const> values,
    std::optional<std::string_view> attributeLayer,
    std::optional<std::string_view> attributeName,
    AttributeValidityEntry::GeometryDescriptionType geometryDescriptionType,
    model_ptr<FeatureId> const& transitionFromFeatureId,
    AttributeValidityEntry::TransitionEnd transitionFromConnectedEnd,
    model_ptr<FeatureId> const& transitionToFeatureId,
    AttributeValidityEntry::TransitionEnd transitionToConnectedEnd,
    uint32_t transitionPivotIndex,
    std::span<ProjectedValueError const> hostValueErrors,
    std::span<ProjectedValueError const> valueErrors)
{
    validateOwnedNode(featureId, "attribute-validity feature id");
    validateOwnedNode(geometry, "attribute-validity geometry");
    if (validityCount == 0 || validityIndex >= validityCount) {
        raiseFmt(
            "Validity index {} is invalid for count {}.",
            validityIndex,
            validityCount);
    }
    simfil::ModelNodeAddress transitionFromAddress;
    simfil::ModelNodeAddress transitionToAddress;
    uint8_t transitionConnectedEnds = 0;
    if (geometryDescriptionType == ValidityData::FeatureTransition) {
        validateOwnedNode(
            transitionFromFeatureId,
            "attribute-validity transition source feature id");
        validateOwnedNode(
            transitionToFeatureId,
            "attribute-validity transition target feature id");
        if (!transitionFromFeatureId || !transitionToFeatureId ||
            transitionPivotIndex ==
                AttributeValidityEntry::InvalidTransitionPivotIndex)
        {
            raise(
                "Feature-transition entries require source/target IDs and a pivot index.");
        }
        bool validPivot = false;
        uint32_t lineCount = 0;
        geometry->forEachGeometry([&](auto const& candidate) {
            if (candidate && candidate->geomType() == GeomType::Line) {
                ++lineCount;
                validPivot = transitionPivotIndex < candidate->numPoints();
            }
            return true;
        });
        if (lineCount != 1 || !validPivot) {
            raise(
                "Feature-transition entries require one line and an in-range pivot index.");
        }
        transitionFromAddress = transitionFromFeatureId->addr();
        transitionToAddress = transitionToFeatureId->addr();
        transitionConnectedEnds = static_cast<uint8_t>(
            static_cast<uint8_t>(transitionFromConnectedEnd) |
            (static_cast<uint8_t>(transitionToConnectedEnd) << 1U));
    }
    else {
        transitionPivotIndex =
            AttributeValidityEntry::InvalidTransitionPivotIndex;
    }

    // Transition metadata is validated before installing ordinary projections.
    auto hostValueArray = newValueArray(hostValues);
    auto valueArray = newValueArray(values);
    simfil::ModelNodeAddress layerAddress;
    simfil::ModelNodeAddress nameAddress;
    if (attributeLayer) layerAddress = newValue(*attributeLayer)->addr();
    if (attributeName) nameAddress = newValue(*attributeName)->addr();

    if (!simfil::ModelNodeAddress::checkIndex(attributeValidityEntries_.size()))
        raise<std::length_error>("Model node index exceeds its 24-bit representation");
    auto const index = static_cast<uint32_t>(attributeValidityEntries_.size());
    attributeValidityEntries_.emplace_back(AttributeValidityEntry::Data{
        featureId->addr(),
        geometry->addr(),
        hostValueArray->addr(),
        valueArray->addr(),
        newValueErrors(hostValueErrors, hostValues.size())->addr(),
        newValueErrors(valueErrors, values.size())->addr(),
        layerAddress,
        nameAddress,
        transitionFromAddress,
        transitionToAddress,
        attributeIndex,
        validityIndex,
        validityCount,
        transitionPivotIndex,
        geometryDescriptionType,
        transitionConnectedEnds,
        hasValidity,
    });
    return AttributeValidityEntry(
        &attributeValidityEntries_.back(),
        shared_from_this(),
        {ColumnId::AttributeValidityEntries, index},
        mpKey_);
}

model_ptr<RelationEntry> PartitionSubsetLayer::newRelationEntry(
    std::string_view relationId,
    std::string_view name,
    std::string_view provenance,
    RelationDirection direction,
    bool twoway,
    model_ptr<FeatureEntry> const& source,
    model_ptr<FeatureEntry> const& target,
    model_ptr<GeometryCollection> const& sourceGeometry,
    model_ptr<GeometryCollection> const& targetGeometry,
    std::span<simfil::ModelNode::Ptr const> values,
    std::span<ProjectedValueError const> valueErrors)
{
    if (relationId.empty()) {
        raise("A relation entry requires a stable relationId.");
    }
    validateOwnedNode(source, "relation source");
    validateOwnedNode(target, "relation target");
    validateOwnedNode(sourceGeometry, "relation source geometry");
    validateOwnedNode(targetGeometry, "relation target geometry");
    auto relationIdNode = newValue(relationId);
    auto nameNode = newValue(name);
    auto provenanceNode = newValue(provenance);
    auto valueArray = newValueArray(values);

    if (!simfil::ModelNodeAddress::checkIndex(relationEntries_.size()))
        raise<std::length_error>("Model node index exceeds its 24-bit representation");
    auto const index = static_cast<uint32_t>(relationEntries_.size());
    relationEntries_.emplace_back(RelationEntry::Data{
        relationIdNode->addr(),
        nameNode->addr(),
        provenanceNode->addr(),
        source->addr(),
        target->addr(),
        sourceGeometry->addr(),
        targetGeometry->addr(),
        valueArray->addr(),
        newValueErrors(valueErrors, values.size())->addr(),
        direction,
        twoway,
    });
    return RelationEntry(
        &relationEntries_.back(),
        shared_from_this(),
        {ColumnId::RelationEntries, index},
        mpKey_);
}

model_ptr<GroupEntry> PartitionSubsetLayer::newGroupEntry(
    simfil::ModelNode::Ptr const& groupKey,
    model_ptr<FeatureId> const& representativeFeatureId,
    model_ptr<GeometryCollection> const& geometry,
    std::span<simfil::ModelNode::Ptr const> values,
    std::span<model_ptr<FeatureId> const> memberFeatureIds,
    std::span<ProjectedValueError const> valueErrors)
{
    validateOwnedNode(groupKey, "group key");
    validateOwnedNode(representativeFeatureId, "group representative feature id");
    validateOwnedNode(geometry, "group geometry");
    auto valueArray = newValueArray(values);

    std::vector<model_ptr<FeatureId>> sortedMembers(
        memberFeatureIds.begin(),
        memberFeatureIds.end());
    for (auto const& member : sortedMembers) {
        validateOwnedNode(member, "group member feature id");
    }
    // Order member references by JSON value while retaining repeated IDs.
    // Stable sorting preserves input order for equal values.
    std::stable_sort(
        sortedMembers.begin(),
        sortedMembers.end(),
        [](auto const& left, auto const& right) { return left->toJson() < right->toJson(); });
    auto members = newArray(std::max<size_t>(1, sortedMembers.size()), true);
    for (auto const& member : sortedMembers) {
        members->append(member);
    }

    if (!simfil::ModelNodeAddress::checkIndex(groupEntries_.size()))
        raise<std::length_error>("Model node index exceeds its 24-bit representation");
    auto const index = static_cast<uint32_t>(groupEntries_.size());
    groupEntries_.emplace_back(GroupEntry::Data{
        groupKey->addr(),
        representativeFeatureId->addr(),
        geometry->addr(),
        valueArray->addr(),
        newValueErrors(valueErrors, values.size())->addr(),
        members->addr(),
    });
    return GroupEntry(
        &groupEntries_.back(),
        shared_from_this(),
        {ColumnId::GroupEntries, index},
        mpKey_);
}

model_ptr<GeometryCollection>
PartitionSubsetLayer::newGeometryCollection(size_t initialCapacity, bool fixedSize)
{
    if (!arrayMemberStorage().check_capacity(initialCapacity, fixedSize))
        raise<std::length_error>("Geometry collection capacity exceeds model storage representation");
    auto index = arrayMemberStorage().new_array(initialCapacity, fixedSize);
    return GeometryCollection(
        shared_from_this(),
        {ColumnId::GeometryCollections, static_cast<uint32_t>(index)},
        mpKey_);
}

model_ptr<Geometry>
PartitionSubsetLayer::newGeometry(GeomType geomType, size_t initialCapacity, bool fixedSize)
{
    initialCapacity = std::max<size_t>(1, initialCapacity);
    auto const capacity = geomType == GeomType::AABB ? 2 :
        geomType == GeomType::GltfNodeIndex ? 3 : initialCapacity;
    if (!vertexBufferStorage().check_capacity(
            capacity, fixedSize || geomType == GeomType::AABB || geomType == GeomType::GltfNodeIndex))
        raise<std::length_error>("Geometry capacity exceeds model storage representation");
    auto makeGeometry = [this](uint8_t column, simfil::ArrayIndex index) {
        return Geometry(
            shared_from_this(),
            {column, static_cast<uint32_t>(index)},
            mpKey_);
    };
    switch (geomType) {
    case GeomType::Points:
        return makeGeometry(
            ColumnId::PointGeometries,
            vertexBufferStorage().new_array(initialCapacity, fixedSize));
    case GeomType::Line:
        return makeGeometry(
            ColumnId::LineGeometries,
            vertexBufferStorage().new_array(initialCapacity, fixedSize));
    case GeomType::Polygon:
        return makeGeometry(
            ColumnId::PolygonGeometries,
            vertexBufferStorage().new_array(initialCapacity, fixedSize));
    case GeomType::Mesh:
        return makeGeometry(
            ColumnId::MeshGeometries,
            vertexBufferStorage().new_array(initialCapacity, fixedSize));
    case GeomType::AABB:
        return makeGeometry(
            ColumnId::AabbGeometries,
            vertexBufferStorage().new_array(2, true));
    case GeomType::GltfNodeIndex:
        return makeGeometry(
            ColumnId::GltfNodeIndexGeometries,
            vertexBufferStorage().new_array(3, true));
    }
    raise("Unsupported geometry type.");
    return {};
}

model_ptr<Geometry> PartitionSubsetLayer::newGeometryView(
    GeomType geomType,
    uint32_t offset,
    uint32_t size,
    model_ptr<Geometry> const& base)
{
    validateOwnedNode(base, "geometry-view base");
    if (geomType == GeomType::AABB || geomType == GeomType::GltfNodeIndex ||
        base->geomType() == GeomType::AABB ||
        base->geomType() == GeomType::GltfNodeIndex)
    {
        raise("Geometry views require point-buffer-backed geometries.");
    }
    auto const address = appendGeometryView({
        geomType,
        offset,
        size,
        base->addr(),
    });
    return Geometry(
        &geomViews_.at(address.index()),
        shared_from_this(),
        address,
        mpKey_);
}

model_ptr<SourceDataReferenceCollection>
PartitionSubsetLayer::newSourceDataReferenceCollection(std::span<QualifiedSourceDataReference> list)
{
    auto const index = static_cast<uint32_t>(sourceDataReferences_.size());
    auto const size = static_cast<uint32_t>(list.size());
    auto const address = appendSourceDataReferences(list);
    return SourceDataReferenceCollection(
        index,
        size,
        shared_from_this(),
        address,
        mpKey_);
}

/**
 * Refresh derived statistics, then append header, metadata, typed columns and the
 * model pool in reader order. A later failure does not retract bytes already written.
 */
tl::expected<void, simfil::Error> PartitionSubsetLayer::write(std::ostream& outputStream)
{
    updateEntryStatistics();
    setInfo("Filter/Geometry/Vertices#count", numVertices());
    if (auto result = PartitionLayer::write(outputStream); !result) {
        return result;
    }
    bitsery::Serializer<bitsery::OutputStreamAdapter> serializer(outputStream);
    serializer.text1b(filterId_, std::numeric_limits<uint32_t>::max());
    serializer.value8b(generation_);
    serializer.value8b(geometryAnchor_.x);
    serializer.value8b(geometryAnchor_.y);
    serializer.value8b(geometryAnchor_.z);

    std::vector<DependencyWire> dependencyWire;
    dependencyWire.reserve(dependencies_.size());
    for (auto const& dependency : dependencies_) {
        dependencyWire.push_back({
            dependency.sourceTileKey_.toString(),
            dependency.sourceFeatureCount_,
            dependency.sourceId_,
        });
    }
    serializer.container(
        dependencyWire,
        std::numeric_limits<uint32_t>::max(),
        [](auto& nested, DependencyWire& dependency) {
            readWriteDependencyWire(nested, dependency);
        });
    std::vector<IssueWire> issueWire;
    issueWire.reserve(issues_.size());
    for (auto const& issue : issues_) {
        issueWire.push_back({
            issue.channelId_,
            issue.expression_,
            issue.scope_,
            issue.message_,
            issue.occurrenceCount_,
        });
    }
    serializer.container(
        issueWire,
        std::numeric_limits<uint32_t>::max(),
        [](auto& nested, IssueWire& issue) {
            readWriteIssueWire(nested, issue);
        });
    bool hasGlbAttachmentName = glbAttachmentName_.has_value();
    serializer.value1b(hasGlbAttachmentName);
    if (hasGlbAttachmentName) {
        serializer.text1b(
            *glbAttachmentName_,
            std::numeric_limits<uint32_t>::max());
    }
    readWriteDiagnostics(serializer, diagnostics_);
    serializer.object(channels_);
    serializer.object(featureEntries_);
    serializer.object(attributeValidityEntries_);
    serializer.object(relationEntries_);
    serializer.object(groupEntries_);
    serializer.object(shapePointGeometries_);
    serializer.object(shapePointEntries_);
    serializer.object(shapePointSamples_);
    serializer.object(traces_);
    readWriteCommonColumns(serializer);
    return ModelPool::write(outputStream);
}

nlohmann::json PartitionSubsetLayer::toJson() const
{
    auto result = nlohmann::json::object({
        {"type", "PartitionSubsetLayer"},
        {"partition", partitionId_.toJson()},
        {"mapId", mapId_},
        {"mapgetLayerId", layerInfo_->layerId_},
        {"filterId", filterId_},
        {"generation", generation_},
        {"geometryAnchor",
         {
             geometryAnchor_.x,
             geometryAnchor_.y,
             geometryAnchor_.z,
         }},
        {"info", info_},
        {"dependencies", nlohmann::json::array()},
        {"issues", nlohmann::json::array()},
        {"channels", nlohmann::json::array()},
    });
    addDiagnosticsToJson(result);
    if (partitionId_.kind() == PartitionKind::Tile)
        result["mapgetTileId"] = partitionId_.value();
    if (glbAttachmentName_) {
        result["glbAttachmentName"] = *glbAttachmentName_;
    }
    for (auto const& dependency : dependencies_) {
        result["dependencies"].push_back({
            {"sourceTileKey", dependency.sourceTileKey_.toString()},
            {"sourceFeatureCount", dependency.sourceFeatureCount_},
            {"sourceId", dependency.sourceId_},
        });
    }
    for (auto const& issue : issues_) {
        result["issues"].push_back({
            {"channelId", issue.channelId_},
            {"expression", issue.expression_},
            {"scope", issue.scope_},
            {"message", issue.message_},
            {"occurrenceCount", issue.occurrenceCount_},
        });
    }
    auto diagnosticsJson = diagnosticsToJson(diagnostics_);
    if (!diagnosticsJson.empty()) {
        result["diagnostics"] = std::move(diagnosticsJson);
    }
    if (traceCount() > 0) {
        result["traces"] = nlohmann::json::array();
        for (size_t index = 0; index < traceCount(); ++index) {
            result["traces"].push_back(traceAt(index)->toJson());
        }
    }
    forEachChannel([&](auto const& channel) {
        result["channels"].push_back(channel->toJson());
        return true;
    });
    return result;
}

MemoryUsageBreakdown PartitionSubsetLayer::memoryUsage() const
{
    auto result = PartitionFeatureModelLayerBase::memoryUsage();
    result.add(
        "subset-layer-object",
        {
            sizeof(PartitionSubsetLayer) - sizeof(PartitionFeatureModelLayerBase),
            sizeof(PartitionSubsetLayer) - sizeof(PartitionFeatureModelLayerBase),
        });
    result.add("subset.filter-id", stringMemoryUsage(filterId_));
    result.add("subset.channels", channels_.memory_usage());
    result.add("subset.feature-entries", featureEntries_.memory_usage());
    result.add("subset.attribute-validity-entries", attributeValidityEntries_.memory_usage());
    result.add("subset.relation-entries", relationEntries_.memory_usage());
    result.add("subset.group-entries", groupEntries_.memory_usage());
    result.add("subset.shape-point-geometries", shapePointGeometries_.memory_usage());
    result.add("subset.shape-point-samples", shapePointSamples_.memory_usage());
    result.add("subset.shape-point-entries", shapePointEntries_.memory_usage());
    result.add("subset.traces", traces_.memory_usage());
    result.add("subset.dependencies", vectorMemoryUsage(dependencies_));
    for (auto const& dependency : dependencies_) {
        result.add("subset.dependency-strings", stringMemoryUsage(dependency.sourceTileKey_.mapId_));
        result.add("subset.dependency-strings", stringMemoryUsage(dependency.sourceTileKey_.layerId_));
        result.add("subset.dependency-strings", stringMemoryUsage(dependency.sourceId_));
    }
    result.add("subset.issues", vectorMemoryUsage(issues_));
    for (auto const& issue : issues_) {
        result.add("subset.issue-strings", stringMemoryUsage(issue.channelId_));
        result.add("subset.issue-strings", stringMemoryUsage(issue.expression_));
        result.add("subset.issue-strings", stringMemoryUsage(issue.message_));
    }
    result.add("subset.diagnostics", diagnosticsMemoryUsage(diagnostics_));
    if (glbAttachmentName_) {
        result.add("subset.glb-attachment-name", stringMemoryUsage(*glbAttachmentName_));
    }
    return result;
}

size_t PartitionSubsetLayer::size() const
{
    return numRoots();
}

model_ptr<TileSubsetChannel> PartitionSubsetLayer::at(size_t index) const
{
    auto rootAddress = root(index);
    if (!rootAddress || !*rootAddress) {
        return {};
    }
    return resolve<TileSubsetChannel>(**rootAddress);
}

bool PartitionSubsetLayer::forEachChannel(
    std::function<bool(model_ptr<TileSubsetChannel> const&)> const& callback) const
{
    if (!callback) {
        return true;
    }
    for (size_t index = 0; index < size(); ++index) {
        auto channel = at(index);
        if (channel && !callback(channel)) {
            return false;
        }
    }
    return true;
}

uint64_t PartitionSubsetLayer::numVertices() const
{
    return geometryVertexCount() + shapePointEntries_.size();
}

Point PartitionSubsetLayer::geometryAnchor() const
{
    return geometryAnchor_;
}

model_ptr<PointNode> PartitionSubsetLayer::resolvePointNode(simfil::ModelNode const& node) const
{
    if (node.addr().column() == ColumnId::ShapePointPositions) {
        auto const& row = shapePointEntries_.at(node.addr().index());
        return PointNode(node, geometryAnchor() + glm::dvec3(row.offset_), mpKey_);
    }
    return PartitionFeatureModelLayerBase::resolvePointNode(node);
}

void PartitionSubsetLayer::setGeometryAnchor(Point const& anchor)
{
    geometryAnchor_ = anchor;
}

std::string PartitionSubsetLayer::nodeString(simfil::ModelNode::Ptr const& node)
{
    return nodeStringValue(node);
}

void PartitionSubsetLayer::validateOwnedNode(
    simfil::ModelNode::Ptr const& node,
    std::string_view role) const
{
    if (!node) {
        raiseFmt("PartitionSubsetLayer requires a non-null {}.", role);
    }
    auto owner = node->owningModel();
    if (!owner || owner.get() != this) {
        raiseFmt("PartitionSubsetLayer {} must belong to the same model.", role);
    }
}

void PartitionSubsetLayer::updateEntryStatistics()
{
    // Terminal counts follow channel scope. Supporting feature rows in relation
    // channels still contribute to Features, but not to the terminal Total.
    setInfo("Filter/Channels#count", channels_.size());
    size_t terminalEntries = 0;
    for (size_t index = 0; index < size(); ++index) {
        terminalEntries += at(index)->entryCount();
    }
    setInfo("Filter/Entries/Total#count", terminalEntries);
    setInfo("Filter/Entries/Features#count", featureEntries_.size());
    setInfo(
        "Filter/Entries/Attribute-Validities#count",
        attributeValidityEntries_.size());
    setInfo("Filter/Entries/Relations#count", relationEntries_.size());
    setInfo("Filter/Entries/Groups#count", groupEntries_.size());
    setInfo("Filter/Entries/ShapePoints#count", shapePointEntries_.size());
}

tl::expected<void, simfil::Error>
PartitionSubsetLayer::resolve(simfil::ModelNode const& node, ResolveFn const& callback) const
{
    // Addresses are model-local: never resolve a foreign handle against this
    // subset's columns, even when its column/index pair happens to exist here.
    if (auto owner = node.owningModel(); owner && owner.get() != this) {
        return owner->resolve(node, callback);
    }
    switch (node.addr().column()) {
    case ColumnId::SubsetChannels:
        callback(*resolve<TileSubsetChannel>(node));
        return {};
    case ColumnId::FeatureEntries:
        callback(*resolve<FeatureEntry>(node));
        return {};
    case ColumnId::AttributeValidityEntries:
        callback(*resolve<AttributeValidityEntry>(node));
        return {};
    case ColumnId::RelationEntries:
        callback(*resolve<RelationEntry>(node));
        return {};
    case ColumnId::ShapePointEntries: callback(*resolve<ShapePointEntry>(node)); return {};
    case ColumnId::GroupEntries:
        callback(*resolve<GroupEntry>(node));
        return {};
    case ColumnId::FilterTraces:
        callback(*resolve<FilterTrace>(node));
        return {};
    case ColumnId::FeatureIds:
    case ColumnId::ExternalFeatureIds:
        callback(*resolve<FeatureId>(node));
        return {};
    case ColumnId::Points:
    case ColumnId::ShapePointPositions:
    case ColumnId::GeometryPointView:
        callback(*resolve<PointNode>(node));
        return {};
    case ColumnId::PointBuffers:
    case ColumnId::PointBuffersView:
        callback(*resolve<PointBufferNode>(node));
        return {};
    case ColumnId::PointGeometries:
    case ColumnId::LineGeometries:
    case ColumnId::PolygonGeometries:
    case ColumnId::MeshGeometries:
    case ColumnId::AabbGeometries:
    case ColumnId::GltfNodeIndexGeometries:
    case ColumnId::GeometryViews:
        callback(*resolve<Geometry>(node));
        return {};
    case ColumnId::GeometryCollections:
        callback(*resolve<GeometryCollection>(node));
        return {};
    case ColumnId::GeometryArrayView:
        callback(*resolve<GeometryArrayView>(node));
        return {};
    case ColumnId::GeometryBoundsInfoView:
        callback(*resolve<BoundsInfoNode>(node));
        return {};
    case ColumnId::GeometryBoundsPolygonCoordinatesView:
        callback(*resolve<BoundsPolygonCoordinatesNode>(node));
        return {};
    case ColumnId::GeometryBoundsRingView:
        callback(*resolve<BoundsRingNode>(node));
        return {};
    case ColumnId::Polygon:
        callback(*resolve<PolygonNode>(node));
        return {};
    case ColumnId::Mesh:
        callback(*resolve<MeshNode>(node));
        return {};
    case ColumnId::MeshTriangleCollection:
        callback(*resolve<MeshTriangleCollectionNode>(node));
        return {};
    case ColumnId::MeshTriangleLinearRing:
    case ColumnId::LinearRing:
        callback(*resolve<LinearRingNode>(node));
        return {};
    case ColumnId::SourceDataReferenceCollections:
        callback(*resolve<SourceDataReferenceCollection>(node));
        return {};
    case ColumnId::SourceDataReferences:
        callback(*resolve<SourceDataReferenceItem>(node));
        return {};
    default:
        return ModelPool::resolve(node, callback);
    }
}

using simfil::ModelNode;
using simfil::res::tag;

template <>
model_ptr<TileSubsetChannel>
resolveInternal(tag<TileSubsetChannel>, PartitionSubsetLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionSubsetLayer::ColumnId::SubsetChannels) {
        raise("Cannot cast this node to a TileSubsetChannel.");
    }
    return TileSubsetChannel(
        const_cast<TileSubsetChannel::Data*>(
            &model.channels_.at(node.addr().index())),
        model.shared_from_this(),
        node.addr(),
        model.mpKey_);
}

template <>
model_ptr<FeatureEntry>
resolveInternal(tag<FeatureEntry>, PartitionSubsetLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionSubsetLayer::ColumnId::FeatureEntries) {
        raise("Cannot cast this node to a FeatureEntry.");
    }
    return FeatureEntry(
        const_cast<FeatureEntry::Data*>(
            &model.featureEntries_.at(node.addr().index())),
        model.shared_from_this(),
        node.addr(),
        model.mpKey_);
}

template <>
model_ptr<AttributeValidityEntry> resolveInternal(
    tag<AttributeValidityEntry>,
    PartitionSubsetLayer const& model,
    ModelNode const& node)
{
    if (node.addr().column() != PartitionSubsetLayer::ColumnId::AttributeValidityEntries) {
        raise("Cannot cast this node to an AttributeValidityEntry.");
    }
    return AttributeValidityEntry(
        const_cast<AttributeValidityEntry::Data*>(
            &model.attributeValidityEntries_.at(node.addr().index())),
        model.shared_from_this(),
        node.addr(),
        model.mpKey_);
}

template <>
model_ptr<RelationEntry>
resolveInternal(tag<RelationEntry>, PartitionSubsetLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionSubsetLayer::ColumnId::RelationEntries) {
        raise("Cannot cast this node to a RelationEntry.");
    }
    return RelationEntry(
        const_cast<RelationEntry::Data*>(&model.relationEntries_.at(node.addr().index())),
        model.shared_from_this(),
        node.addr(),
        model.mpKey_);
}

template <>
model_ptr<ShapePointEntry>
resolveInternal(tag<ShapePointEntry>, PartitionSubsetLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionSubsetLayer::ColumnId::ShapePointEntries) {
        raise("Cannot cast this node to a ShapePointEntry.");
    }
    return ShapePointEntry(
        &model.shapePointEntries_.at(node.addr().index()),
        model.shared_from_this(),
        node.addr(),
        model.mpKey_);
}

template <>
model_ptr<GroupEntry>
resolveInternal(tag<GroupEntry>, PartitionSubsetLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionSubsetLayer::ColumnId::GroupEntries) {
        raise("Cannot cast this node to a GroupEntry.");
    }
    return GroupEntry(
        const_cast<GroupEntry::Data*>(
            &model.groupEntries_.at(node.addr().index())),
        model.shared_from_this(),
        node.addr(),
        model.mpKey_);
}

template <>
model_ptr<FilterTrace>
resolveInternal(tag<FilterTrace>, PartitionSubsetLayer const& model, ModelNode const& node)
{
    if (node.addr().column() != PartitionSubsetLayer::ColumnId::FilterTraces) {
        raise("Cannot cast this node to a FilterTrace.");
    }
    return FilterTrace(
        const_cast<FilterTrace::Data*>(
            &model.traces_.at(node.addr().index())),
        model.shared_from_this(),
        node.addr(),
        model.mpKey_);
}

} // namespace mapget
