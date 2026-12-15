#include "mapschema-pointquery.h"
#include "pointseries-numeric.h"

#include <cmath>
#include <tuple>

namespace mapget
{
namespace
{
using Schema = simfil::SchemaType;
using Role = Schema::FieldRole;
using Value = simfil::ValueType;
using Position = PointSeries::Position;
using Nodes = std::vector<TypeId>;
using Path = PointSeries::Path;
using Json = nlohmann::json;

[[noreturn]] void invalid(std::string const& why)
{
    throw std::invalid_argument("PointSeries: " + why);
}

template <class E>
constexpr auto enumNames()
{
    if constexpr (std::is_same_v<E, Position::Kind>)
        return std::to_array<std::string_view>(
            {"dense",
             "vertexIndex",
             "fraction",
             "distance",
             "logicalIndex",
             "interval",
             "vertexMeasure",
             "taggedValidity"});
    else if constexpr (std::is_same_v<E, GeomType>)
        return std::to_array<std::string_view>(
            {"points", "line", "polygon", "mesh", "aabb", "gltfNodeIndex"});
    else if constexpr (std::is_same_v<E, PointSeries::Sampling>)
        return std::to_array<std::string_view>({"exact", "linear"});
    else {
        static_assert(std::is_same_v<E, PointSeries::Measure>);
        return std::to_array<std::string_view>({"wgs84Planar2D", "geographicMetres"});
    }
}

/** Native equality for idempotent registration and composition. Declarations with the
 * same selector may contribute additional fields; no transport tree or hash is needed. */
template <class T>
bool equalMembers(T const& a, T const& b, bool selectorOnly = false)
{
    if constexpr (
        std::is_arithmetic_v<T> || std::is_enum_v<T> || std::is_same_v<T, std::string> ||
        requires { a.has_value(); })
        return a == b;
    else if constexpr (requires { a.capacity(); })
        return std::ranges::equal(
            a,
            b,
            [](auto const& x, auto const& y) { return equalMembers(x, y); });
    else {
        bool equal = true;
        point_schema::memberPointers<T>(
            [&equal, selectorOnly, &a, &b](std::string_view key, auto member)
            {
                if (equal && !(selectorOnly && key == "fields"))
                    equal = equalMembers(a.*member, b.*member);
            });
        return equal;
    }
}

/** The native and binary APIs do not pass through JSON. This is the layer JSON interchange
 * boundary. */
template <class T>
Json exportMember(T const& value, std::function<void(size_t)> const& reserve = {})
{
    if (reserve) {
        if constexpr (std::is_same_v<T, std::string>)
            reserve(8 + value.size() * 6);
        else
            reserve(32);
    }
    if constexpr (std::is_enum_v<T>)
        return enumNames<T>().at(size_t(value));
    else if constexpr (std::is_arithmetic_v<T> || std::is_same_v<T, std::string>)
        return value;
    else if constexpr (requires { value.has_value(); })
        return value ? exportMember(*value, reserve) : Json(nullptr);
    else if constexpr (requires { value.capacity(); }) {
        auto result = Json::array();
        for (auto const& item : value)
            result.push_back(exportMember(item, reserve));
        return result;
    }
    else {
        auto result = Json::object();
        point_schema::members(
            value,
            [&result, &reserve]<class Member>(std::string_view key, Member const& member)
            {
                if constexpr (std::is_same_v<T, PointSeries> && std::is_same_v<Member, bool>)
                    if (key == "occurrenceContinuations" && !member)
                        return;  // Keep the interchange projection stable for older declarations.
                result[key] = exportMember(member, reserve);
            });
        return result;
    }
}

template <class T>
void importMember(Json const&, T&);

template <class T>
void importDeclarationObject(Json const& json, T& value)
{
    if (!json.is_object())
        invalid("expected a declaration object");
    size_t known = 0;
    point_schema::members(
        value,
        [&json, &known](auto key, auto& member)
        {
            if (auto it = json.find(key); it != json.end()) {
                importMember(*it, member);
                ++known;
            }
        });
    if (known != json.size())
        invalid("unrecognized declaration member");
}

template <class T>
void importMember(Json const& json, T& value)
{
    if constexpr (std::is_enum_v<T>) {
        auto names = enumNames<T>();
        auto it = std::ranges::find(names, json.get_ref<std::string const&>());
        if (it == names.end())
            invalid("unknown tag: " + json.dump());
        value = T(it - names.begin());
    }
    else if constexpr (std::is_same_v<T, std::string>) {
        auto const& text = json.get_ref<std::string const&>();
        if (text.size() > point_schema::MaxText)
            invalid("text is too long");
        value = text;
    }
    else if constexpr (std::is_same_v<T, int64_t>) {
        if (!json.is_number_integer() ||
            (json.is_number_unsigned() && json.get<uint64_t>() > INT64_MAX))
            invalid("a raw codec key must be a signed 64-bit integer");
        value = json.get<int64_t>();
    }
    else if constexpr (std::is_arithmetic_v<T>)
        value = json.get<T>();
    else if constexpr (requires { value.has_value(); }) {
        if (!json.is_null())
            importMember(json, value.emplace());
    }
    else if constexpr (requires { value.capacity(); }) {
        if (!json.is_array() || json.size() > point_schema::maxCount<typename T::value_type>)
            invalid("invalid declaration array");
        value.resize(json.size());
        for (size_t i = 0; i < value.size(); ++i)
            importMember(json[i], value[i]);
    }
    else {
        importDeclarationObject(json, value);
    }
}

template <class T>
void checkMember(T const&);

template <class T>
void checkElements(T const& value)
{
    if (value.size() > point_schema::maxCount<typename T::value_type>)
        invalid("declaration array is too long");
    for (auto const& item : value) {
        if constexpr (std::is_same_v<typename T::value_type, std::string>) {
            if (item.empty())
                invalid("empty field name in path");
        }
        checkMember(item);
    }
}

/** Enforce wire limits before registration, including unused operands and codec entries. */
template <class T>
void checkMember(T const& value)
{
    if constexpr (std::is_enum_v<T>) {
        if (size_t(value) >= enumNames<T>().size())
            invalid("invalid enum tag");
    }
    else if constexpr (std::is_same_v<T, double>) {
        if (!std::isfinite(value))
            invalid("non-finite numeric operand");
    }
    else if constexpr (std::is_same_v<T, std::string>) {
        if (value.size() > point_schema::MaxText || value.find('\0') != std::string::npos)
            invalid("invalid or oversized text");
    }
    else if constexpr (requires { value.has_value(); }) {
        if (value)
            checkMember(*value);
    }
    else if constexpr (requires { value.capacity(); }) {
        checkElements(value);
    }
    else if constexpr (!std::is_arithmetic_v<T>)
        point_schema::members(value, [](auto, auto const& member) { checkMember(member); });
}

void checkCodec(std::string const& name, PointSeries::Codec const& codec)
{
    checkMember(name);
    checkMember(codec);
    if (name.empty() || (codec.tableOnly_ && codec.codes_.empty()))
        invalid("a named table codec requires entries");
    std::optional<int64_t> last;
    for (auto const& code : codec.codes_) {
        if (last && *last >= code.raw_)
            invalid("duplicate or unordered raw code in " + name);
        last = code.raw_;
        if ((code.value_.has_value() &&
             (!code.status_.empty() || code.lower_.has_value() || code.upper_.has_value())) ||
            (!code.value_.has_value() && code.status_.empty()) ||
            (code.lower_.has_value() && code.upper_.has_value() && *code.lower_ > *code.upper_))
            invalid("invalid physical value, status or bounds in " + name);
    }
}

auto ownerKey(PointSeries const& series)
{
    return std::tie(series.featureType_, series.attributeLayer_, series.attribute_);
}

auto seriesKey(PointSeries const& series)
{
    return std::tuple_cat(ownerKey(series), std::tie(series.fields_.front().name_));
}

void checkPosition(PointSeries const& s)
{
    auto const& p = s.position_;
    using K = Position::Kind;
    bool interval = p.kind_ == K::Interval;
    auto axis = interval ? p.intervalAxis_ : p.kind_;
    if (interval &&
        (axis == K::Interval || axis == K::Dense || axis == K::TaggedValidity || p.end_.empty() ||
         s.sampling_ != PointSeries::Sampling::Exact))
        invalid("invalid interval axis, bounds or sampling");
    if (!interval &&
        (!p.end_.empty() || p.intervalAxis_ != K::VertexIndex || !p.includeEnd_ ||
         !p.includeStart_))
        invalid("interval bounds supplied on a non-interval series");
    if (axis == K::Fraction ?
            p.bits_.empty() == p.bitsFromAttribute_.empty() :
            (!p.bits_.empty() || !p.bitsFromAttribute_.empty()))
        invalid("a fraction needs exactly one width operand, and other axes take none");
    if ((axis == K::VertexMeasure) != !p.vertexMeasures_.empty())
        invalid("a vertex-measure axis requires its own occurrence-relative measure array");
    if (p.distanceScale_ <= 0 || (axis != K::Distance && p.distanceScale_ != 1))
        invalid("distanceScale must be a positive distance conversion");
    if (axis == K::Dense && !p.field_.empty())
        invalid("dense alignment has no position field");
    if (axis == K::TaggedValidity &&
        (s.markerTag_.empty() || !p.field_.empty() || s.parallel_ || p.fromAssignmentStart_ ||
         p.reverse_))
        invalid("taggedValidity needs a markerTag and uses stored positions in record order");
}

void checkSeries(PointSeries const& s)
{
    checkMember(s);
    if (s.featureType_.empty() || s.attributeLayer_.empty() || s.attribute_.empty() ||
        (s.geometryName_ && s.geometryName_->empty()) || s.fields_.empty())
        invalid("missing owner, geometry name or output field");
    if (s.branches_.empty() != s.branchTarget_.empty() ||
        s.branches_.empty() != s.branchRecords_.empty() ||
        s.branches_.empty() != s.hostTarget_.empty())
        invalid("referenced profiles require branches, branchTarget, branchRecords and hostTarget");
    checkPosition(s);
    for (auto const& field : s.fields_)
        if (field.name_.empty() || field.name_.front() == '$')
            invalid("empty or reserved point output name");
}

/** Ignore the nullable bit when checking a concrete scalar or collection, never a mixed/unknown
 * kind. */
bool only(Schema type, Value affinity)
{
    auto bits = Schema::affinities(type.kind());
    auto mask = simfil::valueTypeAffinity(affinity);
    return (bits & mask) && !(bits & ~(mask | simfil::valueTypeAffinity(Value::Null)));
}

using point_schema::Bound;
using point_schema::less;

void unique(Nodes& nodes)
{
    std::ranges::sort(nodes);
    nodes.erase(std::ranges::unique(nodes).begin(), nodes.end());
}

std::string childKey(std::string_view prefix, std::string_view spelling)
{
    return std::string(prefix) + "/" + schema_detail::pointerToken(spelling);
}
}  // namespace

Json PointSeries::toJson(std::function<void(size_t)> const& reserve) const
{
    return exportMember(*this, reserve);
}

void LayerSchema::addPointSeries(PointSeries series)
{
    auto& graph = *mutableOwner().schema_;
    checkSeries(series);
    auto& rows = graph.pointDeclarations[addr_.index()].series;
    if (rows.size() == UINT16_MAX)
        invalid("too many series in one layer");
    std::ranges::sort(series.fields_, {}, &PointSeries::Field::name_);
    rows.push_back(std::move(series));
}

void LayerSchema::addPointCodec(std::string name, PointSeries::Codec codec)
{
    auto& graph = *mutableOwner().schema_;
    std::ranges::sort(codec.codes_, {}, &PointSeries::Codec::Code::raw_);
    checkCodec(name, codec);
    auto& codecs = graph.pointDeclarations[addr_.index()].codecs;
    if (auto found = codecs.find(name); found != codecs.end()) {
        if (!equalMembers(found->second, codec))
            invalid("conflicting declaration of codec " + name);
        return;
    }
    if (codecs.size() == UINT16_MAX)
        invalid("too many codecs in one layer");
    codecs.emplace(std::move(name), std::move(codec));
}

std::span<PointSeries const> LayerSchema::pointSeries() const
{
    auto const& entries = mapSchema()->schema_->pointDeclarations;
    if (auto it = entries.find(addr_.index()); it != entries.end())
        return it->second.series;
    return {};
}

std::span<PointSeries const> LayerSchema::pointSeries(std::string_view feature) const
{
    if (!mapSchema()->finalized())
        throw std::logic_error("Point-series owner lookup requires a finalized schema.");
    auto rows = std::ranges::equal_range(pointSeries(), feature, {}, &PointSeries::featureType_);
    return {rows.begin(), rows.end()};
}

std::span<PointSeries const> LayerSchema::pointSeries(
    std::string_view feature,
    std::string_view attributeLayer,
    std::string_view name) const
{
    if (!mapSchema()->finalized())
        throw std::logic_error("Point-series owner lookup requires a finalized schema.");
    auto range = std::ranges::equal_range(
        pointSeries(),
        std::tuple{feature, attributeLayer, name},
        {},
        [](PointSeries const& row)
        {
            return std::tuple{
                std::string_view(row.featureType_),
                std::string_view(row.attributeLayer_),
                std::string_view(row.attribute_)};
        });
    return {range.begin(), range.end()};
}

LayerSchema::PointCodecs const& LayerSchema::pointCodecs() const
{
    static const PointCodecs empty;
    auto const& entries = mapSchema()->schema_->pointDeclarations;
    if (auto it = entries.find(addr_.index()); it != entries.end())
        return it->second.codecs;
    return empty;
}

PointSeries::Codec const* LayerSchema::pointCodec(std::string_view name) const
{
    auto const& codecs = pointCodecs();
    auto it = codecs.find(name);
    return it != codecs.end() ? &it->second : nullptr;
}

simfil::SchemaType LayerSchema::shapePointQueryType(std::string_view feature) const
{
    return mapSchema()->schema_->pointQueryType(*this, feature);
}

simfil::SchemaType LayerSchema::shapePointAttributeQueryType(
    std::string_view feature,
    std::string_view layer,
    std::string_view attribute,
    std::string_view field) const
{
    return mapSchema()->schema_->pointQueryType(*this, feature, true, layer, attribute, field);
}

Json MapSchema::Impl::pointDeclarationsJson(size_t index) const
{
    auto found = pointDeclarations.find(index);
    if (found == pointDeclarations.end())
        return nullptr;
    auto result = Json{{"series", exportMember(found->second.series)}, {"codecs", Json::object()}};
    for (auto const& [name, codec] : found->second.codecs)
        result["codecs"][name] = exportMember(codec);
    return result;
}

void MapSchema::Impl::importPointDeclarations(size_t index, Json const& json)
{
    if (!json.is_object() || json.size() != 2 || !json.at("codecs").is_object() ||
        json.at("codecs").size() > UINT16_MAX)
        invalid("invalid point declaration inventory");
    auto layer = pool.layer(name(layerAt(index).name));
    for (auto const& [key, value] : json.at("codecs").items()) {
        PointSeries::Codec codec;
        importMember(value, codec);
        layer->addPointCodec(key, std::move(codec));
    }
    std::vector<PointSeries> series;
    importMember(json.at("series"), series);
    for (auto& row : series)
        layer->addPointSeries(std::move(row));
}

/** Compile (or check, on input) the exact same point shapes from physical owner edges.
 * Keys identify generated types across composition without borrowing a constituent's TypeIds.
 */
class MapSchema::Impl::PointBuilder
{
    struct Edge
    {
        Nodes types;
        Role role = Role::Data;
        bool required = false;
        bool multimap = false;
        Edge() = default;
        explicit Edge(TypeId id) : Edge(id, Role::Data) {}
        Edge(TypeId id, Role role, bool required = false)
            : types{id}, role(role), required(required)
        {
        }
    };
    using Fields = std::map<std::string, Edge, std::less<>>;
    struct Site
    {
        Nodes attributes;
        std::vector<PointSeries const*> series;
    };
    using Sites = std::map<std::string, std::map<std::string, Site, std::less<>>, std::less<>>;

