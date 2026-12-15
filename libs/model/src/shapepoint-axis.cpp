#include "shapepoint-axis.h"
#include "attrpoint.h"
#include "featurelayer.h"
#include "shapepoint-series.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <numeric>
#include <set>

namespace mapget::shape
{
namespace
{
double segmentLength(Point a, Point b, PointSeries::Measure measure)
{
    return measure == PointSeries::Measure::Wgs84Planar2D ?
        std::hypot(b.x - a.x, b.y - a.y) :
        a.geographicDistanceTo(b);
}
double atStation(std::vector<double> const& table, double index)
{
    if (table.empty() || !std::isfinite(index) || index < 0 || index > table.size() - 1)
        throw PointQueryError("Invalid geometry station.");
    auto i = static_cast<size_t>(index);
    return i + 1 == table.size() ?
        table.back() :
        std::lerp(table[i], table[i + 1], index - double(i));
}

bool sameHorizontalPosition(Point a, Point b)
{
    return a.y == b.y && (a.x == b.x || std::remainder(a.x - b.x, 360.) == 0.);
}

// Project each great-circle direction into the SAME local east/north frame at the vertex.
// Unit vectors give the shorter and longer adjoining edges equal weight at a bend.
std::optional<double> lineHeading(Point at, std::optional<Point> previous, std::optional<Point> next)
{
    if (!std::isfinite(at.x) || !std::isfinite(at.y) || std::abs(at.y) >= 90.)
        return {};
    constexpr auto rad = std::numbers::pi / 180.;
    constexpr auto eps = 16 * std::numeric_limits<double>::epsilon();
    double east = 0.;
    double north = 0.;
    auto addDirection = [&](Point p, double sign)
    {
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || std::abs(p.y) > 90.)
            return false;
        const double lon = std::remainder(p.x - at.x, 360.) * rad;
        const double cosLat = std::cos(p.y * rad);
        const double halfSin = std::sin(lon / 2.);
        const double e = cosLat * std::sin(lon);
        const double n = std::sin((p.y - at.y) * rad) +
            2. * std::sin(at.y * rad) * cosLat * halfSin * halfSin;
        const double length = std::hypot(e, n);
        if (!(length > eps))
            return false;
        east += sign * e / length;
        north += sign * n / length;
        return true;
    };
    if ((previous && !addDirection(*previous, -1.)) || (next && !addDirection(*next, 1.)) ||
        std::hypot(east, north) <= eps)
        return {};
    double bearing = std::atan2(east, north) / rad;
    if (bearing < 0.)
        bearing += 360.;
    return bearing == 360. || bearing == 0. ? 0. : bearing;
}
}  // namespace

Axis::Axis(model_ptr<Feature> host, uint32_t ordinal, std::function<bool()> cancelled)
    : host_(std::move(host)),
      ordinal_(ordinal),
      cancelled_(std::move(cancelled)),
      indexes(std::make_shared<RecordIndexes>())
{
    if (auto collection = host_->geomOrNull()) {
        if (auto node = collection->mergedAt(ordinal)) {
            auto geometry = host_->model().resolve<Geometry>(*node);
            // Bounds and GLTF node indices are encoded in the point buffer,
            // but neither is an authored geometry vertex.
            if (geometry->geomType() != GeomType::AABB &&
                geometry->geomType() != GeomType::GltfNodeIndex)
                geometry_ = geometry;
        }
    }
}

void Axis::check() const
{
    if (cancelled_ && cancelled_())
        throw Cancelled{};
}

