#include "attr.h"
#include "featurelayer.h"
#include "mapget/log.h"
#include "shapepoint.h"

namespace mapget
{

namespace
{
void storeOrdinal(Attribute& attribute, std::string_view key, uint32_t ordinal)
{
    auto id = attribute.model().strings()->get(key);
    if (id && attribute.get(id))
        throw std::invalid_argument("Point series occurrence discriminator already set.");
    if (!attribute.addField(key,attribute.model().newValue(int64_t(ordinal))))
        throw std::invalid_argument("Cannot store point series occurrence discriminator.");
}

std::optional<uint32_t> storedOrdinal(Attribute const& attribute, std::string_view key)
{
    auto id=attribute.model().strings()->get(key);
    auto node=id?attribute.get(id):simfil::ModelNode::Ptr{};
    if (!node) return {};
    auto value=node->value();
    auto raw=std::get_if<int64_t>(&value);
    if (!raw || *raw<0 || static_cast<uint64_t>(*raw)>UINT32_MAX)
        throw std::invalid_argument("Invalid point series occurrence discriminator.");
    return static_cast<uint32_t>(*raw);
}
}

void Attribute::setPointSeriesBranch(uint32_t value) {storeOrdinal(*this,"_mapgetPointSeriesBranch",value);}
void Attribute::setPointSeriesGeometry(uint32_t value) {storeOrdinal(*this,"_mapgetPointSeriesGeometry",value);}
std::optional<uint32_t> Attribute::pointSeriesBranch() const {return storedOrdinal(*this,"_mapgetPointSeriesBranch");}
std::optional<uint32_t> Attribute::pointSeriesGeometry() const {return storedOrdinal(*this,"_mapgetPointSeriesGeometry");}

// Only proven endpoint continuations are stored. Use numeric row ordinals as values,
// never as dictionary keys; the original payload may be shared by unrelated hosts.
std::optional<std::string> Attribute::pointSeriesContinuation(uint32_t ordinal) const
{
    auto records = get(StringPool::PointSeriesContinuationsStr);
    if (!records)
        return {};
    if (records->type() != simfil::ValueType::Array)
        throw PointQueryError("Malformed occurrence continuation table.");
    for (uint32_t i = 0; i < records->size(); ++i) {
        auto row = records->at(i);
        if (!row || row->size() != 2)
            throw PointQueryError("Malformed occurrence continuation record.");
        auto index = row->at(0);
        auto target = row->at(1);
        if (!index || !target || index->type() != simfil::ValueType::Int ||
            target->type() != simfil::ValueType::String)
            throw PointQueryError("Invalid occurrence continuation identity.");
        if (std::get<int64_t>(index->value()) == ordinal) {
            auto value = target->value();
            if (auto text = std::get_if<std::string_view>(&value))
                return std::string(*text);
            return std::get<std::string>(std::move(value));
        }
    }
    return {};
}

void Attribute::setPointSeriesContinuation(uint32_t ordinal, std::string_view target)
{
    if (target.empty() || pointSeriesContinuation(ordinal))
        throw std::invalid_argument("Empty or duplicate occurrence continuation.");
    auto stored = get(StringPool::PointSeriesContinuationsStr);
    auto table = stored ? model().resolve<Array>(*stored) : model().newArray();
    if (!stored && !addField("_mapgetPointSeriesContinuations", table))
        throw std::invalid_argument("Cannot attach occurrence continuation table.");
    auto row = model().newArray(2, true);
    row->append(int64_t(ordinal));
    row->append(target);
    table->append(row);
}

model_ptr<simfil::OverlayNode> Attribute::queryContext(
    model_ptr<Feature> const& feature,
    std::string_view layerName,
    uint32_t attributeIndex,
    uint32_t validityIndex,
    uint32_t /*validityCount*/) const
{
    return validityView(feature, layerName).queryContext(attributeIndex, validityIndex);
}

namespace
{
simfil::ModelNode::Ptr exposedValidityNode(
    PartitionFeatureLayer const& model,
    simfil::ModelNodeAddress const& validityCollectionAddress)
{
    auto validities = model.resolve<MultiValidity>(validityCollectionAddress);
    if (validities && validities->size() == 1) {
        if (auto validity = validities->at(0)) {
            return validity;
        }
    }
    return model.resolve(validityCollectionAddress);
}
}

Attribute::Attribute(
    Attribute::Data* data,
    simfil::ModelConstPtr l,
    simfil::ModelNodeAddress a,
    simfil::detail::mp_key key)
    : simfil::ProceduralObject<2, Attribute, PartitionFeatureLayer>(
          data->fields_,
          std::move(l),
          a,
          key),
      data_(data)
{
    if (data_->validities_)
        fields_.emplace_back(
            StringPool::ValidityStr,
            [](Attribute const& self) {
                return exposedValidityNode(self.model(), self.data_->validities_);
            });
}

std::string_view Attribute::name() const
{
    if (auto s = model().strings()->resolve(data_->name_))
        return *s;
    raise("Attribute name is not known to string pool.");
}

bool Attribute::forEachField(
    std::function<bool(std::string_view const& k, simfil::ModelNode::Ptr const& val)> const& cb)
    const
{
    if (!cb)
        return false;
    auto numExtraFields = fields_.size();
    for (auto const& [key, value] : fields()) {
        if (numExtraFields) {
            // Skip the procedural fields.
            --numExtraFields;
            continue;
        }

        if (auto ks = model().strings()->resolve(key)) {
            if (!cb(*ks, value))
                return false;
        }
    }
    return true;
}

model_ptr<SourceDataReferenceCollection> Attribute::sourceDataReferences() const
{
    if (data_->sourceDataRefs_) {
        return model().resolve<SourceDataReferenceCollection>(
            *model_ptr<simfil::ModelNode>::make(model_, data_->sourceDataRefs_));
    }
    return {};
}

void Attribute::setSourceDataReferences(simfil::ModelNode::Ptr const& node)
{
    data_->sourceDataRefs_ = node->addr();
}

model_ptr<MultiValidity> Attribute::validity()
{
    if (auto returnValue = validityOrNull()) {
        return returnValue;
    }
    auto returnValue = model().newValidityCollection(2);
    data_->validities_ = returnValue->addr();
    return returnValue;
}

model_ptr<MultiValidity> Attribute::validityOrNull() const
{
    if (!data_->validities_) {
        return {};
    }
    return model().resolve<MultiValidity>(data_->validities_);
}

uint32_t Attribute::appendTaggedValidities(std::span<model_ptr<Validity> const> annotations)
{
    auto stored = validityOrNull();
    uint32_t count = stored ? stored->size() : 0;
    if (annotations.empty())
        return count;
    for (auto const& v : annotations)
        if (!v || v->borrowedModel() != borrowedModel() ||
            v->addr().column() != PartitionFeatureLayer::ColumnId::Validities || !v->tag())
            throw std::invalid_argument(
                "Value annotations require stored, tagged validities from the owning tile.");

    // Keep the original assignment shared; only this attachment gains the property geometries.
    uint32_t first = stored && !count ? 1 : count;
    if (annotations.size() > UINT32_MAX - first)
        throw std::length_error("Too many tagged validities on one attribute.");
    auto combined = model().newValidityCollection(first + annotations.size());
    if (stored && !count)
        combined->newDirection(Validity::None);  // Explicitly empty is not an omitted assignment.
    for (uint32_t i = 0; i < count; ++i)
        combined->append(model().resolve<Validity>(*stored->at(i)));
    for (auto const& v : annotations)
        combined->append(v);
    setValidity(combined);
    return first;
}

void Attribute::setValidity(const model_ptr<MultiValidity>& validities) const
{
    if (validities && validities->borrowedModel() != borrowedModel())
        throw std::invalid_argument("Validity collection must belong to the attribute's tile.");
    data_->validities_ = validities ? validities->addr() : ModelNodeAddress{};
}

}
