#include "schema-inspection.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <ranges>

namespace mapget::detail
{
namespace
{
using Json = nlohmann::json;
using Budget = SchemaInspection::Budget;
constexpr size_t PageSize = 32;
constexpr size_t ScanWindow = 256;

template <class T>
T number(std::string_view text)
{
    T value{};
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size())
        throw std::invalid_argument("Invalid schema selector.");
    return value;
}

void charge(Budget const& reserve, std::string_view text)
{
    reserve(8 + 6 * text.size());
}

std::string folded(std::string_view text)
{
    std::string key;
    for (unsigned char c : text)
        if (c != '_' && c != '-' && !std::isspace(c))
            key += static_cast<char>(std::tolower(c));
    return key;
}

template <class Reserve>
bool matches(PointSeries const& s, std::string const& term, Reserve const& reserve)
{
    if (term.empty() || term == "pointmeasurements" || term == "pointmeasurement" ||
        term == "measurements" || term == "measurement" || term == "pointseries")
        return true;
    auto has = [&reserve, &term](std::string_view text)
    {
        reserve(text.size());  // Bound the normalized search text before allocating it.
        return folded(text).find(term) != std::string::npos;
    };
    if (has(s.featureType_) || has(s.attributeLayer_) || has(s.attribute_) ||
        (s.geometryName_ && has(*s.geometryName_)) || has(geometryTypeName(s.geometryType_)) ||
        has(s.markerTag_))
        return true;
    return std::ranges::any_of(
        s.fields_,
        [&has](auto const& f) { return has(f.name_) || has(f.unit_) || has(f.codec_); });
}

Json seriesSummary(PointSeries const& s, size_t index, Budget const& reserve)
{
    reserve(256);
    for (auto const* text : {&s.featureType_, &s.attributeLayer_, &s.attribute_})
        charge(reserve, *text);
    if (s.geometryName_)
        charge(reserve, *s.geometryName_);
    auto outputs = Json::array();
    for (auto const& field : s.fields_) {
        charge(reserve, field.name_);
        outputs.push_back(field.name_);
    }
    return {
        {"index", index},
        {"featureType", s.featureType_},
        {"attributeLayer", s.attributeLayer_},
        {"attribute", s.attribute_},
        {"geometryType", geometryTypeName(s.geometryType_)},
        {"geometryName", s.geometryName_ ? Json(*s.geometryName_) : Json(nullptr)},
        {"outputs", std::move(outputs)}};
}

Json codecs(LayerSchema const& layer, std::string_view after, Budget const& reserve)
{
    auto const& all = layer.pointCodecs();
    auto first = after.empty() ? all.begin() : all.upper_bound(after);
    auto items = Json::array();
    Json next = nullptr;
    for (auto const& [name, codec] : std::ranges::subrange(first, all.end())) {
        if (items.size() == PageSize) {
            next = items.back().at("name");
            break;
        }
        charge(reserve, name);
        items.push_back({{"name", name}, {"codeCount", codec.codes_.size()}});
    }
    return {{"items", std::move(items)}, {"total", all.size()}, {"nextAfter", std::move(next)}};
}

Json codecPage(
    std::string const& name,
    PointSeries::Codec const& codec,
    size_t offset,
    std::optional<int64_t> raw,
    Budget const& reserve)
{
    auto rows = std::span(codec.codes_);
    size_t start = std::min(offset, rows.size());
    if (raw.has_value()) {
        auto range = std::ranges::equal_range(rows, *raw, {}, &PointSeries::Codec::Code::raw_);
        rows = {range.begin(), range.end()};
        start = 0;
    }
    auto end = std::min(start + PageSize, rows.size());
    auto codes = Json::array();
    for (auto const& code : rows.subspan(start, end - start)) {
        charge(reserve, code.status_);
        Json row{{"raw", std::to_string(code.raw_)}};
        if (code.value_.has_value())
            row["value"] = *code.value_;
        if (code.lower_.has_value())
            row["lower"] = *code.lower_;
        if (code.upper_.has_value())
            row["upper"] = *code.upper_;
        if (!code.status_.empty())
            row["status"] = code.status_;
        codes.push_back(std::move(row));
    }
    return {
        {"name", name},
        {"tableOnly", codec.tableOnly_},
        {"scale", codec.scale_},
        {"offset", codec.offset_},
        {"codeCount", codec.codes_.size()},
        {"codes", std::move(codes)},
        {"nextOffset", end < rows.size() ? Json(end) : Json(nullptr)}};
}

Json identities(MapSchema const& map, size_t offset, Budget const& reserve)
{
    auto all = map.featureIdentities();
    auto start = std::min(offset, all.size());
    auto end = std::min(start + PageSize, all.size());
    auto items = Json::array();
    auto layers = map.layerNames();
    for (auto id : all | std::views::drop(start) | std::views::take(end - start)) {
        charge(reserve, id.name());
        auto producers = Json::array();
        for (auto const& name : layers) {
            reserve(0);
            auto layer = map.layer(name);
            if (layer->producesFeatureType(id.name())) {
                charge(reserve, name);
                producers
                    .push_back({{"layerId", name}, {"typeId", layer->featureSchema(id.name())}});
            }
        }
        items.push_back({{"name", id.name()}, {"producers", std::move(producers)}});
    }
    return {
        {"items", std::move(items)},
        {"total", all.size()},
        {"nextOffset", end < all.size() ? Json(end) : Json(nullptr)}};
}

void requireSelector(bool valid)
{
    if (!valid)
        throw std::invalid_argument("Invalid combination of schema selectors.");
}

class Selectors
{
public:
    explicit Selectors(drogon::HttpRequest const& request) : request_(request) {}