    // Generated edges and physical accessor walks draw on the same per-build budget.
    class WorkBudget
    {
        size_t used_ = 0;

    public:
        void charge(size_t n = 1)
        {
            if (constexpr size_t limit = 16 * 1024 * 1024; n > limit - used_)
                throw std::length_error("Point schema validation work budget exceeded.");
            used_ += n;
        }
    };

    /** Resolves declaration operands against the producer's physical schema only.
     * Generated query fields and their private type IDs are never valid inputs here. */
    class RawOperands
    {
        Impl const& graph_;
        WorkBudget& budget_;

        struct LeafWalk
        {
            Nodes result;
            std::set<TypeId> done;
            std::set<TypeId> active;
            bool discovery;
        };

        void visitLeaf(LeafWalk& sets, TypeId id)
        {
            budget_.charge();
            if (!graph_.valid(id) || graph_.data(id).flags) {
                if (sets.discovery)
                    return;
                invalid("unknown or derived type in a raw accessor");
            }
            if (sets.done.contains(id))
                return;
            if (sets.active.size() == 128 || !sets.active.insert(id).second) {
                if (sets.discovery)
                    return;
                invalid("cyclic or excessive alternatives in a raw accessor");
            }
            auto type = graph_.pool.schemaType(id);
            if (!type.alternatives().empty()) {
                for (auto child : type.alternatives())
                    visitLeaf(sets, child);
            }
            else if (Schema::kindNameId(type.kind()) != Schema::kindNameId(Kind::Null))
                sets.result.push_back(id);
            sets.active.erase(id);
            sets.done.insert(id);
        }

