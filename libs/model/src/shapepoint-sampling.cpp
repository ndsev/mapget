#include "attrpoint.h"
#include "featurelayer.h"
#include "mapschema.h"
#include "pointseries-numeric.h"
#include "shapepoint-series.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

namespace mapget::shape
{
using Node = simfil::ModelNode::Ptr;
simfil::SchemaType
SeriesReader::valueType(Index const& idx, uint32_t ordinal, PointSeries::Field const& field) const
{
    // A scalar usually inherits its type from the parent; detached raw leaves
    // therefore cannot answer the unit/sentinel question by themselves.
    auto type = occurrence_->schemaType();
    auto descend = [](simfil::SchemaType parent, PointSeries::Path const& path)
    {
        for (auto const& key : path) {
            if (!parent)
                break;
            parent = parent.field(key).type();
        }
        return parent;
    };
    if (!type) {
        auto layers =
            schema_->mapSchema()->schemaType(schema_->attributeLayerMapSchema(decl_.featureType_));
        type = layers.field(decl_.attributeLayer_).type().field(decl_.attribute_).type();
    }
    if (idx.referenced) {
        type = descend(descend(type, decl_.branches_).itemType(), decl_.branchRecords_);
    }
    else
        type = descend(type, decl_.records_);
    if (auto explicitContainer = idx.records->schemaType())
        type = explicitContainer;
    if (decl_.parallel_)
        return descend(type, field.path_).itemType();
    auto record = idx.records->at(ordinal);
    auto element = record ? record->schemaType() : simfil::SchemaType{};
    return descend(element ? element : type.itemType(), field.path_);
}

static std::string specialStatus(simfil::SchemaType const& type, point_schema::Bound const& code)
{
    std::string status;
    type.forEachNamedValue(
        [&status, &code](auto const& named)
        {
            if (named.role != simfil::SchemaType::NamedValue::Role::Special)
                return;
            auto matches = [&code]<class T>(T const& namedCode)
            {
                if constexpr (std::is_arithmetic_v<T> && !std::is_same_v<T, bool>)
                    return !point_schema::less(code, namedCode) &&
                        !point_schema::less(namedCode, code);
                return false;
            };
            if (named.rawValue ?
                    std::visit(matches, *named.rawValue) :
                    std::visit(matches, named.value))
                status = named.name;
        });
    return status;
}

void SeriesReader::decodePhysical(Sample& s, Node const& raw, simfil::SchemaType const& type)
{
    auto domain = type ? type.numericDomain() : std::nullopt;
    if (domain && s.unit.empty())
        s.unit = domain->unit;
    auto physical = number(raw);
    auto encoded = integer(raw);
    point_schema::Bound code = encoded ?
        point_schema::Bound(*encoded) :
        point_schema::Bound(physical.value_or(0.));
    // A named ordinary constant is still a measurement. A sentinel is not.
    if (type && physical) {
        s.status = specialStatus(type, code);
        if (!s.status.empty())
            return;
    }
    if (domain && physical) {
        auto const& ordinary = domain->ordinaryRanges;
        if (!ordinary.empty() &&
            std::ranges::none_of(
                ordinary,
                [&code](auto const& range) {
                    return !point_schema::less(code, range.min) &&
                        !point_schema::less(range.max, code);
                }))
        {
            s.status = "outside ordinary range";
            return;
        }
        if (domain->scale != 1. || domain->offset != 0.) {
            auto decoded = *physical * domain->scale + domain->offset;
            if (!std::isfinite(decoded))
                throw PointQueryError("Non-finite physical measurement.");
            s.value = Context::scalar(decoded);
            return;
        }
    }
    s.value = raw;
    return;
}

SeriesReader::Sample SeriesReader::decode(
    uint32_t ordinal,
    PointSeries::Field const& field,
    RecordIndexes::Alternative const& alt) const
{
    Sample s;
    s.alternative = alt;
    s.unit = field.unit_;
    s.contributors.emplace_back(ordinal, 1.);
    select();
    if (index_.referenced && std::holds_alternative<std::monostate>(s.alternative))
        s.alternative = alternativeKey(read(axis_->host_, decl_.hostTarget_));
    auto raw = member(index_, ordinal, field.path_);
    if (!raw || raw->type() == ValueType::Null || raw->type() == ValueType::Undef)
        return s;
    // Even an explicit portable codec can inherit the unit of its typed source.
    auto type = valueType(index_, ordinal, field);
    if (field.codec_.empty()) {
        decodePhysical(s, raw, type);
        return s;
    }
    if (auto domain = type ? type.numericDomain() : std::nullopt; domain && s.unit.empty())
        s.unit = domain->unit;
    auto codec = schema_->pointCodec(field.codec_);
    if (!codec)
        throw PointQueryError("Unknown point-series codec " + field.codec_);
    if (auto code = integer(raw)) {
        // Schema finalization sorts and validates exception keys.
        auto it =
            std::ranges::lower_bound(codec->codes_, *code, {}, &PointSeries::Codec::Code::raw_);
        if (it != codec->codes_.end() && it->raw_ == *code) {
            if (it->value_)
                s.value = Context::scalar(*it->value_);
            s.status = it->status_;
            s.lower = it->lower_;
            s.upper = it->upper_;
            return s;
        }
    }
    if (codec->tableOnly_) {
        s.status = "unmapped";
        return s;
    }
    if (auto v = number(raw)) {
        auto decoded = *v * codec->scale_ + codec->offset_;
        if (!std::isfinite(decoded))
            throw PointQueryError("Point-series codec produced a non-finite value.");
        s.value = Context::scalar(decoded);
    }
    else
        throw PointQueryError("Affine point codec requires a numeric source value.");
    return s;
}

/** Map an original vertex to its station in the sequence with inserted attribute points. */
static double logicalIndexOfVertex(AttrPointSequence const& seq, uint32_t original)
{
    auto inserted = seq.attrPoints();
    // Insertion i precedes original vertex (logicalIndex[i] - i).
    uint32_t lo = 0;
    uint32_t hi = seq.attrPointCount();
    while (lo < hi) {
        auto mid = std::midpoint(lo, hi);
        if (inserted->attrPointAt(mid)->index() - mid <= original)
            lo = mid + 1;
        else
            hi = mid;
    }
    return double(original) + lo;
}

double SeriesReader::axisValue(double vertex, Kind kind) const
{
    if (kind == Kind::LogicalIndex) {
        auto const& seq = *sequence();
        auto i = static_cast<uint32_t>(vertex);
        auto a = logicalIndexOfVertex(seq, i);
        return vertex == i ? a : std::lerp(a, logicalIndexOfVertex(seq, i + 1), vertex - i);
    }
    if (kind == Kind::VertexMeasure) {
        auto const& values = measures();
        auto i = static_cast<size_t>(vertex);
        return i + 1 >= values.size() ?
            values.at(i) :
            std::lerp(values[i], values[i + 1], vertex - double(i));
    }
    if (kind == Kind::Fraction) {
        auto total = axis_->distanceAt(axis_->last(), decl_.measure_);
        if (total == 0)
            return std::numeric_limits<double>::quiet_NaN();
        return axis_->distanceAt(vertex, decl_.measure_) / total;
    }
    if (kind == Kind::Distance)
        return axis_->distanceAt(vertex, PointSeries::Measure::GeographicMetres);
    return vertex;
}

std::array<double, 3> SeriesReader::taggedDistances(
    Index const& idx,
    Record const& left,
    uint32_t vertex,
    Record const& right) const
{
    auto stored = occurrence_->validityOrNull();
    auto logical = [&](Record const& r)
    {
        auto node = stored->at(idx.storedMarkerOrdinals[r.ordinal]);
        return occurrence_->model().resolve<Validity>(*node)->attrPointIndex();
    };
    auto a = logical(left);
    auto b = logical(right);
    auto measure = decl_.measure_;
    if (!a && !b)
        return {
            axis_->distanceAt(left.station, measure),
            axis_->distanceAt(vertex, measure),
            axis_->distanceAt(right.station, measure)};
    auto seq = a ? a->sequence() : b->sequence();
    if (a && b && seq->addr() != b->sequence()->addr())
        throw PointQueryError("Tagged interpolation anchors refer to different logical sequences.");
    // logicalVertex orders insertions between original vertices; that ordering is
    // not a physical distance. Measure on the sequence containing the authored point.
    auto original = [&](double station)
    {
        auto i = static_cast<uint32_t>(station);
        auto d = axis_->logicalDistanceAt(*seq, logicalIndexOfVertex(*seq, i), measure);
        return station == i ?
            d :
            std::lerp(
                d,
                axis_->logicalDistanceAt(*seq, logicalIndexOfVertex(*seq, i + 1), measure),
                station - i);
    };
    return {
        a ? axis_->logicalDistanceAt(*seq, a->index(), measure) : original(left.station),
        original(vertex),
        b ? axis_->logicalDistanceAt(*seq, b->index(), measure) : original(right.station)};
}

/** Samples one field at one vertex; the immutable record index is shared across vertices.
 * Coverage has already admitted the vertex. It supplies the origin for assignment-local records. */
class SeriesReader::VertexSampler
{
public:
    VertexSampler(
        SeriesReader const& reader,
        Index const& index,
        uint32_t vertex,
        PointSeries::Field const& field,
        std::span<Axis::Span const> coverage)
        : reader_(reader),
          index_(index),
          vertex_(vertex),
          field_(field),
          coverage_(coverage),
          position_(reader.decl_.position_),
          kind_(position_.kind_ == Kind::Interval ? position_.intervalAxis_ : position_.kind_)
    {
    }

