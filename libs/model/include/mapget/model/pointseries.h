#pragma once

#include "geometry-data.h"

#include <cstdint>
#include <functional>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <string>
#include <vector>

namespace mapget
{

/**
 * Register a PointSeries with LayerSchema::addPointSeries() to read a field of an
 * existing attribute at a vertex. The tile supplies the geometry, attribute records
 * and assignment validities. The layer schema supplies the instructions for reading them.
 *
 * For example, a DrivePath DRIVING_SPEED record contains both a speed and its position
 * along the path. records_ locates the speedPoints array on the attribute. Within each
 * record, position_ reads the encoded position and fields_ reads normalSpeed in km/h.
 * Sampling::Linear lets ShapePointView interpolate between those records at a covered
 * vertex. Giving the series a markerTag_ also lets an inspector select each record
 * at its own position through Attribute::validityView().
 *
 * Paths contain literal field names. An empty field path reads the element itself
 * (e.g. a dense array of scalars).
 */
struct PointSeries
{
    using Path = std::vector<std::string>;
    enum class Measure {
        Wgs84Planar2D,    ///< Sum segment lengths in longitude/latitude degrees.
        GeographicMetres  ///< Sum geographic segment lengths in metres.
    };
    enum class Sampling {
        Exact,  ///< All records at this vertex's station, or all intervals containing it.
        Linear  ///< Interpolate between two numeric readings on one continuation; no extrapolation.
    };

    struct Position
    {
        enum class Kind {
            Dense,         ///< One record per original vertex, in geometry order.
            VertexIndex,   ///< A record carries the index of its original geometry vertex.
            Fraction,      ///< Numerator divided by (2^bits - 1) along the declared measure.
            Distance,      ///< Distance along the geometry, converted to metres by distanceScale_.
            LogicalIndex,  ///< Index in an AttrPointSequence of original and inserted points.
            Interval,      ///< Start and end on intervalAxis_ with the declared inclusivity.
            VertexMeasure, ///< Station on the producer's monotone per-vertex measure array.
            TaggedValidity  ///< Match records to stored validities with markerTag_, in order.
        };
        Kind kind_ = Kind::Dense;
        Path field_;  ///< Index, fraction numerator, distance, or interval start in a record.
        Path bits_;   ///< For fractions, supply either a per-record width here ...
        Path bitsFromAttribute_;  ///< ... or a common width read from the attribute occurrence.
        Path end_;  ///< End of an interval, expressed on the same axis as field_.
        Kind intervalAxis_ =
            Kind::VertexIndex;  ///< Unit/encoding of both endpoints of an interval.
        bool includeStart_ = true;
        bool includeEnd_ = true;
        bool fromAssignmentStart_ = false;  ///< Use the single covering assignment as the origin.
        bool reverse_ =
            false;  ///< Count back from the geometry end (or the selected assignment end).
        double distanceScale_ = 1.;  ///< Source distance unit to metres.
        Path vertexMeasures_;  ///< For VertexMeasure: occurrence-relative, one scalar per original
                               ///< vertex.
    };

    struct Field
    {
        std::string name_;  ///< Public field on a point occurrence and under its $samples object.
        Path path_;         ///< Raw path relative to a record (or column relative to records_).
        std::string unit_;  ///< Display unit of the result; if empty, inherit the raw numeric
                            ///< domain's unit.
        std::string codec_;  ///< Layer codec name. If absent, use raw values and declared numeric
                             ///< semantics.
    };

    struct Codec
    {
        struct Code
        {
            int64_t raw_ = 0;  ///< Integral code, matched before applying the affine conversion.
            std::optional<double> value_;  ///< Physical reading if the code denotes one.
            std::string status_;  ///< E.g. a reserved code can have a status and no numeric value.
            std::optional<double> lower_;  ///< Optional reported bound, not a clamp on the value.
            std::optional<double> upper_;
        };
        double scale_ = 1.;  ///< For an unlisted numeric code: physical = raw * scale + offset.
        double offset_ = 0.;
        bool tableOnly_ =
            false;  ///< Unlisted codes have no physical value, rather than affine fallback.
        std::vector<Code> codes_;  ///< Exact values or exceptional/reserved codes.
    };

    // The feature type and both names from bindAttribute() select the attachment.
    // Two uses of the same payload type can refer to different geometries.
    std::string featureType_;
    std::string attributeLayer_;
    std::string attribute_;
    std::optional<std::string> geometryName_;  ///< Constrain by name as well as type; ambiguous
                                               ///< hosts need an explicit selection.
    GeomType geometryType_ = GeomType::Line;
    /** Whether the whole selected geometry is covered when no assignment was supplied.
     * An explicit empty validity list covers zero vertices. Tagged value locations can
     * coexist with an omitted assignment and contribute no coverage of their own. */
    bool omittedValidityCovers_ = false;
    Measure measure_ =
        Measure::GeographicMetres;  ///< Along-path measure used for positions and interpolation.
    std::optional<Measure>
        assignmentMeasure_;  ///< Override if relative assignment spans use a different measure.
    Path records_;  ///< From the attribute occurrence to the record array or parallel-column
                    ///< container.
    bool parallel_ = false;
    Position position_;
    Sampling sampling_ = Sampling::Exact;
    std::vector<Field> fields_;
    /** Where to find a record's position when showing it in the attribute's validity list.
     * With TaggedValidity, record N uses the Nth stored validity bearing this tag.
     * With positions in the records, the view gives each derived validity this tag.
     * Leave the tag empty for record positions that only need vertex sampling. */
    std::string markerTag_;

    // A shared payload can also contain per-target profiles. Read branches_ on the
    // attribute and compare each branchTarget_ with hostTarget_ on the attached feature.
    // A match supplies branchRecords_. With no match, read the primary records_.
    // For repeated target IDs the producer can select the branch with setPointSeriesBranch().
    Path branches_;       ///< Attribute-relative path to the array of alternate profiles.
    Path branchTarget_;   ///< Branch-relative path to its target identity.
    Path branchRecords_;  ///< Branch-relative replacement for records_.
    Path hostTarget_;     ///< Feature-relative path to the identity to match.
    bool occurrenceContinuations_ =
        false;          ///< Allow an occurrence to identify the connected feature for a raw record.
    Path alternative_;  ///< Optional record key (integer or string); never interpolate across keys.

    /** Project one declaration in the layer interchange vocabulary, without its codec tables.
     * An optional budget callback charges work and prospective bytes before copying members. */
    [[nodiscard]] nlohmann::json toJson(std::function<void(size_t)> const& reserve = {}) const;
};

}  // namespace mapget