    public:
        RawOperands(Impl const& graph, WorkBudget& budget) : graph_(graph), budget_(budget) {}

        /** Expand choice arms, never arrays or wildcard/context edges. A null arm means absence. */
        Nodes leaves(Nodes const& roots, bool discovery = false)
        {
            LeafWalk sets{.discovery = discovery};
            for (auto id : roots)
                visitLeaf(sets, id);
            unique(sets.result);
            return std::move(sets.result);
        }

        /** Paths are literal object members. A named choice may select its arm while locating
         * records; once a record is selected every possible element must support its operands.
         */
        Nodes follow(Nodes ids, Path const& path, bool selectChoice = false)
        {
            std::set<Nodes> positions{std::move(ids)};
            for (auto const& key : path) {
                std::set<Nodes> next;
                for (auto const& position : positions) {
                    bool matched = false;
                    for (auto id : leaves(position)) {
                        budget_.charge();
                        auto type = graph_.pool.schemaType(id);
                        auto field = type.field(key);
                        if (!field && selectChoice && only(type, Value::Object))
                            continue;
                        if (!only(type, Value::Object) || !field || field.name() != key ||
                            field.role() == Role::Context || field.multimap() ||
                            field.types().empty())
                            invalid("unresolved or non-scalar traversal at " + key);
                        auto types = field.types();
                        budget_.charge(types.size());
                        next.emplace(types.begin(), types.end());
                        matched = true;
                    }
                    // A named arm can discriminate a choice. Once two arms have matched,
                    // a valid tail in one must not hide a broken accessor in the other.
                    if (!matched)
                        invalid("no declaration for path member " + key);
                }
                positions = std::move(next);
            }
            ids.clear();
            for (auto const& position : positions) {
                auto resolved = leaves(position);
                ids.insert(ids.end(), resolved.begin(), resolved.end());
            }
            unique(ids);
            if (ids.empty())
                invalid("raw path has no concrete target");
            return ids;
        }

        Nodes elements(Nodes const& arrays)
        {
            Nodes result;
            for (auto id : leaves(arrays)) {
                auto type = graph_.pool.schemaType(id);
                auto items = type.elements();
                if (!only(type, Value::Array) || items.empty())
                    invalid("expected a typed array of records or column values");
                budget_.charge(items.size());
                result.insert(result.end(), items.begin(), items.end());
            }
            return follow(std::move(result), {});
        }

        /** Use the literal domain when it is known. A broader integer domain (e.g. uint8 for a
         * bit width) still requires a runtime check; only an impossible domain fails publication.
         */
        void numeric(
            Nodes const& ids,
            bool integral,
            std::optional<Bound> minimum = {},
            std::optional<Bound> maximum = {})
        {
            for (auto id : ids) {
                auto type = graph_.pool.schemaType(id);
                if (!only(type, Value::Int) && (integral || !only(type, Value::Float)))
                    invalid(
                        integral ? "expected an integer operand" : "expected a numeric operand");
                if (auto d = type.numericDomain()) {
                    if ((minimum && d->maximum && less(*d->maximum, *minimum)) ||
                        (maximum && d->minimum && less(*maximum, *d->minimum)))
                        invalid("numeric operand is outside its declared bounds");
                }
            }
        }

        /** The widest possible bound across arms; an unbounded arm prevents an absence proof. */
        std::optional<Bound> outerBound(Nodes const& ids, bool upper) const
        {
            std::optional<Bound> result;
            for (auto id : ids) {
                auto domain = graph_.pool.schemaType(id).numericDomain();
                if (!domain)
                    return {};
                auto const& bound = upper ? domain->maximum : domain->minimum;
                if (!bound)
                    return {};
                if (!result || (upper ? less(*result, *bound) : less(*bound, *result)))
                    result = bound;
            }
            return result;
        }
    };

    Impl& graph_;
    MapSchema& pool_;
    bool verify_;
    WorkBudget budget_;
    RawOperands operands_{graph_, budget_};
    PointQueryPool* view_ = nullptr;
    std::map<std::string, TypeId, std::less<>> generated_;
    std::set<TypeId> used_;
    TypeId integer_ = 0;
    TypeId number_ = 0;
    TypeId string_ = 0;
    TypeId indices_ = 0;
    TypeId path_ = 0;
    std::map<TypeId, Nodes> markerSamples_;

    TypeId raw(TypeId id) const { return view_ ? view_->raw(id) : id; }

    Nodes raw(Nodes ids) const
    {
        if (view_)
            for (auto& id : ids)
                id = view_->raw(id);
        return ids;
    }

    /** A closed generated node is verified against its producer-derived fields on read.
     * Never accept a checksum-valid artifact that changes a Context edge to enumerable data.
     */
    static void
    checkGeneratedFields(Schema const& type, Fields const& fields, std::string const& key)
    {
        size_t count = 0;
        type.forEachDirectField(
            [&fields, &key, &count](auto const& field)
            {
                if (auto it = fields.find(field.name()); it == fields.end() ||
                    !std::ranges::equal(it->second.types, field.types()) ||
                    field.role() != it->second.role || field.required() != it->second.required ||
                    field.multimap() != it->second.multimap)
                    invalid("invalid generated field: " + key + "/" + std::string(field.name()));
                ++count;
            });
        if (count != fields.size())
            invalid("incomplete generated fields: " + key);
    }

    void checkGeneratedMetadata(TypeId id, Schema const& type, std::string const& key) const
    {
        auto const& row = graph_.data(id);
        if (row.owners || row.pointer || row.metaType || row.zserioType || row.attributeType ||
            row.attributeCode || row.annotations || !type.typeName().empty() || type.nullable() ||
            type.enumValueCount() || !type.directEnumSymbols().empty())
            invalid("unexpected generated type metadata: " + key);
        type.forEachFieldAlias([&key](auto, auto)
                               { invalid("unexpected generated field alias: " + key); });
        type.forEachNamedValue([&key](auto const&)
                               { invalid("unexpected generated literal: " + key); });
    }

    TypeId node(
        std::string key,
        Kind kind,
        Fields fields = {},
        Nodes items = {},
        std::string_view unit = {},
        bool open = false)
    {
        budget_.charge(1 + fields.size() + items.size());
        auto [pos, inserted] = generated_.try_emplace(key, 0);
        if (!inserted && used_.contains(pos->second))
            return pos->second;
        if (verify_ && inserted)
            invalid("missing generated type " + key);
        auto id = verify_ ? pos->second : view_ ? view_->addSchema(kind) : pool_.addSchema(kind);
        pos->second = id;
        used_.insert(id);
        if (verify_) {
            auto type = pool_.schemaType(id);
            checkGeneratedMetadata(id, type, key);
            if (type.kind() != kind || type.open() != open || type.baseType() ||
                !type.alternatives().empty() || type.composition() != Composition::None ||
                !std::ranges::equal(type.elements(), items))
                invalid("invalid generated type shape: " + key);
            checkGeneratedFields(type, fields, key);
            auto d = type.numericDomain();
            if (bool(d) != !unit.empty() ||
                (d &&
                 (d->unit != unit || d->scale != 1 || d->offset != 0 || !d->encoding.empty() ||
                  d->minimum || d->maximum || !d->ordinaryRanges.empty() || d->complete)))
                invalid("invalid generated physical unit");
            return id;
        }
        auto write = [&](auto& destination)
        {
            if (open)
                destination.setOpen(id, true);
            for (auto const& [name, edge] : fields) {
                for (auto child : edge.types)
                    destination.addFieldSchema(id, name, child, edge.multimap);
                destination.setFieldRole(id, name, edge.role);
                destination.setFieldRequired(id, name, edge.required);
            }
            for (auto child : items)
                destination.addElementSchema(id, child);
            if (!unit.empty())
                destination.schemaType(id).asScalar().setNumericDomain({.unit = unit});
        };
        if (view_) {
            write(*view_);
            view_->bindResult(id, key, graph_.pointResultAny);
        }
        else {
            auto& row = graph_.data(id);
            row.flags = PointQueryFlag;
            row.key = graph_.text(key);
            write(pool_);
        }
        return id;
    }