    std::vector<Sample> run()
    {
        auto station = queryStation();
        if (!station.has_value())
            return {};
        at_ = *station;
        if (kind_ == Kind::Dense && !index_.table) {
            if (at_ < 0 || at_ >= index_.count || std::trunc(at_) != at_)
                return {};
            return {reader_.decode(static_cast<uint32_t>(at_), field_, {})};
        }

        for (auto const& [alternative, continuation] : index_.table->alternatives) {
            poll();
            if (position_.kind_ == Kind::Interval)
                readIntervals(continuation, alternative);
            else
                readAnchors(continuation.ordered, alternative);
        }
        // A map of continuation keys is not source order. Ordinals are also pick identities.
        if (readings_.size() > 1)
            std::ranges::stable_sort(
                readings_,
                {},
                [](auto const& s) { return s.contributors.front().first; });
        return std::move(readings_);
    }

private:
    using Alternative = RecordIndexes::Alternative;
    using Records = std::vector<Record>;
    SeriesReader const& reader_;
    Index const& index_;
    uint32_t vertex_;
    PointSeries::Field const& field_;
    std::span<Axis::Span const> coverage_;
    PointSeries::Position const& position_;
    Kind kind_;
    double at_ = 0.;
    uint32_t visits_ = 0;
    std::vector<Sample> readings_;