std::optional<double> Axis::headingAt(uint32_t index) const
{
    if (!geometry_ || geometry_->geomType() != GeomType::Line)
        return {};
    check();
    const auto count = geometry_->numPoints();
    const auto at = geometry_->pointAt(index);
    auto before = [&](uint32_t i) -> std::optional<Point>
    {
        if (i)
            return geometry_->pointAt(i - 1);
        return {};
    };
    auto after = [&](uint32_t i) -> std::optional<Point>
    {
        if (size_t(i) + 1 < count)
            return geometry_->pointAt(size_t(i) + 1);
        return {};
    };
    auto previous = before(index);
    auto next = after(index);
    if (!(previous && sameHorizontalPosition(at, *previous)) &&
        !(next && sameHorizontalPosition(at, *next)))
        return lineHeading(at, previous, next);

    // A long vertical/duplicate run shares one tangent, including at one-sided endpoints.
    // Cache just that run rather than scanning it once per vertex or indexing every line.
    std::lock_guard lock(headingMutex_);
    auto found = coincidentHeadings_.lower_bound(index);
    if (found != coincidentHeadings_.end() && found->second.first <= index)
        return found->second.second;
    uint32_t first = index;
    uint32_t last = index;
    while (previous && sameHorizontalPosition(at, *previous)) {
        previous = before(--first);
        if (!(first % 128))
            check();
    }
    while (next && sameHorizontalPosition(at, *next)) {
        next = after(++last);
        if (!(last % 128))
            check();
    }
    auto heading = lineHeading(at, previous, next);
    coincidentHeadings_.emplace_hint(found, last, std::pair{first, heading});
    return heading;
}

bool Axis::owns(FeatureId const& ref) const
{
    auto id = host_->id();
    if (id->borrowedModel() == ref.borrowedModel() && id->addr() == ref.addr())
        return true;
    return ref.typeId() == id->typeId() && ref.mapId() == id->mapId() &&
        ref.keyValuePairs() == id->keyValuePairs();
}

bool Axis::near(double a, double b)
{
    return std::abs(a - b) <=
        8 * std::numeric_limits<double>::epsilon() * std::max({1., std::abs(a), std::abs(b)});
}

model_ptr<AttrPointSequence> logicalSequence(Validity const& validity)
{
    if (auto point = validity.attrPointIndex())
        return point->sequence();
    if (auto range = validity.attrPointIndexRange())
        return range->sequence();
    return {};
}

void Axis::inventoryGeometries() const
{
    std::call_once(catalogued_, [this] { collectGeometryInventory(); });
}

void Axis::collectGeometryInventory() const
{
    uint32_t ordinal = 0;
    uint32_t sameType = 0;
    uint32_t sameName = 0;
    std::optional<uint32_t> firstLine;
    std::optional<uint32_t> unnamedLine;
    auto name = geometry_->name();
    host_->geomOrNull()->forEachGeometry(
        [this, &ordinal, &sameType, &sameName, &name, &firstLine, &unnamedLine](auto const& g)
        {
            if (!(ordinal % 128))
                check();
            if (g->geomType() == geometry_->geomType()) {
                ++sameType;
                if (g->name() == name)
                    ++sameName;
            }
            if (g->geomType() == GeomType::Line) {
                if (!firstLine.has_value())
                    firstLine = ordinal;
                if (!unnamedLine.has_value() && !g->name())
                    unnamedLine = ordinal;
            }
            ++ordinal;
            return true;
        });
    sameType_ = sameType;
    sameTypeAndName_ = sameName;
    fallback_ = (unnamedLine.has_value() ? unnamedLine : firstLine) == ordinal_;
}

void Axis::selectByValidity(
    PointSeries const& decl,
    Validity const& v,
    std::optional<uint32_t>& chosen) const
{
    if (v.tag())
        return;  // Value geometries cannot choose the assignment geometry.
    if (auto ref = v.featureId(); ref && !owns(*ref))
        return;
    auto seq = logicalSequence(v);
    auto target = v.simpleGeometry();
    auto name = v.geometryName();
    if (!seq && !target && !name)
        return;
    if (seq && !owns(*seq->featureId()))
        return;
    uint32_t g = 0;
    host_->geomOrNull()->forEachGeometry(
        [&decl, &seq, &g, &name, &target, &chosen](auto const& candidate)
        {
            if (candidate->geomType() == decl.geometryType_ &&
                (!decl.geometryName_ || candidate->name() == decl.geometryName_) &&
                (!seq || seq->geometryIndex() == g) && (!name || candidate->name() == name) &&
                (!target ||
                 (target->borrowedModel() == candidate->borrowedModel() &&
                  target->addr() == candidate->addr())))
            {
                if (chosen.has_value() && *chosen != g)
                    throw PointQueryError(
                        "Point series selects multiple geometries on this feature.");
                chosen = g;
            }
            ++g;
            return true;
        });
}