    /** Collect member names on concrete payload/choice arms, retaining all raw targets. */
    Fields fieldsOf(Nodes const& types)
    {
        Fields result;
        for (auto id : operands_.leaves(types, true)) {
            if (!only(pool_.schemaType(id), Value::Object))
                continue;
            pool_.schemaType(id).forEachField(
                [&](auto const& f)
                {
                    budget_.charge(1 + f.types().size());
                    auto& edge = result[std::string(f.name())];
                    edge.role = f.role();
                    edge.multimap |= f.multimap();
                    auto children = f.types();
                    if (children.empty())
                        edge.types.push_back(0);
                    else
                        edge.types.insert(edge.types.end(), children.begin(), children.end());
                });
        }
        for (auto& [_, edge] : result)
            unique(edge.types);
        return result;
    }

    /** Owner metadata alone is not proof of placement. Start at this host's physical layer map
     * and require a matching named Attribute use site on the reachable edge or choice arm.
     */
    Sites sites(TypeId feature, std::string_view featureName, std::string_view featureLayer)
    {
        Sites result;
        auto properties = pool_.schemaType(feature).field("properties");
        if (!properties || properties.role() != Role::Data || properties.multimap())
            return result;
        Nodes props(properties.types().begin(), properties.types().end());
        std::erase(props, simfil::NoTypeId);
        auto propFields = fieldsOf(props);
        auto layerMap = propFields.find("layer");
        if (layerMap == propFields.end() || layerMap->second.role != Role::Data)
            return result;
        auto layerTypes = layerMap->second.types;
        std::erase(layerTypes, simfil::NoTypeId);
        for (auto& [layerName, layer] : fieldsOf(layerTypes)) {
            if (layer.role != Role::Data)
                continue;
            std::erase(layer.types, simfil::NoTypeId);
            for (auto& [attrName, attr] : fieldsOf(layer.types)) {
                if (attr.role != Role::Data)
                    continue;
                for (auto id : attr.types) {
                    if (!id)
                        continue;
                    auto owns = [&](TypeId t)
                    {
                        for (auto const& site : graph_.ownerSites(graph_.data(t).owners)) {
                            budget_.charge();
                            if ((!site.featureLayer ||
                                 graph_.name(site.featureLayer) == featureLayer) &&
                                graph_.name(site.feature) == featureName &&
                                graph_.name(site.layer) == layerName &&
                                graph_.name(site.name) == attrName)
                                return true;
                        }
                        return false;
                    };
                    bool named = owns(id);
                    if (!named)
                        for (auto arm : operands_.leaves({id}, true))
                            named |= owns(arm);
                    if (named) {
                        // Keep the whole physical edge: a second target may not have a
                        // separate owner row but is still a possible payload at this site.
                        result[layerName][attrName].attributes = attr.types;
                        break;
                    }
                }
            }
        }
        return result;
    }

    struct Output
    {
        Nodes raw;
        Nodes alternative;
        Edge physical;
        std::string unit;
    };

    void requireStoredTags(Nodes const& attributes)
    {
        // Follow stored Attribute positions, not a virtual marker or a record's own field.
        for (auto id : operands_.follow(attributes, {"validity"})) {
            Nodes entries{id};
            if (only(pool_.schemaType(id), Value::Array))
                entries = operands_.elements(entries);
            for (auto tag : operands_.follow(entries, {"tag"}))
                if (!only(pool_.schemaType(tag), Value::String))
                    invalid("taggedValidity requires stored string tags");
        }
    }

    void checkStation(
        Nodes const& ids,
        Position::Kind axis,
        std::optional<Bound> const& upper,
        std::optional<std::string_view>& axisUnit)
    {
        if (axis != Position::Kind::VertexMeasure) {
            operands_.numeric(ids, axis != Position::Kind::Distance, int64_t{0}, upper);
            return;
        }
        operands_.numeric(ids, false);  // An M coordinate can have a negative origin.
        for (auto id : ids)
            if (auto d = pool_.schemaType(id).numericDomain(); d && !d->unit.empty()) {
                if (axisUnit && *axisUnit != d->unit)
                    invalid("vertex measures and record stations use different units");
                axisUnit = d->unit;
            }
    }

    template <class Operand>
    void checkAxisOperands(PointSeries const& s, Nodes const& attributes, Operand const& operand)
    {
        auto const& p = s.position_;
        auto axis = p.kind_ == Position::Kind::Interval ? p.intervalAxis_ : p.kind_;
        if (axis == Position::Kind::TaggedValidity) {
            requireStoredTags(attributes);
            return;
        }
        if (axis == Position::Kind::Dense)
            return;
        auto start = operand(p.field_);
        std::optional<Bound> upper;
        if (axis == Position::Kind::Fraction) {
            auto bits = p.bits_.empty() ?
                operands_.follow(attributes, p.bitsFromAttribute_, true) :
                operand(p.bits_);
            operands_.numeric(bits, true, int64_t{1}, int64_t{63});
            unsigned maxBits = 63;
            if (auto width = operands_.outerBound(bits, true); width && less(*width, int64_t{63}))
                maxBits = std::visit([](auto n) { return static_cast<unsigned>(n); }, *width);
            upper = (uint64_t{1} << maxBits) - 1;
            }
            std::optional<std::string_view> axisUnit;
            auto station = [this, axis, &upper, &axisUnit](Nodes const& ids)
            {
                checkStation(ids, axis, upper, axisUnit);
            };
            if (axis == Position::Kind::VertexMeasure)
                station(operands_.elements(operands_.follow(attributes, p.vertexMeasures_, true)));
            station(start);
            if (p.kind_ == Position::Kind::Interval) {
                auto end = operand(p.end_);
                station(end);
                auto first = operands_.outerBound(start, false);
                auto last = operands_.outerBound(end, true);
                if (first && last &&
                    (less(*last, *first) ||
                     ((!p.includeStart_ || !p.includeEnd_) && !less(*first, *last))))
                    invalid("interval endpoints cannot form a nonempty interval");
            }
    }

    struct PhysicalShape
    {
        bool onlyIntegers = true;
        bool transformed = false;
        bool differentUnit = false;
        std::optional<std::string> unit;
    };
    void checkRawScalar(
        PhysicalShape& shape,
        TypeId id,
        PointSeries::Field const& field,
        PointSeries::Codec const* codec,
        bool linear)
    {
        auto type = pool_.schemaType(id);
        bool number = only(type, Value::Int) || only(type, Value::Float);
        shape.onlyIntegers &= only(type, Value::Int);
        if (!number && !only(type, Value::Bool) && !only(type, Value::String) &&
            !only(type, Value::Bytes) && !type.isBitmask())
            invalid("point output is not a declared scalar: " + field.name_);
        if (codec || linear || !field.unit_.empty())
            operands_.numeric({id}, codec && !codec->codes_.empty());
        auto domain = type.numericDomain();
        std::string_view u = field.unit_;
        if (u.empty() && domain)
            u = domain->unit;
        if (shape.unit && *shape.unit != u)
            invalid("conflicting physical units for " + field.name_);
        shape.unit = std::string(u);
        shape.differentUnit |= !field.unit_.empty() && (!domain || domain->unit != field.unit_);
        if (domain)
            shape.transformed |= domain->scale != 1 || domain->offset != 0;
        // A shared table must be viable for every selected encoded scalar type.
        if (codec && domain && !codec->codes_.empty()) {
            operands_.numeric({id}, true, {}, codec->codes_.front().raw_);
            operands_.numeric({id}, true, codec->codes_.back().raw_);
        }
    }