    void poll()
    {
        if (!(visits_++ % 128))
            reader_.axis_->check();
    }

    std::optional<double> queryStation() const
    {
        auto at = reader_.axisValue(vertex_, kind_);
        if (!std::isfinite(at))
            return {};
        if (!position_.fromAssignmentStart_) {
            if (position_.reverse_)
                at = reader_.axisValue(0, kind_) + reader_.axisValue(reader_.axis_->last(), kind_) -
                    at;
            return at;
        }
        if (coverage_.size() != 1)
            throw PointQueryError("A local origin requires one unambiguous assignment.");
        auto start = reader_.axisValue(coverage_.front().first, kind_);
        auto end = reader_.axisValue(coverage_.front().second, kind_);
        at = position_.reverse_ ? end - at : at - start;
        if (kind_ == Kind::Fraction) {
            if (start == end)
                return {};
            at /= end - start;
        }
        return at;
    }

    int intervalSide(Record const& record, double bound, PointSeries::Path const& path) const
    {
        if (!Axis::near(at_, bound))
            return bound < at_ ? -1 : 1;
        if (record.fraction.denominator && (at_ == 0. || at_ == 1.)) {
            RecordIndexes::Fraction raw;
            (void)reader_.station(index_, record.ordinal, path, &raw);
            return raw.compare(at_);
        }
        return 0;
    }

