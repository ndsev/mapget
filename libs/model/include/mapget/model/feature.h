#pragma once

#include "simfil/model/nodes.h"

#include "attr.h"
#include "attrlayer.h"
#include "featureid.h"
#include "tileid.h"
#include "shapepoint.h"
#include "relation.h"
#include "geometry.h"
#include "merged-array-view.h"

#include "tl/expected.hpp"
#include "sfl/small_vector.hpp"
#include "nlohmann/json.hpp"
#include <utility>
#include <cstdint>
#include <vector>

namespace mapget
{

/** Simfil array view of a feature's relation storage, retaining the owning layer. */
class RelationArrayView : public MergedArrayView<RelationArrayView, simfil::ModelNode>
{
public:
    explicit RelationArrayView(simfil::detail::mp_key key)
        : MergedArrayView<RelationArrayView, simfil::ModelNode>(key)
    {
    }

    RelationArrayView(
        simfil::ModelConstPtr pool,
        simfil::ModelNodeAddress address,
        simfil::detail::mp_key key)
        : MergedArrayView<RelationArrayView, simfil::ModelNode>(std::move(pool), address, key)
    {
    }

    RelationArrayView() = delete;

private:
    [[nodiscard]] ExtensionPtr mergedExtension() const override;
    [[nodiscard]] uint32_t localMergedSize() const override;
    [[nodiscard]] simfil::ModelNode::Ptr localMergedAt(int64_t i) const override;
    bool localMergedIterate(simfil::ModelNode::IterCallback const& cb) const override;
};

/**
 * View onto a feature which belongs to a PartitionFeatureLayer.
 * You can create a feature through the PartitionFeatureLayer::newFeature function.
 * A Feature object maps to a GeoJSON feature object in the following way:
 *
 *   {
 *     type: "Feature",  # Mandatory for GeoJSON compliance
 *     id: "<type-id>.<part-value-0>...<part-value-n>",
 *     typeId: "<type-id>",
 *     <part-name-n>: <part-value-n>, ...
 *     geometry: <geojson-geometry>,
 *     properties: {  # `attributes` is accepted as a read/import alias.
 *       layer: {
 *         <attr-layer-name>: {
 *           <attr-name>: {
 *             <attr-fields> ...,
 *             direction: <attr-direction>,
 *             validity: <attr-validity-geometry>
 *           }
 *         }, ...
 *       },
 *       <non-layer-attr-name>: <non-layer-attr-value>, ...
 *     },
 *     relations: [
 *       {
 *         name: <relation-name>,
 *         target: <target-feature-id>,
 *         targetValidity: <geometry>,
 *         sourceValidity: <geometry>
 *       },
 *       ...
 *     ]
 *   }
 */
class Feature : public simfil::MandatoryDerivedModelNodeBase<PartitionFeatureLayer>
{
    friend class bitsery::Access;
    friend class PartitionFeatureLayer;
    friend class BoundFeature;
    friend class RelationArrayView;
    friend class GeometryCollection;
    friend class GeometryArrayView;
    friend class AttributeLayerList;

public:
    struct MergedBasicAttributesView;

    /** Get the name of this feature's type. */
    [[nodiscard]] std::string_view typeId() const;

    /** Get this feature's ID. */
    [[nodiscard]] model_ptr<FeatureId> id() const;

    /**
     * Get this feature's GeometryCollection. The non-const version adds a
     * GeometryCollection if the feature does not have one yet.
     */
    model_ptr<GeometryCollection> geom();
    [[nodiscard]] model_ptr<GeometryCollection> geomOrNull() const;

    /** Open the original vertices of one published geometry. Reuse the range when reading
     * several vertices so they share the attribute and distance indexes. A picked vertex
     * is addressed by range.at(pointIndex), even if a filter emitted only that vertex.
     * Invalid geometry ordinals yield an empty range. Cancellation is local to this query. */
    [[nodiscard]] ShapePointRange shapePoints(
        uint32_t geometryOrdinal, std::function<bool()> cancelled = {}) const;

    /** Copy the first stored geometry, or return an empty value when none is attached. */
    [[nodiscard]] SelfContainedGeometry firstGeometry() const;

    /** Compatibility spelling for firstGeometry(); presentation chooses among alternatives. */
    [[nodiscard]] SelfContainedGeometry preferredGeometry() const;

    /**
     * Get this feature's Attribute layers. The non-const version adds a
     * AttributeLayerList if the feature does not have one yet.
     */
    model_ptr<AttributeLayerList> attributeLayers();
    [[nodiscard]] model_ptr<AttributeLayerList> attributeLayersOrNull() const;

    /**
     * Get this feature's un-layered attributes. The non-const version adds a
     * generic attribute storage if the feature does not have one yet.
     */
    model_ptr<Object> attributes();
    [[nodiscard]] model_ptr<Object> attributesOrNull() const;
    [[nodiscard]] model_ptr<MergedBasicAttributesView> mergedAttributesOrNull() const;