    void
    typeOutput(LayerSchema const& layer, PointSeries::Field const& field, bool linear, Output& out)
    {
        auto* codec = layer.pointCodec(field.codec_);
        if (!field.codec_.empty() && !codec)
            invalid("unknown portable codec " + field.codec_);

        if (linear && codec && codec->tableOnly_ &&
            std::ranges::none_of(
                codec->codes_,
                [](auto const& code) { return code.value_.has_value(); }))
            invalid("linear interpolation requires ordinary numeric codec values");
        PhysicalShape shape{.transformed = bool(codec) || linear};
        for (auto id : out.raw)
            checkRawScalar(shape, id, field, codec, linear);
        out.unit = shape.unit.value_or("");
        if (!shape.transformed && !shape.differentUnit)
            out.physical.types = raw(out.raw);  // Preserve raw scalar metadata on a true identity.
        else {
            auto kind = !shape.transformed && shape.onlyIntegers ? Kind::Int : Kind::Float;
            out.physical.types = {
                out.unit.empty() ?
                    number_ :
                    node(
                        childKey(kind == Kind::Int ? "integral-unit" : "physical", out.unit),
                        kind,
                        {},
                        {},
                        out.unit)};
        }
    }

    Nodes addReferencedRecords(
        Nodes& records,
        PointSeries const& s,
        Nodes const& attributes,
        TypeId feature)
    {
        auto branches = operands_.elements(operands_.follow(attributes, s.branches_, true));
        auto target = operands_.follow(branches, s.branchTarget_);
        auto host = operands_.follow({feature}, s.hostTarget_);
        auto kind = [this](TypeId id)
        {
            auto t = pool_.schemaType(id);
            if (only(t, Value::String))
                return Value::String;
            if (only(t, Value::Int))
                return Value::Int;
            invalid("referenced profile target is not an identity scalar");
        };
        auto expected = kind(host.front());
        for (auto id : host)
            if (kind(id) != expected)
                invalid("ambiguous host target type");
        for (auto id : target)
            if (kind(id) != expected)
                invalid("incompatible referenced profile target type");
        auto local = operands_.follow(branches, s.branchRecords_);
        records.insert(records.end(), local.begin(), local.end());
        unique(records);
        return target;
    }

    /** Bind both local and referenced records. No implicit array flattening, fallback to a
     * first union arm, or resolution by an unqualified feature name is allowed here. */
    std::map<std::string, Output, std::less<>>
    outputs(LayerSchema const& layer, PointSeries const& s, Nodes const& attributes, TypeId feature)
    {
        auto records = operands_.follow(attributes, s.records_, true);
        Nodes alternatives;
        if (!s.branches_.empty())
            alternatives = addReferencedRecords(records, s, attributes, feature);
        if (!s.parallel_)
            records = operands_.elements(records);
        else
            for (auto id : records)
                if (!only(pool_.schemaType(id), Value::Object))
                    invalid("parallel records require an object of columns");
        auto operand = [this, &records, &s](Path const& path)
        {
            auto result = operands_.follow(records, path);
            return s.parallel_ ? operands_.elements(result) : result;
        };
        checkAxisOperands(s, attributes, operand);
        if (!s.alternative_.empty()) {
            alternatives = operand(s.alternative_);
            for (auto id : alternatives) {
                auto type = pool_.schemaType(id);
                if (!only(type, Value::String) && !only(type, Value::Int))
                    invalid("alternative must be an integer or string key");
            }
        }
        std::map<std::string, Output, std::less<>> result;
        for (auto const& field : s.fields_) {
            auto& out = result[field.name_];
            out.raw = operand(field.path_);
            out.alternative = alternatives;
            typeOutput(layer, field, s.sampling_ == PointSeries::Sampling::Linear, out);
        }
        return result;
    }

    /** Only declared series own typed explanation data on the wire. Ordinary named
     * attribute lookup, lists and occurrence fields are compiled in the host view. */
    TypeId sampleTypes(
        std::string const& key,
        LayerSchema const& layer,
        Site const& site,
        TypeId feature,
        Fields* fields)
    {
        Fields samples;
        Fields markerFields;
        for (auto series : site.series) {
            for (auto& [name, out] : outputs(layer, *series, site.attributes, feature)) {
                auto sampleKey = childKey(key + "/sample", name);
                Fields contributors{
                    {"recordIndex", {integer_, Role::Data, true}},
                    {"weight", {number_, Role::Data, true}},
                    {"path", {path_, Role::Data, true}}};
                contributors["raw"].types = raw(std::move(out.raw));
                auto contributor =
                    node(sampleKey + "/source", Kind::Object, std::move(contributors));
                Fields candidate{
                    {"contributors",
                     {node(sampleKey + "/sources", Kind::Array, {}, {contributor}),
                      Role::Data,
                      true}},
                    {"value", out.physical},
                    {"status", Edge{string_}},
                    {"lower", Edge{number_}},
                    {"upper", Edge{number_}},
                    {"unit", Edge{string_}}};
                if (series->occurrenceContinuations_)
                    candidate["continuation"] = Edge{string_};
                if (!out.alternative.empty())
                    candidate["alternative"].types = raw(std::move(out.alternative));
                auto value = node(sampleKey, Kind::Object, std::move(candidate));
                samples[name] = Edge{node(sampleKey + "/list", Kind::Array, {}, {value})};
                if (!view_ && !series->markerTag_.empty())
                    markerFields[name] = samples[name];
                if (fields)
                    (*fields)[name] = std::move(out.physical);
            }
        }
        if (!markerFields.empty()) {
            auto marker = node(key + "/marker-samples", Kind::Object, std::move(markerFields));
            // Some tiles annotate a union Attribute, others its selected physical arm.
            // The shared attribute-query root must include all *possible* named uses.
            auto attrs = operands_.leaves(site.attributes);
            attrs.insert(attrs.end(), site.attributes.begin(), site.attributes.end());
            unique(attrs);
            bool bound = false;
            for (auto attr : attrs)
                if (auto query = graph_.findQueryRoot(feature, attr)) {
                    markerSamples_[query].push_back(marker);
                    bound = true;
                }
            if (!bound)
                invalid("no attribute-query root for a marker use");
        }
        return samples.empty() ?
            node("empty-samples", Kind::Object) :
            node(key + "/samples", Kind::Object, std::move(samples));
    }

    TypeId
    occurrence(std::string const& key, LayerSchema const& layer, Site const& site, TypeId feature)
    {
        Fields fields = fieldsOf(site.attributes);
        if (view_)
            for (auto& [_, edge] : fields)
                edge.types = raw(std::move(edge.types));
        fields["$attributeIndex"] = {integer_, Role::Data, true};
        fields["$layer"] = {string_, Role::Data, true};
        fields["$name"] = {string_, Role::Data, true};
        fields["$layerId"] = Edge{integer_};
        fields["$validities"] = {indices_, Role::Data, true};
        auto hide = [&](std::string_view name)
        {
            if (auto it = fields.find(name); it != fields.end())
                it->second.role = Role::Context;
        };
        // These are procedural members (or occurrence routing hints), not ordinary
        // stored payload members. Named lookup still delegates to the raw Attribute.
        for (auto name :
             {"validity",
              "_sourceData",
              "_mapgetPointSeriesBranch",
              "_mapgetPointSeriesGeometry",
              "_mapgetPointSeriesContinuations"})
            hide(name);
        // V8 expanded roots hid this spelling even when it was only a producer payload field.
        if (verify_ && graph_.wireVersion == ExpandedPointVersion)
            hide("pointValidities");
        if (!site.series.empty())
            hide("attributeValue");
        for (auto series : site.series) {
            auto carrier = [&](Path const& path)
            {
                if (!path.empty())
                    hide(path.front());
            };
            carrier(series->records_);
            carrier(series->branches_);
            carrier(series->position_.vertexMeasures_);
            if (series->parallel_ && series->records_.empty()) {
                for (auto path :
                     {&series->position_.field_,
                      &series->position_.end_,
                      &series->position_.bits_,
                      &series->alternative_})
                    carrier(*path);
                for (auto const& field : series->fields_)
                    carrier(field.path_);
            }
        }
        fields["$samples"] = {sampleTypes(key, layer, site, feature, &fields), Role::Context};
        auto open = std::ranges::any_of(
            operands_.leaves(site.attributes, true),
            [&](TypeId id) { return pool_.schemaType(id).open(); });
        return node(key, Kind::Object, std::move(fields), {}, {}, open);
    }