    void
    readIntervals(RecordIndexes::Table::Continuation const& group, Alternative const& alternative)
    {
        auto first = std::ranges::partition_point(
            group.maxEnd,
            [this](double end) { return end < at_ && !Axis::near(end, at_); });
        for (size_t i = first - group.maxEnd.begin(); i < group.ordered.size(); ++i) {
            poll();
            auto const& record = group.ordered[i];
            if (record.station > at_ && !Axis::near(record.station, at_))
                break;
            auto lo = intervalSide(record, record.station, position_.field_);
            auto hi = intervalSide(record, record.end, position_.end_);
            if ((lo < 0 || (lo == 0 && position_.includeStart_)) &&
                (hi > 0 || (hi == 0 && position_.includeEnd_)))
                readings_.push_back(reader_.decode(record.ordinal, field_, alternative));
        }
    }

    int compare(Record const& record) const
    {
        if (record.fraction.denominator && Axis::near(record.station, at_))
            return record.fraction.compare(at_);
        if (record.station < at_)
            return -1;
        return record.station > at_ ? 1 : 0;
    }

    static bool sameAnchor(Record const& a, Record const& b)
    {
        return a.fraction.denominator ?
            a.fraction.compare(b.fraction) == 0 :
            a.station == b.station;
    }

    Records::const_iterator exactAnchor(Records const& records, Records::const_iterator right) const
    {
        if (right != records.end() && compare(*right) == 0)
            return right;
        if (kind_ != Kind::Distance && !(kind_ == Kind::Fraction && at_ > 0. && at_ < 1.))
            return records.end();
        // Snap a rounded distance to one nearby station, never merge two distinct encoded
        // fractions.
        bool before = right != records.begin() && Axis::near((right - 1)->station, at_);
        if (bool after = right != records.end() && Axis::near(right->station, at_); before == after)
            return records.end();
        return before ? right - 1 : right;
    }

    void readAnchors(Records const& records, Alternative const& alternative)
    {
        auto right = std::ranges::partition_point(
            records,
            [this](Record const& r) { return compare(r) < 0; });
        auto anchor = exactAnchor(records, right);
        if (anchor != records.end()) {
            // Rounding can select the last record of a long equal-anchor run. Jump to its
            // beginning without a second linear walk; emission below still polls per batch.
            auto first = std::partition_point(
                records.begin(),
                anchor,
                [anchor](Record const& r) { return !sameAnchor(r, *anchor); });
            for (auto r = first; r != records.end() && sameAnchor(*r, *anchor); ++r) {
                poll();
                readings_.push_back(reader_.decode(r->ordinal, field_, alternative));
            }
            return;
        }
        if (reader_.decl_.sampling_ != PointSeries::Sampling::Linear || right == records.begin() ||
            right == records.end())
            return;
        auto left = right - 1;
        if ((left != records.begin() && sameAnchor(*(left - 1), *left)) ||
            (right + 1 != records.end() && sameAnchor(*(right + 1), *right)))
            throw PointQueryError("Repeated interpolation anchor requires a continuation key.");
        interpolate(*left, *right, alternative);
    }

    bool usesVertexKeys() const
    {
        using enum PointSeries::Position::Kind;
        return kind_ == VertexIndex || kind_ == LogicalIndex || kind_ == TaggedValidity;
    }

    double distance(double station) const
    {
        if (!usesVertexKeys())
            return station;
        // An index identifies the anchor, not its weight: vertices need not be evenly spaced.
        if (position_.fromAssignmentStart_)
            station = position_.reverse_ ?
                reader_.axisValue(coverage_.front().second, kind_) - station :
                reader_.axisValue(coverage_.front().first, kind_) + station;
        else if (position_.reverse_)
            station = reader_.axisValue(0, kind_) +
                reader_.axisValue(reader_.axis_->last(), kind_) - station;
        if (kind_ == Kind::LogicalIndex)
            return reader_.axis_
                ->logicalDistanceAt(*reader_.sequence(), station, reader_.decl_.measure_);
        return reader_.axis_->distanceAt(station, reader_.decl_.measure_);
    }