    /** Bind a concrete root admitted by this feature type before populating its containers. */
    void setSchema(simfil::TypeId schemaId);

    /** Add a point to the feature. */
    void addPoint(Point const& p);

    /** Attach an existing geometry from this same layer; null is a no-op.
     * The stored address is shared, not cloned. A second geometry materializes
     * a collection while preserving the first geometry's address.
     */
    void addGeometry(model_ptr<Geometry> const& geom);

    /** Add multiple points to the feature. */
    void addPoints(std::vector<Point> const& points);

    /** Add a line to the feature. */
    void addLine(std::vector<Point> const& points);

    /** Add a mesh to the feature. Points must be a multiple of 3. */
    void addMesh(std::vector<Point> const& points);

    /** Add a polygon to the feature. Will be auto-closed. Must not have holes. */
    void addPoly(std::vector<Point> const& points);

    /**
     * Evaluate a filter expression on this feature, get the first (or Null) result.
     */
    tl::expected<simfil::Value, simfil::Error>
    evaluate(std::string_view const& expression);

    /**
     * Evaluate a filter expression on this feature, get all (or no) results.
     */
    tl::expected<std::vector<simfil::Value>, simfil::Error>
    evaluateAll(std::string_view const& expression);

    /**
     * Convert the Feature to (Geo-) JSON.
     */
    nlohmann::json toJson() const override;

    /**
     * Expose access to underlying PartitionFeatureLayer.
     */
    using simfil::MandatoryDerivedModelNodeBase<PartitionFeatureLayer>::model;

    /**
     * Create a new named relation and immediately insert it into the feature.
     * Variants:
     * (1) Creates a new feature id for the target, based on the given ID parts.
     * (2) Use an existing feature id for the target.
     * (3) Use an existing relation.
     * Existing relations must be nonnull canonical nodes from this same layer.
     * Insertion assigns the feature-local relation ordinal used by JSON references.
     */
    model_ptr<Relation> addRelation(std::string_view const& name, std::string_view const& targetType,
        KeyValueViewPairs const& targetIdParts);
    model_ptr<Relation> addRelation(std::string_view const& name, model_ptr<FeatureId> const& target);
    model_ptr<Relation> addRelation(model_ptr<Relation> relation);

    /**
     * Visit all added relations. Return false from the callback to abort.
     * Returns false if aborted, true otherwise.
     */
    bool forEachRelation(std::function<bool(model_ptr<Relation> const&)> const& callback) const;

    /** Get all relations with the matching name. Nullopt will be returned instead of an empty vector. */
    [[nodiscard]] std::optional<std::vector<model_ptr<Relation>>> filterRelations(std::string_view const& name) const;

    /** Get the number of added relations. */
    [[nodiscard]] uint32_t numRelations() const;

    /** Get a relation at a specific index. */
    [[nodiscard]] model_ptr<Relation> getRelation(uint32_t index) const;

    /**
     * Source-data references retained by address in this layer. The setter requires
     * a nonnull reference collection from the same layer; it does not clone data.
     */
    [[nodiscard]] model_ptr<SourceDataReferenceCollection> sourceDataReferences() const;
    void setSourceDataReferences(simfil::ModelNode::Ptr const& addresses);

protected:
    /**
     * Simfil Model-Node Functions
     */
    [[nodiscard]] simfil::ValueType type() const override;
    [[nodiscard]] simfil::TypeId schema() const override;
    [[nodiscard]] ModelNode::Ptr at(int64_t) const override;
    [[nodiscard]] uint32_t size() const override;
    [[nodiscard]] ModelNode::Ptr get(const simfil::StringId&) const override;
    [[nodiscard]] simfil::StringId keyAt(int64_t) const override;
    [[nodiscard]] bool iterate(IterCallback const& cb) const override;

    /**
     * Obtain the internal relation array, creating it on mutable access.
     * Keep this accessor nonpublic to ensure the array contains only relations.
     * Callers add relations through addRelation so canonical node ownership
     * and feature-local relation indices are checked before insertion.
     */
    [[nodiscard]] model_ptr<Array> relations();
    [[nodiscard]] model_ptr<Array> relationsOrNull() const;
    [[nodiscard]] model_ptr<RelationArrayView> mergedRelationsOrNull() const;
    struct TypeId
    {
        MODEL_COLUMN_TYPE(4);

        simfil::StringId typeId_ = 0;

        /** Zero uses the type's declared root; occupies the former two padding bytes. */
        simfil::TypeId schemaId_ = simfil::NoTypeId;
    };

    /**
     * Feature data that is always allocated.
     */
    struct BasicData
    {
        MODEL_COLUMN_TYPE(12);