bool Axis::selects(PointSeries const& decl, Attribute const& attr) const
{
    if (geometry_->geomType() != decl.geometryType_ ||
        (decl.geometryName_ && geometry_->name() != decl.geometryName_))
        return false;
    if (auto selected = attr.pointSeriesGeometry(); selected.has_value())
        return *selected == ordinal_;
    inventoryGeometries();
    if ((decl.geometryName_ ? sameTypeAndName_ : sameType_) == 1)
        return true;

    // Only original host references can resolve a non-unique declaration.
    // Lengths, coordinates and the order in which matching lines appeared cannot.
    auto valid = attr.validityOrNull();
    std::optional<uint32_t> chosen;
    for (uint32_t i = 0; valid && i < valid->size(); ++i) {
        if (!(i % 128))
            check();
        auto v = attr.model().resolve<Validity>(*valid->at(i));
        selectByValidity(decl, *v, chosen);
    }
    if (!chosen.has_value())
        throw PointQueryError("Point series selects multiple geometries on this feature.");
    return *chosen == ordinal_;
}

bool Axis::fallbackGeometry() const
{
    inventoryGeometries();
    return fallback_;
}

std::vector<double> const& Axis::lengths(PointSeries::Measure measure) const
{
    auto& table = lengths_[size_t(measure)];
    std::call_once(
        table.built,
        [&]
        {
            auto count = geometry_->numPoints();
            std::vector<double> values(count);
            for (size_t i = 1; i < count; ++i) {
                if (!(i % 256))
                    check();
                auto a = geometry_->pointAt(i - 1);
                auto b = geometry_->pointAt(i);
                values[i] = values[i - 1] + segmentLength(a, b, measure);
            }
            table.values = std::move(values);
            ++distanceTables;
        });
    return table.values;
}

double Axis::distanceAt(double index, PointSeries::Measure measure) const
{
    return atStation(lengths(measure), index);
}

double
Axis::logicalDistanceAt(AttrPointSequence const& seq, double logical, PointSeries::Measure measure)
    const
{
    if (!seq.attrPointCount())
        return distanceAt(logical, measure);
    std::shared_ptr<Lengths> table;
    {
        std::lock_guard guard(logicalMutex_);
        auto& found = logicalLengths_[{seq.addr().value_, measure}];
        if (!found)
            found = std::make_shared<Lengths>();
        table = found;
    }
    std::call_once(
        table->built,
        [this, &table, &seq, measure]
        {
            table->values = logicalLengths(seq, measure);
            ++distanceTables;
        });
    return atStation(table->values, logical);
}

std::vector<double>
Axis::logicalLengths(AttrPointSequence const& seq, PointSeries::Measure measure) const
{
    std::vector<double> values(seq.positionCount());
    auto points = seq.attrPoints();
    uint32_t cursor = 0;
    uint32_t original = 0;
    Point previous;
    auto inserted = points->attrPointAt(0);
    for (uint32_t i = 0; i < values.size(); ++i) {
        if (!(i % 256))
            check();
        Point p;
        if (inserted && inserted->index() == i) {
            p = inserted->point();
            inserted = ++cursor < seq.attrPointCount() ?
                points->attrPointAt(cursor) :
                model_ptr<AttrPoint>{};
        }
        else
            p = geometry_->pointAt(original++);
        if (i)
            values[i] = values[i - 1] + segmentLength(previous, p, measure);
        previous = p;
    }
    return values;
}