    void interpolate(Record const& left, Record const& right, Alternative const& alternative)
    {
        auto a = reader_.decode(left.ordinal, field_, alternative);
        auto b = reader_.decode(right.ordinal, field_, alternative);
        auto va = number(a.value);
        auto vb = number(b.value);
        if (!va || !vb || !a.status.empty() || !b.status.empty())
            return;
        auto [start, at, end] = kind_ == Kind::TaggedValidity && index_.hasLogicalMarkers ?
            reader_.taggedDistances(index_, left, vertex_, right) :
            std::array{distance(left.station), distance(at_), distance(right.station)};
        if (start == end) {
            if (usesVertexKeys())
                return;  // Coincident geometry anchors have no distance over which to interpolate.
            throw PointQueryError(
                "Interpolation anchors are closer than the geometry-measure precision.");
        }
        auto t = (at - start) / (end - start);
        a.value = Context::scalar(std::lerp(*va, *vb, t));
        a.contributors = {{left.ordinal, 1 - t}, {right.ordinal, t}};
        readings_.push_back(std::move(a));
    }
};

std::vector<SeriesReader::Sample> SeriesReader::samples(
    uint32_t vertex,
    PointSeries::Field const& field,
    std::span<Axis::Span const> spans) const
{
    auto const& selected = index();
    if (!selected.count)
        return {};
    return VertexSampler(*this, selected, vertex, field, spans).run();
}

Node SeriesReader::explain(Sample const& sample, PointSeries::Field const& field) const
{
    auto strings = axis_->host_->model().strings();
    Context::Fields fields;
    auto add = [&](std::string_view name, Node value)
    {
        fields.emplace_back(strings->get(name), [value] { return value; });
    };
    add("value", sample.value ? sample.value : Context::scalar(std::monostate{}));
    if (!sample.unit.empty())
        add("unit", Context::scalar(sample.unit));
    if (!sample.status.empty())
        add("status", Context::scalar(sample.status));
    if (sample.lower.has_value())
        add("lower", Context::scalar(*sample.lower));
    if (sample.upper.has_value())
        add("upper", Context::scalar(*sample.upper));
    std::visit(
        [&add]<class Key>(Key const& key)
        {
            if constexpr (!std::is_same_v<Key, std::monostate>)
                add("alternative", Context::scalar(key));
        },
        sample.alternative);
    if (decl_.occurrenceContinuations_ && sample.contributors.size() == 1) {
        if (auto id = occurrence_->pointSeriesContinuation(sample.contributors.front().first))
            add("continuation", Context::scalar(std::move(*id)));
    }
    std::vector<Node> contributors;
    for (auto [i, weight] : sample.contributors) {
        auto path = index_.path;
        if (!decl_.parallel_)
            path.emplace_back(i);
        for (auto const& p : field.path_)
            path.emplace_back(p);
        if (decl_.parallel_)
            path.emplace_back(i);
        std::vector<Node> parts;
        for (auto const& p : path) {
            if (auto key = std::get_if<std::string>(&p))
                parts.push_back(Context::scalar(*key));
            else
                parts.push_back(Context::scalar(int64_t(std::get<uint32_t>(p))));
        }
        auto raw = member(index_, i, field.path_);
        contributors.push_back(Context::object(
            strings,
            {{strings->get("recordIndex"),
              [i]
              {
                  return Context::scalar(int64_t(i));
              }},
             {strings->get("weight"),
              [weight]
              {
                  return Context::scalar(weight);
              }},
             {strings->get("raw"),
              [raw]
              {
                  return raw;
              }},
             {strings->get("path"),
              [pathNode = Context::array(strings, std::move(parts))]
              {
                  return pathNode;
              }}}));
    }
    add("contributors", Context::array(strings, std::move(contributors)));
    return Context::object(strings, std::move(fields));
}

uint32_t SeriesReader::markerCount() const
{
    if (decl_.position_.kind_ == Kind::TaggedValidity)
        return 0;
    select();
    return index_.count;
}

std::span<uint32_t const> SeriesReader::storedMarkerOrdinals() const
{
    if (decl_.position_.kind_ != Kind::TaggedValidity)
        return {};
    select();
    return index_.storedMarkerOrdinals;
}

std::optional<Axis::Span> SeriesReader::assignmentOrigin() const
{
    Axis::Span const whole{0, axis_->last()};
    if (!decl_.position_.fromAssignmentStart_)
        return whole;
    auto validities = occurrence_->validityOrNull();
    std::optional<Axis::Span> match;
    bool hasAssignment = validities && !validities->size();
    for (uint32_t j = 0; validities && j < validities->size(); ++j) {
        auto v = occurrence_->model().resolve<Validity>(*validities->at(j));
        if (v->tag())
            continue;
        hasAssignment = true;
        auto span = axis_->coverage(*v, decl_.assignmentMeasure_.value_or(decl_.measure_), true);
        if (!span)
            continue;
        if (match && *match != *span)
            throw PointQueryError("Marker has more than one assignment origin.");
        match = span;
    }
    if (match || hasAssignment || !decl_.omittedValidityCovers_)
        return match;
    return whole;
}

std::optional<double> SeriesReader::markerStation(uint32_t i) const
{
    if (decl_.position_.kind_ == Kind::TaggedValidity)
        return {};  // The stored validity is the marker; there is no offset to synthesize.
    select();
    if (i >= index_.count)
        return {};
    auto kind = decl_.position_.kind_;
    auto station = this->station(index_, i, decl_.position_.field_);
    if (decl_.position_.fromAssignmentStart_ || decl_.position_.reverse_) {
        auto origin = assignmentOrigin();
        if (!origin)
            return {};
        auto a = axisValue(origin->first, kind);
        auto b = axisValue(origin->second, kind);
        if (kind == Kind::Fraction && decl_.position_.fromAssignmentStart_)
            station *= b - a;
        if (decl_.position_.fromAssignmentStart_)
            station = decl_.position_.reverse_ ? b - station : a + station;
        else
            station = a + b - station;
    }
    return station;
}
std::optional<Point> SeriesReader::logicalMarkerPosition(uint32_t i) const
{
    if (decl_.position_.kind_ != Kind::LogicalIndex)
        return {};
    auto station = markerStation(i);
    if (!station || *station < 0 || *station >= sequence()->positionCount() ||
        std::trunc(*station) != *station)
        throw PointQueryError("A logical marker must identify a stored sequence position.");
    return sequence()->pointAt(static_cast<uint32_t>(*station));
}
std::optional<std::pair<Validity::GeometryOffsetType, double>>
SeriesReader::marker(uint32_t i) const
{
    auto at = markerStation(i);
    if (!at.has_value())
        return {};
    double station = *at;
    auto kind = decl_.position_.kind_;
    if (kind == Kind::LogicalIndex) {
        if (station < 0 || station >= sequence()->positionCount() || std::trunc(station) != station)
            throw PointQueryError("Logical marker index out of bounds.");
        return std::pair{
            Validity::BufferOffset,
            axis_->logicalVertex(*sequence(), static_cast<uint32_t>(station))};
    }
    if (kind == Kind::VertexMeasure) {
        auto const& axis = measures();
        if (axis.empty())
            return {};
        bool ascending = axis.front() <= axis.back();
        auto it = std::ranges::lower_bound(
            axis,
            station,
            [ascending](double a, double b) { return ascending ? a < b : a > b; });
        if (it == axis.end())
            return {};
        auto vertexIndex = static_cast<size_t>(it - axis.begin());
        if (*it == station)
            return std::pair{Validity::BufferOffset, double(vertexIndex)};
        if (!vertexIndex)
            return {};
        auto previous = vertexIndex - 1;
        auto vertex = double(previous) +
            (station - axis[previous]) / (axis[vertexIndex] - axis[previous]);
        auto length = axis_->distanceAt(axis_->last(), decl_.measure_);
        if (!length)
            return {};
        return std::pair{
            Validity::RelativeLengthOffset,
            axis_->distanceAt(vertex, decl_.measure_) / length};
    }
    if (kind == Kind::Fraction)
        return std::pair{Validity::RelativeLengthOffset, station};
    if (kind == Kind::Distance)
        return std::pair{Validity::MetricLengthOffset, station};
    return std::pair{Validity::BufferOffset, station};
}
Node SeriesReader::markerSample(uint32_t i, PointSeries::Field const& f) const
{
    select();
    if (i >= index_.count)
        return {};
    auto branch = decl_.alternative_.empty() ?
        RecordIndexes::Alternative{} :
        alternativeKey(member(index_, i, decl_.alternative_));
    return explain(decode(i, f, branch), f);
}
}  // namespace mapget::shape