    using OrdinaryLists = std::map<Nodes, std::pair<TypeId, TypeId>>;
    std::pair<TypeId, TypeId> occurrenceList(
        std::string const& indexKey,
        std::string const& name,
        Site const& site,
        LayerSchema const& layer,
        TypeId feature,
        OrdinaryLists& ordinaryLists)
    {
        bool ordinary = view_ && site.series.empty();
        if (ordinary) {
            if (auto it = ordinaryLists.find(site.attributes); it != ordinaryLists.end())
                return it->second;
        }
        auto use = childKey(indexKey + "/use", name);
        auto occ = occurrence(use, layer, site, feature);
        auto list = node(use + "/list", Kind::Array, {}, {occ});
        std::pair ids{occ, list};
        if (ordinary)
            ordinaryLists.emplace(site.attributes, ids);
        return ids;
    }

    TypeId
    feature(LayerSchema const& layer, std::string const& name, TypeId feature, Sites const& owners)
    {
        auto key = childKey(childKey("point", layer.name()), name);
        Fields indexes;
        Nodes all;
        // In a host-local graph, two ordinary sites with exactly the same raw
        // targets differ only in runtime values ($name, $layer, etc.). A composed
        // host with an added series will take the declared path for that site.
        OrdinaryLists ordinaryLists;
        for (auto const& [layerName, attributes] : owners) {
            auto indexKey = childKey(key + "/index", layerName);
            Fields named;
            for (auto const& [attrName, site] : attributes) {
                auto [occ, list] =
                    occurrenceList(indexKey, attrName, site, layer, feature, ordinaryLists);
                all.push_back(occ);
                named[attrName] = {list, Role::Context};
            }
            indexes[layerName] = {node(indexKey, Kind::Object, std::move(named)), Role::Context};
        }
        if (view_)
            unique(all);  // Schema alternatives, not a deduplication of runtime occurrences.
        auto attributes =
            node(key + "/attributes", Kind::Array, std::move(indexes), std::move(all));
        // A thin legacy feature need not declare the native Geometry vocabulary. Its open
        // reference is still lookup-only and never proves that an actual member is absent.
        auto geometry = raw(geometryType(feature));
        if (!geometry)
            geometry = node("open-geometry", Kind::Object, {}, {}, {}, true);
        auto root = node(
            key,
            Kind::Object,
            {{"$pointIndex", {integer_, Role::Data, true}},
             {"$geometryOrdinal", {integer_, Role::Data, true}},
             {"$feature", {raw(feature), Role::Context, true}},
             {"$geometry", {geometry, Role::Context, true}},
             {"$attributes", {attributes, Role::Data, true}}});
        return root;
    }

    TypeId geometryType(TypeId feature) const
    {
        auto id = pool_.findSchema("mapget:Geometry");
        return id ? id : pool_.schemaType(feature).field("geometry").type().id();
    }

    /** Marker candidates are lookup-only on the selected attribute query context, not
     * members of each public validity. Keep native singleton/array validity compatibility.
     */
    void markerOverlays()
    {
        if (markerSamples_.empty())
            return;
        auto validities = verify_ ? pool_.findSchema("mapget:Validities") :
                                    pool_.builtin(MapSchema::Builtin::Validities);
        auto entry = pool_.schemaType(pool_.findSchema("mapget:Validity"));
        auto shape = pool_.schemaType(validities);
        auto tag = entry.field("tag");
        auto arms = shape.alternatives();
        if (!entry || shape.composition() != Schema::Composition::AnyOf || arms.size() != 2 ||
            arms.front() != entry.id() || pool_.schemaType(arms.back()).itemType() != entry ||
            !tag || tag.required() != false || tag.role() != Role::Data || tag.multimap() ||
            tag.types().size() != 1 || tag.type().kind() != Kind::String ||
            tag.type().nullable() != false)
            invalid("marker use requires singleton/array validities with an optional string tag");
        for (auto& [query, samples] : markerSamples_) {
            auto bind = [&](std::string_view name, Nodes ids, Role role)
            {
                unique(ids);
                if (verify_) {
                    auto field = pool_.schemaType(query).field(name);
                    if (!field || field.parentType().id() != query || field.required() != false ||
                        field.multimap() || field.role() != role ||
                        !std::ranges::equal(field.types(), ids))
                        invalid("invalid marker overlay field: " + std::string(name));
                }
                else {
                    for (auto id : ids)
                        pool_.addFieldSchema(query, name, id);
                    pool_.setFieldRole(query, name, role);
                    pool_.setFieldRequired(query, name, false);
                }
            };
            bind("$samples", std::move(samples), Role::Context);
            bind("validity", {validities}, Role::Data);
        }
    }

    void registerName(std::string_view name)
    {
        if (!name.empty() && !graph_.dictionary.get(name)) {
            if (verify_)
                invalid("missing point dictionary key: " + std::string(name));
            graph_.intern(name);
        }
    }

    /** Validate namespaces before allocating point types; builders can declare codecs in any order.
     */
    using OutputNames = std::set<std::tuple<std::string, std::string, std::string, StringId>>;
    using StoredTag = std::
        tuple<std::string_view, std::string_view, std::string_view, GeomType, std::string_view>;
    using TaggedGeometries = std::map<StoredTag, std::set<std::string_view>>;
    void registerDeclaration(
        PointSeries const& row,
        OutputNames& outputNames,
        TaggedGeometries& taggedGeometries)
    {
        if (!std::ranges::is_sorted(row.fields_, {}, &PointSeries::Field::name_))
            invalid("noncanonical field order");
        for (auto key : {&row.featureType_, &row.attributeLayer_, &row.attribute_, &row.markerTag_})
            registerName(*key);
        if (row.geometryName_)
            registerName(*row.geometryName_);
        if (row.position_.kind_ == Position::Kind::TaggedValidity) {
            auto& names = taggedGeometries[{
                row.featureType_,
                row.attributeLayer_,
                row.attribute_,
                row.geometryType_,
                row.markerTag_}];
            std::string_view geometry = row.geometryName_ ?
                std::string_view(*row.geometryName_) :
                "";
            // An unqualified selector can match any single geometry of this type.
            if ((geometry.empty() && !names.empty()) || names.contains("") ||
                !names.insert(geometry).second)
                invalid(
                    "overlapping stored tag " + row.markerTag_ + " on " + row.featureType_ + "/" +
                    row.attributeLayer_ + "/" + row.attribute_);
        }
        auto path = [this](Path const& names)
        {
            for (auto const& name : names)
                registerName(name);
        };
        for (auto p :
             {&row.records_,
              &row.position_.field_,
              &row.position_.bits_,
              &row.position_.bitsFromAttribute_,
              &row.position_.vertexMeasures_,
              &row.position_.end_,
              &row.branches_,
              &row.branchTarget_,
              &row.branchRecords_,
              &row.hostTarget_,
              &row.alternative_})
            path(*p);
        for (auto const& f : row.fields_) {
            path(f.path_);
            registerName(f.name_);
            if (!outputNames
                     .emplace(
                         row.featureType_,
                         row.attributeLayer_,
                         row.attribute_,
                         graph_.dictionary.get(f.name_))
                     .second)
                invalid("duplicate output " + f.name_ + " on " + row.attribute_);
        }
    }

    void declarations(size_t index, point_schema::Declarations& entries)
    {
        if (LayerType(graph_.layerAt(index).type) != LayerType::Features)
            invalid("only feature layers can own point declarations");
        for (auto const& [name, codec] : entries.codecs) {
            checkCodec(name, codec);
            registerName(name);
        }
        for (auto const& row : entries.series)
            checkSeries(row);  // Includes nonempty fields, required by the canonical sort key.
        if (!verify_)
            std::ranges::sort(entries.series, {}, seriesKey);
        if (!std::ranges::is_sorted(entries.series, {}, seriesKey))
            invalid("noncanonical series order");
        OutputNames outputNames;
        TaggedGeometries taggedGeometries;
        for (auto const& row : entries.series)
            registerDeclaration(row, outputNames, taggedGeometries);
    }

    void primitives()
    {
        (void)node("empty-samples", Kind::Object);
        (void)node("open-geometry", Kind::Object, {}, {}, {}, true);
        integer_ = node("integer", Kind::Int);
        number_ = node("number", Kind::Float);
        string_ = node("string", Kind::String);
        indices_ = node("indices", Kind::Array, {}, {integer_});
        path_ = node("path", Kind::Array, {}, {string_, integer_});
    }

