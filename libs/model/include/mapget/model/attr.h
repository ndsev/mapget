#pragma once

#include <span>

#include "geometry.h"
#include "simfil/overlay.h"
#include "sourcedatareference.h"
#include "validity.h"

namespace mapget
{

class Geometry;
class Attribute;

/**
 * Derives temporary Validity objects from attribute records for filtering, inspection
 * and GeoJSON export. The view looks up the point-series declaration for this feature
 * type, attribute layer and attribute name in the feature-model schema. When the
 * declaration requests markers, it specifies which fields hold the positions and how
 * to locate them on the host geometry. The datasource stores each position once,
 * alongside its value.
 *
 * For example, a DrivePath's DRIVING_SPEED attribute can store one assignment range
 * and two speedPoints records. at(0) returns the stored range. at(1) and at(2) read
 * the records' percentages along the path and return point validities tagged
 * "drivepath-speed-point". markerSample(1, "normalSpeed") uses the same public index
 * to read the first record's speed. The stored range still determines where that speed
 * profile applies.
 *
 * Stored validities keep their indices. If the declaration uses TaggedValidity, the
 * positions already exist in the stored list and the view pairs matching entries with
 * records in order. With no marker declaration, the view exposes just the stored list
 * returned by Attribute::validityOrNull().
 */
class AttributeValidityView
{
public:
    /** Number of rows shown under this attribute's public `validity` field. */
    [[nodiscard]] uint32_t size() const;

    /**
     * Read the validity displayed at this zero-based row. To draw it, call
     * validity->computeGeometry(feature->geomOrNull()) with the host used to create the view.
     * An out-of-range index returns null. A record whose position cannot be placed on
     * this geometry can also return null while markerSamples(index) still has its reading.
     */
    [[nodiscard]] model_ptr<Validity> at(uint32_t index) const;

    /**
     * Read the source record for the selected public validity row. With one stored
     * range followed by two speed markers, markerSamples(0) is empty and
     * markerSamples(1) exposes the first record under normalSpeed[0]. Its contributors
     * carry the raw attribute-relative path and record ordinal. Named _sourceData lookup
     * returns any source references of the enclosing attribute. Coincident markers
     * keep separate rows, so use the index returned by the pick or inspection tree.
     */
    [[nodiscard]] simfil::ModelNode::Ptr markerSamples(uint32_t index) const;

    /** Read one declared field's candidate directly, e.g. markerSample(1, "normalSpeed").
     * A validity with no associated record, or an unknown field, returns null. */
    [[nodiscard]] simfil::ModelNode::Ptr markerSample(uint32_t index, std::string_view field) const;

    /** Attribute payload with one public validity list (a singleton is unwrapped). */
    [[nodiscard]] simfil::ModelNode::Ptr node() const { return node_; }

    /** Bind $validityIndex and the selected row's $samples for an attribute filter.
     * When size() is zero, index 0 gives the filter one row with $hasValidity false. */
    [[nodiscard]] model_ptr<simfil::OverlayNode>
    queryContext(uint32_t attributeIndex, uint32_t validityIndex) const;

private:
    friend class Attribute;
    struct State;
    AttributeValidityView() = default;
    [[nodiscard]] simfil::ModelNode::Ptr publicNode() const;
    [[nodiscard]] PartitionFeatureLayer const& model() const;
    simfil::ModelNode::Ptr node_;
    simfil::ModelNode::Ptr host_;
    model_ptr<MultiValidity> stored_;
    simfil::StringId layerKey_;
    simfil::StringId nameKey_;
    std::string unknownLayer_;
    std::shared_ptr<State> state_;
};

/**
 * Represents a named feature attribute which belongs to an AttributeLayer.
 * It may reference several Validity objects and carry source-data references
 * in addition to arbitrary producer-defined payload fields.
 */
class Attribute : public simfil::ProceduralObject<2, Attribute, PartitionFeatureLayer>
{
    friend class PartitionFeatureLayer;

public:
    /**
     * Stored assignments and supplemental annotations only. validity() creates storage on demand;
     * validityOrNull() inspects without allocation. Supplied validities must
     * belong to the same model pool. Use validityView() for public markers.
     */
    [[nodiscard]] model_ptr<MultiValidity> validity();
    [[nodiscard]] model_ptr<MultiValidity> validityOrNull() const;
    void setValidity(const model_ptr<MultiValidity>& validities) const;

    /** Append value annotations without mutating another attribute's shared assignment.
     * Returns the first added ordinal. Bind property references after this call. */
    uint32_t appendTaggedValidities(std::span<model_ptr<Validity> const> annotations);

    /**
     * Use this to enumerate the validities seen by attribute filters, inspection and
     * feature GeoJSON. Pass the feature and attribute-layer name from the attachment
     * being visited. The host supplies the geometry and can select a branch of a
     * shared payload. Reading the view leaves the tile's stored validity list intact.
     * To read an interpolated value at a geometry vertex, start with Feature::shapePoints().
     */
    [[nodiscard]] AttributeValidityView
    validityView(model_ptr<Feature> const& feature, std::string_view layerName) const;

    /** Optional source disambiguators on this occurrence. Omit both for uniquely
     * resolvable declarations. Restricted feature clones carry these as model fields. */
    void setPointSeriesBranch(uint32_t referencedBranch);
    void setPointSeriesGeometry(uint32_t geometryOrdinal);
    void setPointSeriesContinuation(uint32_t recordIndex, std::string_view canonicalFeatureId);
    [[nodiscard]] std::optional<std::string> pointSeriesContinuation(uint32_t recordIndex) const;
    [[nodiscard]] std::optional<uint32_t> pointSeriesBranch() const;
    [[nodiscard]] std::optional<uint32_t> pointSeriesGeometry() const;

    /**
     * Read-only attribute name accessor.
     */
    [[nodiscard]] std::string_view name() const;

    /**
     * Compatibility access to validityView(feature, layerName).queryContext(...).
     * The public count is derived from that occurrence, not the supplied legacy count.
     */
    [[nodiscard]] model_ptr<simfil::OverlayNode> queryContext(
        model_ptr<Feature> const& feature,
        std::string_view layerName,
        uint32_t attributeIndex,
        uint32_t validityIndex,
        uint32_t validityCount) const;

    /**
     * Iterate over the attribute's extra fields. The passed lambda must return
     * true to continue iterating, or false to abort iteration.
     * @return True if all fields were visited, false if the callback ever returned false.
     */
    bool forEachField(std::function<bool(std::string_view const& k, simfil::ModelNode::Ptr const& val)> const& cb) const;

    /**
     * Source data related accessors.
     */
    [[nodiscard]] model_ptr<SourceDataReferenceCollection> sourceDataReferences() const;
    void setSourceDataReferences(simfil::ModelNode::Ptr const& node);

protected:

    /** Actual per-attribute data that is stored in the model's attributes-column. */
    struct Data {
        MODEL_COLUMN_TYPE(16);

        simfil::ModelNodeAddress validities_;
        simfil::ArrayIndex fields_ = simfil::InvalidArrayIndex;
        simfil::StringId name_ = 0;
        simfil::ModelNodeAddress sourceDataRefs_;
    };

public:
    explicit Attribute(simfil::detail::mp_key key)
        : simfil::ProceduralObject<2, Attribute, PartitionFeatureLayer>(key)
    {
    }
    Attribute(
        Data* data,
        simfil::ModelConstPtr l,
        simfil::ModelNodeAddress a,
        simfil::detail::mp_key key);

    Attribute() = delete;

    /**
     * Pointer to the actual data stored for the attribute.
     */
protected:
    Data* data_ = nullptr;
};

}