    bool has(char const* name) const { return request_.parameters().contains(name); }

    void allow(std::initializer_list<std::string_view> names) const
    {
        for (auto const& [key, value] : request_.parameters()) {
            if (key == "mapSchemaId" || key == "view")
                continue;
            requireSelector(std::ranges::find(names, key) != names.end() && !value.empty());
        }
    }

private:
    drogon::HttpRequest const& request_;
};

void validatePointSelectors(SchemaInspection const& q, Selectors const& params)
{
    requireSelector(!q.layer.empty());
    requireSelector(
        q.attribute.empty() == q.attributeLayer.empty() &&
        (q.attribute.empty() || !q.feature.empty()));
    if (q.series.has_value()) {
        params.allow({"layerId", "featureType", "attribute", "attributeLayer", "series"});
        return;
    }
    params.allow(
        {"layerId", "featureType", "attribute", "attributeLayer", "typeId", "find", "offset"});
    requireSelector(!params.has("find") || !folded(q.find).empty());
}

void validateCodecSelectors(SchemaInspection const& q, Selectors const& params)
{
    requireSelector(!q.layer.empty());
    if (q.codec.empty())
        params.allow({"layerId", "after"});
    else if (q.rawCode.has_value())
        params.allow({"layerId", "codec", "raw"});
    else
        params.allow({"layerId", "codec", "offset"});
}

void validateSelectors(SchemaInspection const& q, Selectors const& params, bool inventory)
{
    if (inventory) {
        requireSelector(q.view.empty());
        params.allow({});
    }
    else if (q.view.empty()) {
        requireSelector(q.root != 0);
        if (params.has("find")) {
            params.allow({"layerId", "featureType", "typeId", "find"});
            requireSelector(!q.layer.empty() && !folded(q.find).empty());
        }
        else {
            params.allow(
                {"typeId", "layerId"});  // An artifact-local type is independent of its layer.
        }
    }
    else if (q.view == "pointMeasurements") {
        validatePointSelectors(q, params);
    }
    else if (q.view == "codecs") {
        validateCodecSelectors(q, params);
    }
    else if (q.view == "identities") {
        if (q.identity.empty())
            params.allow({"offset"});
        else
            params.allow({"identity"});
    }
    else if (q.view == "incomingRelations") {
        requireSelector(!q.feature.empty());
        params.allow({"layerId", "featureType"});
    }
    else if (q.view == "annotations") {
        requireSelector(q.root != 0);
        params.allow({"typeId"});
    }
    else if (q.view == "typeKeys") {
        params.allow({"layerId", "prefix", "offset"});
    }
    else {
        requireSelector(false);
    }
}

std::optional<Json> typeKeys(MapSchema const& map, SchemaInspection const& q, Budget const& reserve)
{
    if (!q.layer.empty() && !map.layer(q.layer))
        return {};
    auto items = Json::array();
    bool more = map.visitSchemaKeys(
        q.layer,
        q.prefix,
        q.offset,
        PageSize,
        [&reserve, &items](auto key, auto type)
        {
            charge(reserve, key);
            items.push_back({{"key", key}, {"typeId", type}});
        });
    return Json{
        {"items", std::move(items)},
        {"nextOffset", more ? Json(q.offset + PageSize) : Json(nullptr)}};
}

void protectAnnotation(Json& item, Budget const& reserve)
{
    reserve(32);
    if (!item.is_structured()) {
        SchemaInspection::protectInteger(item);
        return;
    }
    for (auto& child : item)
        protectAnnotation(child, reserve);
}

std::optional<Json>
identityDetail(MapSchema const& map, std::string const& name, Budget const& reserve)
{
    auto id = map.getTypeInfo(name, false);
    if (!id)
        return {};
    for (auto composition : id.compositions()) {
        reserve(8);
        for (auto part : composition.parts()) {
            charge(reserve, part.name());
            charge(reserve, part.description());
            reserve(128);
        }
    }
    return id.toJson();
}

std::optional<Json> measurementDetail(
    MapSchema const& map,
    LayerSchema const& schema,
    SchemaInspection const& q,
    size_t index,
    Budget const& reserve)
{
    auto rows = schema.pointSeries();
    if (index >= rows.size())
        return {};
    auto const& row = rows[index];
    if ((!q.feature.empty() && q.feature != row.featureType_) ||
        (!q.attribute.empty() &&
         (q.attribute != row.attribute_ || q.attributeLayer != row.attributeLayer_)))
        return {};
    auto result = row.toJson(reserve);
    auto properties = map.schemaType(schema.attributeLayerMapSchema(row.featureType_));
    auto payload = properties.field(row.attributeLayer_).type().field(row.attribute_).type();
    if (payload)
        result["attributeTypeId"] = payload.id();
    return result;
}

}  // namespace

