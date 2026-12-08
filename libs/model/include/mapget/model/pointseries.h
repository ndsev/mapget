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
    enum class Measure { Wgs84Planar2D, GeographicMetres };
    enum class Sampling { Exact, Linear };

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
        Path bits_;   ///< Fraction width in the record; alternatively read bitsFromAttribute_.
        Path bitsFromAttribute_;
        Path end_;  ///< End of an interval, expressed on the same axis as field_.
        Kind intervalAxis_ = Kind::VertexIndex;
        bool includeStart_ = true;
        bool includeEnd_ = true;
        bool fromAssignmentStart_ = false;
        bool reverse_ = false;
        double distanceScale_ = 1.;  ///< Source distance unit to metres.
        Path vertexMeasures_;  ///< For VertexMeasure: occurrence-relative, one scalar per original
                               ///< vertex.
    };

    struct Field
    {
        std::string name_;  ///< Public contextual name.
        Path path_;         ///< Raw path relative to a record (or column relative to records_).
        std::string unit_;
        std::string codec_;  ///< Unset means identity; otherwise a registered portable codec.
    };

    struct Codec
    {
        struct Code
        {
            int64_t raw_ = 0;
            std::optional<double> value_;
            std::string status_;
            std::optional<double> lower_, upper_;
        };
        double scale_ = 1., offset_ = 0.;
        bool tableOnly_ =
            false;  ///< Unlisted codes have no physical value, rather than affine fallback.
        std::vector<Code> codes_;  ///< Exact values or exceptional/reserved codes.
    };

    // The feature type and both names from bindAttribute() select the attachment.
    // Two uses of the same payload type can refer to different geometries.
    std::string featureType_, attributeLayer_, attribute_;
    std::optional<std::string> geometryName_;  ///< Unset requires one geometry of geometryType_.
    GeomType geometryType_ = GeomType::Line;
    /** Whether the whole selected geometry is covered when no assignment was supplied.
     * An explicit empty validity list covers zero vertices. Tagged value locations can
     * coexist with an omitted assignment and contribute no coverage of their own. */
    bool omittedValidityCovers_ = false;
    Measure measure_ = Measure::GeographicMetres;
    std::optional<Measure> assignmentMeasure_;  ///< Defaults to the anchor measure.
    Path records_;  ///< Array of records, or object of equal-length columns when parallel_ is set.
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
    Path branches_, branchTarget_, branchRecords_, hostTarget_;
    bool occurrenceContinuations_ =
        false;          ///< Allow source-authored, attachment-local record identities.
    Path alternative_;  ///< Optional continuation or direction key on each record.

    /** Project one declaration in the layer interchange vocabulary, without its codec tables.
     * An optional budget callback charges work and prospective bytes before copying members. */
    [[nodiscard]] nlohmann::json toJson(std::function<void(size_t)> const& reserve = {}) const;
};

}  // namespace mapget