    /** The same literal owner lookup binds published declarations and host-local queries. */
    void bind(Sites& owners, PointSeries const& row)
    {
        auto group = owners.find(row.attributeLayer_);
        if (group == owners.end() || !group->second.contains(row.attribute_))
            invalid(
                "no matching use site on " + row.featureType_ + "/" + row.attributeLayer_ + "/" +
                row.attribute_);
        group->second.at(row.attribute_).series.push_back(&row);
    }

public:
    PointBuilder(Impl& graph, bool verify) : graph_(graph), pool_(graph.pool), verify_(verify) {}

    std::shared_ptr<PointQueryPool>
    query(LayerSchema const& layer, std::string const& name, TypeId host, TypeId expandedRoot)
    {
        auto view = std::make_shared<PointQueryPool>();
        TypeId root;
        if (expandedRoot) {
            // V8 published its point roots. Extend a private copy; all original
            // handles, the artifact hash and the source-side result mapping survive.
            view->importHost(graph_, expandedRoot, 0);
            root = view->raw(expandedRoot);
        }
        else {
            view->importHost(graph_, host, geometryType(host));
            view_ = view.get();
            primitives();
            auto owners = sites(host, name, layer.name());
            for (auto const& row : layer.pointSeries())
                if (row.featureType_ == name)
                    bind(owners, row);
            root = feature(layer, name, host, owners);
        }
        // Query-only context, not producer fields or new wire columns. A projected
        // heading uses the published numeric type, never a private pool ID.
        auto angle = view->addSchema(Kind::Float);
        view->bindResult(angle, "number", graph_.pointResultAny);
        view->setNullable(angle, true);
        view->schemaType(angle).asScalar().setNumericDomain({.unit = "deg"});
        auto count = view->schemaType(root).field("$pointIndex").type().id();
        auto contextField = [&](std::string_view field, TypeId type)
        {
            view->addFieldSchema(root, field, type);
            view->setFieldRole(root, field, Role::Context);
            view->setFieldRequired(root, field, true);
        };
        contextField("$heading", angle);
        contextField("$pointCount", count);
        // Candidate views inherit the point root without duplicating its graph.
        // The editor sees every applicable arm; runtime uses the one actual binding.
        auto contextRoot = [&]
        {
            auto id = view->addSchema(Kind::Object);
            view->bindResult(id, "", graph_.pointResultAny);
            view->setBaseSchema(id, root);
            return id;
        };
        auto overlayEdge = [&](TypeId parent, std::string_view key, TypeId target)
        {
            view->addFieldSchema(parent, key, target);
            view->setFieldRole(parent, key, Role::Context);
            view->setFieldRequired(parent, key, true);
        };
        auto attributes = view->schemaType(root).field("$attributes").type();
        std::set<TypeId> generalCandidates;
        std::set<TypeId> generalOccurrences;
        for (auto const& series : layer.pointSeries()) {
            if (series.featureType_ != name)
                continue;
            auto occurrence =
                attributes.field(series.attributeLayer_)
                    .type()
                    .field(series.attribute_)
                    .type()
                    .itemType();
            auto samples = occurrence.field("$samples").type();
            for (auto const& field : series.fields_) {
                auto candidate = samples.field(field.name_).type().itemType();
                if (!candidate || !occurrence)
                    invalid("missing contextual sample type for " + field.name_);
                auto [site, inserted] = view->sampleSites_.try_emplace(PointQueryPool::SampleSite{
                    series.attributeLayer_,
                    series.attribute_,
                    field.name_});
                if (!inserted)
                    continue;  // Multiple geometry declarations can expose one named site.
                if (!view->sampleRoot_)
                    view->sampleRoot_ = contextRoot();
                auto exact = site->second = contextRoot();
                for (auto id : {exact, view->sampleRoot_}) {
                    if (id == exact || generalCandidates.insert(candidate.id()).second)
                        overlayEdge(id, "$sample", candidate.id());
                    if (id == exact || generalOccurrences.insert(occurrence.id()).second)
                        overlayEdge(id, "$attribute", occurrence.id());
                    if (id == exact || view->sampleSites_.size() == 1) {
                        auto text = occurrence.field("$name").type().id();
                        for (auto key : {"$name", "$layer", "$fieldName"})
                            overlayEdge(id, key, text);
                        for (auto key : {"$attributeIndex", "$candidateIndex"})
                            overlayEdge(id, key, count);
                    }
                }
            }
        }
        view->publish(root, childKey(childKey("point", layer.name()), name));
        return view;
    }

private:
    void indexGeneratedTypes()
    {
        for (size_t i = 1; i < graph_.types.size(); ++i) {
            if (!(graph_.types[i].flags & PointQueryFlag))
                continue;
            auto key = graph_.text(graph_.types[i].key);
            if (key.empty() || !generated_.emplace(key, TypeId(i)).second)
                invalid("missing or duplicate generated type key");
        }
    }

    void initializePointVocabulary(bool expanded)
    {
        // The tile dictionary and this schema dictionary are independent. Reuse
        // protocol IDs where a producer has not already declared the spelling.
        static StringPool const vocabulary("point-static");
        for (StringId id = StringPool::MessageStr + 1; id <= StringPool::OverlayGeometryOrdinalStr;
             ++id) {
            auto spelling = vocabulary.resolve(id);
            if (spelling && !graph_.dictionary.get(*spelling)) {
                if (verify_)
                    invalid("missing point context vocabulary");
                if (graph_.dictionary.resolve(id))
                    graph_.intern(*spelling);
                else
                    graph_.dictionary.addStaticKey(id, std::string(*spelling));
            }
        }
        registerName("value");
        registerName("unit");
        primitives();
        if (!expanded) {
            auto key = "mapget:primitive:" + std::to_string(uint32_t(Kind::Any));
            graph_.pointResultAny = verify_ ? pool_.findSchema(key) : pool_.primitive(Kind::Any);
            if (!graph_.pointResultAny ||
                pool_.schemaType(graph_.pointResultAny).kind() != Kind::Any)
                invalid("missing generic point result type");
        }
    }

    void buildResultSites(
        LayerSchema const& layer,
        std::string const& name,
        TypeId id,
        Sites const& owners)
    {
        auto hostKey = childKey(childKey("point", layer.name()), name);
        for (auto const& [group, groupSites] : owners) {
            auto indexKey = childKey(hostKey + "/index", group);
            for (auto const& [attribute, site] : groupSites)
                if (!site.series.empty())
                    sampleTypes(childKey(indexKey + "/use", attribute), layer, site, id, nullptr);
        }
    }

    void buildLayer(size_t i, bool expanded)
    {
        auto layer = pool_.layer(graph_.name(graph_.layers[i].name));
        std::set<PointSeries const*> bound;
        std::map<std::string_view, std::vector<PointSeries const*>> byFeature;
        for (auto const& row : layer->pointSeries())
            byFeature[row.featureType_].push_back(&row);
        for (auto const& name : layer->featureTypes()) {
            registerName(name);
            if (!integer_)
                initializePointVocabulary(expanded);
            auto id = layer->featureSchema(name);
            auto const& declarations = byFeature[name];
            if (declarations.empty() && !expanded)
                continue;
            auto owners = sites(id, name, layer->name());
            for (auto row : declarations) {
                bind(owners, *row);
                bound.insert(row);
            }
            if (expanded) {
                auto root = feature(*layer, name, id, owners);
                graph_.pointRoots.emplace(std::pair{i, graph_.dictionary.get(name)}, root);
            }
            else {
                buildResultSites(*layer, name, id, owners);
            }
        }
        if (bound.size() != layer->pointSeries().size())
            invalid("series owner is not produced by this layer");
    }

public:
    void run()
    {
        if (verify_)
            indexGeneratedTypes();
        // V7 has no declaration section or point-type flag. Preserve its original content identity.
        if (verify_ && graph_.wireVersion == LegacyCodecVersion) {
            if (!generated_.empty())
                invalid("generated point types in a legacy schema");
            return;
        }
        bool expanded = graph_.expandedPointTypes;
        for (auto& [index, rows] : graph_.pointDeclarations)
            declarations(index, rows);
        for (size_t i = 0; i < graph_.layers.size(); ++i) {
            if (LayerType(graph_.layers[i].type) != LayerType::Features)
                continue;
            buildLayer(i, expanded);
        }
        markerOverlays();
        if (used_.size() != generated_.size())
            invalid("orphan generated type");
        bool hasPoints = !used_.empty() || !graph_.pointDeclarations.empty();
        bool hasContinuations = std::ranges::any_of(
            graph_.pointDeclarations,
            [](auto const& entry) {
                return std::ranges::any_of(
                    entry.second.series,
                    &PointSeries::occurrenceContinuations_);
            });
        if (verify_) {
            if (!hasPoints || (graph_.wireVersion == ContinuationVersion && !hasContinuations))
                invalid("noncanonical point artifact version");
        }
        else if (hasContinuations)
            graph_.wireVersion = ContinuationVersion;
        else
            graph_.wireVersion = hasPoints ? TaggedPointVersion : LegacyCodecVersion;
    }
};

/** Each host can find its live view without keeping it alive. The two most
 * recent slots across this module also own their views, while their sources exist. */
struct MapSchema::Impl::PointViewSlot
{
    // Lookup, construction and publication must run under the owning source's pointQueryMutex.
    std::shared_ptr<PointQueryPool> current() const { return live_.lock(); }