std::optional<double> Axis::vertexAt(double distance, PointSeries::Measure measure) const
{
    auto const& table = lengths(measure);
    if (table.empty() || !std::isfinite(distance) || distance < 0 || distance > table.back())
        return {};
    if (distance == 0.)
        return 0.;
    if (distance == table.back())
        return last();
    auto it = std::ranges::lower_bound(table, distance);
    size_t hi = it - table.begin();
    if (*it == distance)
        return double(hi);
    return double(hi - 1) + (distance - table[hi - 1]) / (table[hi] - table[hi - 1]);
}

double Axis::logicalVertex(AttrPointSequence const& sequence, uint32_t logical) const
{
    if (sequence.geometryIndex() != ordinal_ || !owns(*sequence.featureId()) ||
        logical >= sequence.positionCount())
        throw PointQueryError("Logical index references a different point sequence.");
    auto points = sequence.attrPoints();
    uint32_t lo = 0;
    uint32_t hi = sequence.attrPointCount();
    while (lo < hi) {
        auto mid = std::midpoint(lo, hi);
        if (points->attrPointAt(mid)->index() < logical)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == sequence.attrPointCount() || points->attrPointAt(lo)->index() != logical)
        return double(logical - lo);
    // Insertions have no original ordinal. Distribute a run strictly between its
    // original neighbours to preserve bounds without turning it into a vertex.
    auto next = lo;
    auto prior = lo;
    while (next + 1 < sequence.attrPointCount() &&
           points->attrPointAt(next + 1)->index() == points->attrPointAt(next)->index() + 1)
        ++next;
    while (prior &&
           points->attrPointAt(prior - 1)->index() + 1 == points->attrPointAt(prior)->index())
        --prior;
    return double(logical - lo) - 1. + double(lo - prior + 1) / double(next - prior + 2);
}

std::optional<double> Axis::project(Point p) const
{
    std::optional<double> result;
    double nearest = std::numeric_limits<double>::infinity();
    for (size_t i = 0; i + 1 < geometry_->numPoints(); ++i) {
        if (!(i % 256))
            check();
        auto a = geometry_->pointAt(i);
        auto b = geometry_->pointAt(i + 1);
        auto dx = b.x - a.x;
        auto dy = b.y - a.y;
        auto px = p.x - a.x;
        auto py = p.y - a.y;
        auto d = dx * dx + dy * dy;
        if (!d)
            continue;
        auto t = (px * dx + py * dy) / d;
        auto score = px * px + py * py;
        if (t >= 0 && t <= 1 && score < nearest) {
            result = double(i) + t;
            nearest = score;
        }
    }
    return result;
}

static std::optional<Axis::Span> logicalCoverage(Axis const& axis, Validity const& v)
{
    auto p = v.attrPointIndex();
    auto r = v.attrPointIndexRange();
    auto seq = p ? p->sequence() : r->sequence();
    if (!seq || seq->geometryIndex() != axis.ordinal_ || !axis.owns(*seq->featureId()))
        return {};
    return Axis::Span{
        axis.logicalVertex(*seq, p ? p->index() : r->start()),
        axis.logicalVertex(*seq, p ? p->index() : r->end())};
}

std::optional<Axis::Span>
Axis::coverage(Validity const& v, PointSeries::Measure measure, bool declared) const
{
    if (auto ref = v.featureId(); ref && !owns(*ref))
        return {};
    if (auto name = v.geometryName(); name && geometry_->name() != name)
        return {};
    auto kind = v.geometryDescriptionType();
    if (kind == Validity::FeatureTransition || v.direction() == Validity::None)
        return {};
    if (kind == Validity::SimpleGeometry) {
        auto g = v.simpleGeometry();
        if (!g || g->borrowedModel() != geometry_->borrowedModel() ||
            g->addr() != geometry_->addr())
            return {};
        return Span{0, last()};
    }
    if (kind == Validity::AttrPointIndexValidity || kind == Validity::AttrPointIndexRangeValidity) {
        return logicalCoverage(*this, v);
    }
    if (!declared && !v.geometryName() && !fallbackGeometry())
        return {};
    if (kind == Validity::NoGeometry)
        return Span{0, last()};
    if (auto p = v.offsetPoint()) {
        if (auto i = offsetVertex(v.geometryOffsetType(), *p, measure); i.has_value())
            return Span{*i, *i};
    }
    else if (auto r = v.offsetRange()) {
        auto a = offsetVertex(v.geometryOffsetType(), r->first, measure);
        auto b = offsetVertex(v.geometryOffsetType(), r->second, measure);
        if (a.has_value() && b.has_value())
            return std::minmax(*a, *b);
    }
    return {};
}