        TypeId typeId_{};
        simfil::ArrayIndex idPartValues_ = simfil::InvalidArrayIndex;
        simfil::ModelNodeAddress geom_{};
    };

    /**
     * Feature data that is allocated lazily only once needed.
     */
    struct ComplexData
    {
        MODEL_COLUMN_TYPE(16);

        simfil::ModelNodeAddress attrLayers_{};
        simfil::ModelNodeAddress attrs_{};
        simfil::ModelNodeAddress relations_{};
        simfil::ModelNodeAddress sourceData_{};
    };

public:
    explicit Feature(simfil::detail::mp_key key)
        : simfil::MandatoryDerivedModelNodeBase<PartitionFeatureLayer>(key)
    {
    }
    Feature(
        BasicData& d,
        ComplexData* c,
        simfil::ModelConstPtr l,
        simfil::ModelNodeAddress a,
        simfil::detail::mp_key key);

    Feature() = delete;

protected:
    BasicData* basicData_ = nullptr;
    mutable ComplexData* complexData_ = nullptr;
    // We keep the fields in a tiny vector on the stack,
    // because their number is dynamic, as a variable number
    // of id-part fields is adopted from the feature id.
    mutable sfl::small_vector<std::pair<simfil::StringId, simfil::ModelNode::Ptr>, 32> fields_;
    mutable bool fieldsDirty_ = true;
    void ensureFieldsReady() const;
    [[nodiscard]] simfil::ModelNodeAddress featureIdNodeAddress() const;
    [[nodiscard]] simfil::ModelNodeAddress sourceDataNodeAddress() const;
    [[nodiscard]] simfil::ModelNodeAddress geometryNodeAddress() const;
    [[nodiscard]] simfil::ModelNodeAddress& geometryNodeAddress();
    [[nodiscard]] simfil::ModelNodeAddress attributeLayerNodeAddress() const;
    [[nodiscard]] simfil::ModelNodeAddress& attributeLayerNodeAddress();
    [[nodiscard]] simfil::ModelNodeAddress attributeNodeAddress() const;
    [[nodiscard]] simfil::ModelNodeAddress& attributeNodeAddress();
    [[nodiscard]] simfil::ModelNodeAddress relationNodeAddress() const;
    [[nodiscard]] simfil::ModelNodeAddress& relationNodeAddress();
    void updateFields() const;
    void materializeGeometryCollection();
    model_ptr<Geometry> appendGeometry(
        GeomType type,
        size_t initialCapacity,
        bool fixedSize = false);

public:
    struct MergedBasicAttributesView
        : public simfil::MandatoryDerivedModelNodeBase<PartitionFeatureLayer>
    {
        [[nodiscard]] simfil::ValueType type() const override;
        [[nodiscard]] simfil::TypeId schema() const override;
        [[nodiscard]] ModelNode::Ptr at(int64_t) const override;
        [[nodiscard]] uint32_t size() const override;
        [[nodiscard]] ModelNode::Ptr get(const simfil::StringId&) const override;
        [[nodiscard]] simfil::StringId keyAt(int64_t) const override;
        [[nodiscard]] bool iterate(IterCallback const& cb) const override;

        explicit MergedBasicAttributesView(simfil::detail::mp_key key)
            : simfil::MandatoryDerivedModelNodeBase<PartitionFeatureLayer>(key)
        {
        }
        MergedBasicAttributesView(
            simfil::ModelConstPtr model,
            simfil::ModelNodeAddress address,
            simfil::detail::mp_key key);

        MergedBasicAttributesView() = delete;

    private:
        using AttrField = std::pair<simfil::StringId, simfil::ModelNode::Ptr>;
        mutable std::vector<AttrField> mergedFields_;
        mutable bool mergedFieldsDirty_ = true;

        void ensureMergedFieldsReady() const;
        void rebuildMergedFields() const;
    };

protected:
    struct FeaturePropertyView : public simfil::MandatoryDerivedModelNodeBase<PartitionFeatureLayer>
    {
        [[nodiscard]] simfil::ValueType type() const override;
        [[nodiscard]] simfil::TypeId schema() const override;
        [[nodiscard]] ModelNode::Ptr at(int64_t) const override;
        [[nodiscard]] uint32_t size() const override;
        [[nodiscard]] ModelNode::Ptr get(const simfil::StringId&) const override;
        [[nodiscard]] simfil::StringId keyAt(int64_t) const override;
        [[nodiscard]] bool iterate(IterCallback const& cb) const override;

        explicit FeaturePropertyView(simfil::detail::mp_key key)
            : simfil::MandatoryDerivedModelNodeBase<PartitionFeatureLayer>(key)
        {
        }
        FeaturePropertyView(model_ptr<Feature> feature, simfil::detail::mp_key key);

        FeaturePropertyView() = delete;
    };
};

}  // namespace mapget