    template <class Build>
    std::shared_ptr<PointQueryPool> getOrBuild(Build const& build)
    {
        if (auto existing = current())
            return existing;
        auto created = build();
        live_ = created;
        return created;
    }

    static void
    touch(std::shared_ptr<PointViewSlot> const& slot, std::shared_ptr<PointQueryPool> const& view)
    {
        // Only weak slots are global. A dying source needs no deregistration
        // and a warm slot cannot prolong either its source or its dictionary.
        static std::mutex mutex;
        static std::array<std::weak_ptr<PointViewSlot>, 2> recent;
        std::shared_ptr<PointViewSlot> first;
        std::shared_ptr<PointViewSlot> second;
        std::shared_ptr<PointQueryPool> retired;
        {
            std::lock_guard lock(mutex);
            first = recent[0].lock();
            if (first == slot)
                return;
            second = recent[1].lock();
            if (first) {
                if (second && second != slot)
                    retired = std::move(second->warm_);
                recent[1] = first;
            }
            else if (second == slot) {
                recent[1].reset();
            }
            recent[0] = slot;
            slot->warm_ = view;
        }
        // The evicted pool and any concurrently discarded slots are destroyed
        // outside the global lock. Active evaluations own their pools directly.
    }

private:
    std::weak_ptr<PointQueryPool> live_;
    std::shared_ptr<PointQueryPool> warm_;
};

simfil::SchemaType MapSchema::Impl::pointQueryType(
    LayerSchema const& layer,
    std::string_view feature,
    bool samples,
    std::string_view group,
    std::string_view attr,
    std::string_view field) const
{
    if (!frozen || wireVersion == LegacyCodecVersion || !layer.producesFeatureType(feature))
        return {};
    auto key = std::pair{size_t(layer.addr().index()), dictionary.get(feature)};
    auto expanded = pointRoots.find(key);
    if (expandedPointTypes && expanded == pointRoots.end())
        return {};
    std::shared_ptr<PointViewSlot> slot;
    std::shared_ptr<PointQueryPool> view;
    {
        // Single-flight per source. Constructing a view never takes the process-wide lock.
        std::lock_guard lock(pointQueryMutex);
        auto it = pointViews.lower_bound(key);
        if (it == pointViews.end() || it->first != key)
            it = pointViews.emplace_hint(it, key, std::make_shared<PointViewSlot>());
        slot = it->second;
        view = slot->getOrBuild(
            [this, &layer, feature, expanded]
            {
                PointBuilder builder(*pool.schema_, false);
                return builder.query(
                    layer,
                    std::string(feature),
                    layer.featureSchema(feature),
                    expanded == pointRoots.end() ? TypeId{} : expanded->second);
            });
    }
    PointViewSlot::touch(slot, view);
    if (!samples)
        return view->schemaType(view->root_).retain();
    if (field.empty())
        return view->schemaType(view->sampleRoot_).retain();
    auto found =
        view->sampleSites_.find({std::string(group), std::string(attr), std::string(field)});
    return found == view->sampleSites_.end() ?
        simfil::SchemaType{} :
        view->schemaType(found->second).retain();
}

simfil::SchemaType MapSchema::pointResultType(simfil::SchemaType const& type) const
{
    auto view = dynamic_cast<Impl::PointQueryPool const*>(type.pool());
    if (!view || !type)
        return type;
    if (view->sourceIdentity_ != schemaId())
        throw std::invalid_argument("Point result belongs to another source schema.");
    return schemaType(view->resultTypes_.at(type.id()));
}

void MapSchema::Impl::accountPointViews(MemoryUsageBreakdown& memory, Json* counts) const
{
    std::lock_guard lock(pointQueryMutex);
    simfil::MemoryUsage usage;
    size_t live = 0;
    size_t liveTypes = 0;
    for (auto const& [_, item] : pointViews) {
        if (auto view = item->current()) {
            usage += view->usage_;
            liveTypes += view->typeCount();
            ++live;
        }
    }
    memory.add("point-query-views", usage);
    memory.add(
        "point-query-cache",
        {pointViews.size() * (sizeof(decltype(pointViews)::value_type) + sizeof(PointViewSlot)),
         pointViews.size() *
             (sizeof(decltype(pointViews)::value_type) + sizeof(PointViewSlot) +
              5 * sizeof(void*))});
    if (counts) {
        (*counts)["livePointQueryViews"] = live;
        (*counts)["livePointQueryTypes"] = liveTypes;
    }
}

void MapSchema::Impl::preparePointSchemas(bool verify)
{
    if (!pointsPrepared) {
        PointBuilder(*this, verify).run();
        pointsPrepared = true;
    }
}

static void rejectOutputOverlap(PointSeries const& other, PointSeries const& series)
{
    for (auto const& field : series.fields_)
        if (std::ranges::find(other.fields_, field.name_, &PointSeries::Field::name_) !=
            other.fields_.end())
            invalid("incompatible selector for point field " + field.name_);
}

void MapSchema::Impl::mergePointDeclarations(size_t index, point_schema::Declarations const& input)
{
    auto layer = pool.layer(name(layerAt(index).name));
    for (auto const& [key, codec] : input.codecs)
        layer->addPointCodec(key, codec);
    for (auto const& series : input.series) {
        auto& rows = pointDeclarations[index].series;
        // Merge additions to a shared series, but do not let the same public
        // field silently acquire another selector, sampler, unit or decoder.
        PointSeries* compatible = nullptr;
        for (auto& row : rows) {
            if (ownerKey(row) != ownerKey(series))
                continue;
            if (equalMembers(row, series, true)) {
                compatible = &row;
                continue;
            }
            rejectOutputOverlap(row, series);
        }
        if (!compatible) {
            layer->addPointSeries(series);
            continue;
        }
        for (auto const& field : series.fields_) {
            auto found =
                std::ranges::find(compatible->fields_, field.name_, &PointSeries::Field::name_);
            if (found == compatible->fields_.end())
                compatible->fields_.push_back(field);
            else if (!equalMembers(*found, field))
                invalid("incompatible point field " + field.name_);
        }
        std::ranges::sort(compatible->fields_, {}, &PointSeries::Field::name_);
    }
}

namespace
{
template <class T>
void accountPointMember(simfil::MemoryUsage& memory, T const& value)
{
    if constexpr (std::is_same_v<T, std::string>)
        memory += stringMemoryUsage(value);
    else if constexpr (requires { value.capacity(); }) {
        memory += vectorMemoryUsage(value);
        for (auto const& item : value)
            accountPointMember(memory, item);
    }
    else if constexpr (requires { value.has_value(); }) {
        if (value)
            accountPointMember(memory, *value);
    }
    else if constexpr (!std::is_arithmetic_v<T> && !std::is_enum_v<T>)
        point_schema::members(
            value,
            [&memory](auto, auto const& member) { accountPointMember(memory, member); });
}
}  // namespace

void MapSchema::Impl::pointMemoryUsage(MemoryUsageBreakdown& out) const
{
    simfil::MemoryUsage memory{};
    auto accountMap = [&memory]<class Map>(Map const& entries)
    {
        auto bytes = entries.size() * sizeof(typename Map::value_type);
        memory += simfil::MemoryUsage{bytes, bytes + entries.size() * 3 * sizeof(void*)};
    };
    accountMap(pointRoots);
    accountMap(pointDeclarations);
    for (auto const& [index, entries] : pointDeclarations) {
        accountPointMember(memory, entries.series);
        accountMap(entries.codecs);
        for (auto const& [name, codec] : entries.codecs) {
            accountPointMember(memory, name);
            accountPointMember(memory, codec);
        }
    }
    out.add("point-schemas", memory);
}
}  // namespace mapget