std::optional<double>
Axis::offsetVertex(Validity::GeometryOffsetType kind, Point p, PointSeries::Measure measure) const
{
    switch (kind) {
    case Validity::BufferOffset:
        return p.x >= 0 && p.x <= last() ? std::optional(p.x) : std::nullopt;
    case Validity::MetricLengthOffset: return vertexAt(p.x, PointSeries::Measure::GeographicMetres);
    case Validity::RelativeLengthOffset:
        if (p.x == 0)
            return 0.;
        if (p.x == 1)
            return last();
        if (p.x < 0 || p.x > 1 || !distanceAt(last(), measure))
            return {};
        return vertexAt(p.x * distanceAt(last(), measure), measure);
    case Validity::GeoPosOffset: return project(p);
    default: return {};
    }
}

std::span<uint32_t const> RecordIndexes::verticesAt(Axis const& axis, Point p)
{
    auto finite = [](Point q)
    {
        return std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z);
    };
    if (!finite(p))
        return {};
    std::call_once(
        verticesBuilt_,
        [&]
        {
            decltype(verticesByPosition_) positions;
            auto vertices = model_ptr<PointBufferNode>::make(
                axis.geometry_->owningModel(),
                axis.geometry_->addr());
            for (uint32_t i = 0; i < vertices->size(); ++i) {
                if (!(i % 256))
                    axis.check();
                auto q = vertices->pointAt(i);
                if (finite(q))
                    positions[{q.x, q.y, q.z}].push_back(i);
            }
            verticesByPosition_ = std::move(positions);
        });
    auto it = verticesByPosition_.find({p.x, p.y, p.z});
    if (it == verticesByPosition_.end())
        return {};
    return it->second;
}

template <class Emit>
static void visitPointAnchor(
    Axis const& axis,
    model_ptr<Geometry> const& g,
    model_ptr<PointBufferNode> const& vertices,
    std::set<RecordIndexes::NodeKey> const& otherPointGeometries,
    Emit const& emit)
{
    auto const& geometry = axis.geometry_;
    if (g->geomType() != GeomType::Points || g->numPoints() != 1)
        return;
    if (g->borrowedModel() == geometry->borrowedModel() && g->addr() == geometry->addr()) {
        emit(0.);
        return;
    }
    if (g->addr().column() == PartitionFeatureLayer::ColumnId::GeometryViews) {
        // A vertex slice has identity even if another vertex has identical XYZ.
        auto slice = model_ptr<PointBufferNode>::make(g->owningModel(), g->addr());
        if (g->borrowedModel() == geometry->borrowedModel() &&
            slice->baseGeometryAddress() == vertices->baseGeometryAddress())
        {
            auto vertex = std::get<int64_t>(slice->at(0)->runtimeData()) -
                std::get<int64_t>(vertices->at(0)->runtimeData());
            if (vertex >= 0 && vertex < vertices->size())
                emit(double(vertex));
        }
    }
    else if (!otherPointGeometries.contains({g->borrowedModel(), g->addr().value_})) {
        // A detached absolute point (e.g. a house) does not request projection.
        for (auto vertex : axis.indexes->verticesAt(axis, g->pointAt(0)))
            emit(vertex);
    }
}

