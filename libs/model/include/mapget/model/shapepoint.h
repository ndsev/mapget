#pragma once

#include "point.h"
#include "simfil/model/nodes.h"

#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>

namespace mapget
{
class Feature;
class Geometry;
class ShapePointView;
/** Identifies one displayed reading within the picked feature, geometry and original
 * vertex of a source snapshot. attributeIndex_ selects the feature's original
 * occurrence. candidateIndex_ counts readings of fieldName_ on that occurrence
 * before entry filtering. Follow contributors to the underlying raw records. */
struct ShapePointSampleLocator
{
    uint32_t attributeIndex_ = 0;
    std::string fieldName_;
    uint32_t candidateIndex_ = 0;
    bool operator==(ShapePointSampleLocator const&) const = default;
};

class PointQueryError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;

    /** SIMFIL delivers values through noexcept callbacks. Guard one expression (including
     * materialization), then rethrow at its normal error boundary instead of unwinding a
     * callback. Without a Capture, a direct inspection read throws at the failing field. */
    class Capture
    {
    public:
        Capture() noexcept;
        ~Capture();
        Capture(Capture const&) = delete;
        Capture& operator=(Capture const&) = delete;
        void rethrowIfFailed() const;
        /** Called only from a catch (PointQueryError const&) at a lazy model read. */
        static bool recordCurrent() noexcept;

    private:
        static thread_local Capture* active_;
        Capture* previous_;
        std::exception_ptr error_;
    };
};

/** The original vertices of **one** geometry of a feature. Obtain the range once with
 * Feature::shapePoints(geometryOrdinal), then use at(i) for each desired vertex.
 * All views from this range share its snapshot, cancellation callback and lazy indexes;
 * creating a new range starts a separate scan. Opening a range does not decode attributes. */
class ShapePointRange
{
public:
    /** Counts accumulated by all views of this range. Read before and after a query
     * to see which record indexes or distance tables it needed to build. */
    struct Work
    {
        uint64_t inventories;
        uint64_t recordIndexes;
        uint64_t recordsIndexed;
        uint64_t distanceTables;
    };
    [[nodiscard]] Work work() const;
    [[nodiscard]] uint32_t size() const;
    [[nodiscard]] simfil::model_ptr<Geometry> geometry() const;
    /** Constant-time lookup by original vertex index; out of bounds returns no view. */
    [[nodiscard]] std::optional<ShapePointView> at(uint32_t pointIndex) const;

private:
    friend class Feature;
    friend class ShapePointView;
    struct State;
    ShapePointRange(
        simfil::model_ptr<Feature> host,
        uint32_t ordinal,
        std::function<bool()> cancelled);
    std::shared_ptr<State> state_;
};

/** One indexed vertex in a ShapePointRange. A view keeps its range state alive:
 * it may outlive the range and does not copy the geometry or build a second index.
 * The query root and its children also retain the input snapshot independently. */
class ShapePointView
{
public:
    struct Sample
    {
        ShapePointSampleLocator locator_;
        simfil::ModelNode::Ptr occurrence_;
        simfil::ModelNode::Ptr candidate_;
        simfil::ModelNode::Ptr context_;  ///< Empty when forEachSample skips query contexts.
    };
    using SampleCallback = std::function<bool(Sample const&)>;
    using FieldSelector =
        std::function<bool(std::string_view layer, std::string_view name, std::string_view field)>;
    using SampleError = std::function<void(
        std::string_view layer,
        std::string_view name,
        std::string_view field,
        PointQueryError const&)>;

    /**
     * Visit each reading of the declared fields whose attribute covers this vertex. On a
     * DrivePath with endpoint speeds of 80 and 60 km/h, linear sampling at a covered
     * midpoint gives one normalSpeed candidate of 70 with two raw contributors. Repeated
     * exact readings give separate candidates, even when their values are equal.
     *
     * An empty selector visits every declared field. Selection preserves candidate
     * ordinals for picking. Inspection passes withQueryContext=false and reads candidate_
     * directly. A style can evaluate expressions against context_ with $sample bound.
     * Returning false or cancelling the range stops traversal. Supply onError to report a
     * PointQueryError for the affected binding or field and continue with other readings.
     */
    bool forEachSample(
        SampleCallback const&,
        FieldSelector const& = {},
        SampleError const& = {},
        bool withQueryContext = true) const;
    [[nodiscard]] Point position() const;
    [[nodiscard]] uint32_t pointIndex() const { return index_; }
    [[nodiscard]] simfil::ModelNode::Ptr queryContext() const;

private:
    simfil::ModelNode::Ptr pointContext(
        simfil::SchemaType const&,
        std::function<simfil::ModelNode::Ptr(simfil::StringId)> extra = {}) const;
    friend class ShapePointRange;
    ShapePointView(std::shared_ptr<ShapePointRange::State> state, uint32_t index)
        : state_(std::move(state)), index_(index)
    {
    }
    std::shared_ptr<ShapePointRange::State> state_;
    uint32_t index_;
};
}  // namespace mapget