SchemaInspection SchemaInspection::parse(drogon::HttpRequestPtr const& req, bool inventory)
{
    auto get = [&req](char const* key, size_t max = 4096)
    {
        auto value = req->getParameter(key);
        if (value.size() > max)
            throw std::invalid_argument("Schema selector is too long.");
        return value;
    };
    SchemaInspection q;
    q.view = get("view", 32);
    q.layer = get("layerId");
    q.feature = get("featureType");
    q.attributeLayer = get("attributeLayer");
    q.attribute = get("attribute");
    q.find = get("find", 128);
    q.codec = get("codec");
    q.identity = get("identity");
    q.after = get("after");
    q.prefix = get("prefix");
    Selectors params(*req);
    if (params.has("offset"))
        q.offset = number<size_t>(get("offset", 20));
    if (params.has("series"))
        q.series = number<size_t>(get("series", 20));
    if (params.has("raw"))
        q.rawCode = number<int64_t>(get("raw", 20));
    if (params.has("typeId")) {
        auto id = number<uint32_t>(get("typeId", 10));
        if (!id || id > simfil::MaxTypeId)
            throw std::invalid_argument("Invalid typeId.");
        q.root = static_cast<simfil::TypeId>(id);
    }

    validateSelectors(q, params, inventory);
    return q;
}

Json SchemaInspection::measurements(LayerSchema const& schema, Budget const& reserve) const
{
    auto all = schema.pointSeries();
    auto rows = all;
    if (!attribute.empty())
        rows = schema.pointSeries(feature, attributeLayer, attribute);
    else if (!feature.empty())
        rows = schema.pointSeries(feature);

    auto items = Json::array();
    auto term = folded(find);
    size_t i = std::min(offset, rows.size());
    size_t scanned = 0;
    for (; i < rows.size() && items.size() < PageSize && scanned < ScanWindow; ++i, ++scanned) {
        reserve(0);
        auto const& row = rows[i];
        if (root && schema.rootSchema() != root && schema.featureSchema(row.featureType_) != root)
            continue;
        if (matches(row, term, reserve))
            items.push_back(seriesSummary(row, size_t(&row - all.data()), reserve));
    }
    return {{"items", std::move(items)}, {"nextOffset", i < rows.size() ? Json(i) : Json(nullptr)}};
}

std::optional<Json> SchemaInspection::read(MapSchema const& map, Budget const& reserve) const
{
    if (root && !map.schemaType(root))
        return {};
    if (view == "typeKeys")
        return typeKeys(map, *this, reserve);
    if (view == "annotations") {
        auto value = map.typeAnnotations(root, 32 * 1024);
        protectAnnotation(value, reserve);
        return value;
    }
    if (view == "identities") {
        if (identity.empty())
            return identities(map, offset, reserve);
        return identityDetail(map, identity, reserve);
    }
    if (view == "incomingRelations" && layer.empty()) {
        if (!map.getTypeInfo(feature, false))
            return {};
        return map.incomingRelationContracts(feature, reserve);
    }
    auto schema = map.layer(layer);
    if (!schema ||
        (!feature.empty() &&
         (!schema->producesFeatureType(feature) ||
          (root && schema->featureSchema(feature) != root))))
        return {};
    if (view == "incomingRelations")
        return map.incomingRelationContracts(feature, reserve);
    if (view == "codecs") {
        if (codec.empty())
            return codecs(*schema, after, reserve);
        auto def = schema->pointCodec(codec);
        if (!def)
            return {};
        return codecPage(codec, *def, offset, rawCode, reserve);
    }
    if (series.has_value())
        return measurementDetail(map, *schema, *this, *series, reserve);
    return measurements(*schema, reserve);
}

void SchemaInspection::protectInteger(Json& value)
{
    constexpr int64_t safe = 9007199254740991LL;
    if (value.is_number_unsigned()) {
        auto n = value.get<uint64_t>();
        if (n > uint64_t(safe))
            value = {{"$mapget", "uint64"}, {"value", std::to_string(n)}};
    }
    else if (value.is_number_integer()) {
        auto n = value.get<int64_t>();
        if (n < -safe || n > safe)
            value = {{"$mapget", "int64"}, {"value", std::to_string(n)}};
    }
}

}  // namespace mapget::detail