static std::optional<double> lineStation(
    Axis const& axis,
    Validity const& v,
    std::optional<uint32_t> firstNamedLine,
    PointSeries::Measure measure)
{
    auto p = v.offsetPoint();
    if (!p || axis.geometry_->geomType() != GeomType::Line ||
        !(v.geometryName() ? firstNamedLine == axis.ordinal_ : axis.fallbackGeometry()))
        return {};
    switch (v.geometryOffsetType()) {
    case Validity::BufferOffset:
        if (p->x >= 0 && p->x < axis.geometry_->numPoints())
            return std::trunc(p->x);  // Native buffer offsets address an original vertex.
        break;
    case Validity::MetricLengthOffset:
    case Validity::RelativeLengthOffset: {
        // Stored validity lengths are geographic metres, even when interpolation
        // between the resulting anchors uses the producer's planar measure.
        constexpr auto metres = PointSeries::Measure::GeographicMetres;
        auto length = axis.distanceAt(axis.last(), metres);
        auto distance = v.geometryOffsetType() == Validity::RelativeLengthOffset ?
            std::clamp(p->x, 0., 1.) * length :
            std::clamp(p->x, 0., length);
        return axis.vertexAt(distance, metres);
    }
    case Validity::GeoPosOffset:
        // Unlike SimpleGeometry, a geographic line offset explicitly requests projection.
        if (auto span = axis.coverage(v, measure, false))
            return span->first;
        break;
    default: break;
    }
    return {};
}

struct StationTargets
{
    std::optional<uint32_t> firstNamedLine;
    std::set<RecordIndexes::NodeKey> otherPoints;
};

static StationTargets stationTargets(Axis const& axis)
{
    auto name = axis.geometry_->name();
    StationTargets result;
    uint32_t ordinal = 0;
    axis.host_->geomOrNull()->forEachGeometry(
        [&axis, &ordinal, &name, &result](auto const& g)
        {
            if (!(ordinal % 128))
                axis.check();
            if (!result.firstNamedLine.has_value() && g->geomType() == GeomType::Line &&
                g->name() == name)
                result.firstNamedLine = ordinal;
            if (ordinal != axis.ordinal_ && g->geomType() == GeomType::Points)
                result.otherPoints.emplace(g->borrowedModel(), g->addr().value_);
            ++ordinal;
            return true;
        });
    return result;
}

void SeriesReader::forEachStoredStation(
    Index const& idx,
    std::function<void(uint32_t, double)> const& emit) const
{
    auto const& geometry = axis_->geometry_;
    if (idx.storedMarkerOrdinals.empty() || !geometry || !geometry->numPoints())
        return;

    // Native line offsets resolve the first named line or the default line, not
    // necessarily the pinned series geometry. A standalone point is not a line offset.
    auto targets = stationTargets(*axis_);
    auto name = geometry->name();
    auto vertices = model_ptr<PointBufferNode>::make(geometry->owningModel(), geometry->addr());
    auto stored = occurrence_->validityOrNull();
    for (uint32_t i = 0; i < idx.count; ++i) {
        if (!(i % 128))
            axis_->check();
        auto v = occurrence_->model().resolve<Validity>(*stored->at(idx.storedMarkerOrdinals[i]));
        auto referencedName = v->geometryName();
        if ((referencedName && referencedName != name) || v->direction() == Validity::None)
            continue;
        if (auto ref = v->featureId(); ref && !axis_->owns(*ref))
            continue;
        if (auto g = v->simpleGeometry()) {
            visitPointAnchor(
                *axis_,
                g,
                vertices,
                targets.otherPoints,
                [&emit, i](double vertex) { emit(i, vertex); });
            continue;
        }
        if (v->geometryDescriptionType() == Validity::AttrPointIndexValidity) {
            if (auto span = axis_->coverage(*v, decl_.measure_, true))
                emit(i, span->first);
            continue;
        }
        if (auto vertex = lineStation(*axis_, *v, targets.firstNamedLine, decl_.measure_))
            emit(i, *vertex);
    }
}
}  // namespace mapget::shape
