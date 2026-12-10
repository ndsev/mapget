#pragma once

#include "featureidentity.h"
#include "partitionid.h"

#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>
#include "memory.h"
#include "sfl/small_vector.hpp"
#include "tileid.h"

namespace simfil
{
template <typename>
struct model_ptr;
}

namespace mapget
{

/** Enum to represent the possible layer types */
enum class LayerType { Features, Heightmap, OrthoImage, GLTF, SourceData };
NLOHMANN_JSON_SERIALIZE_ENUM(
    LayerType,
    {
        {LayerType::Features, "Features"},
        {LayerType::Heightmap, "Heightmap"},
        {LayerType::OrthoImage, "OrthoImage"},
        {LayerType::GLTF, "GLTF"},
        {LayerType::SourceData, "SourceData"},
    })

class LayerSchema;
class MapSchema;

/** Resolve an exact installed schema artifact; model metadata parsing never performs I/O. */
using SchemaResolveFun = std::function<std::shared_ptr<MapSchema const>(std::string_view)>;

/** Source-format identity, independent of mapget's projected schema and transport versions. */
struct MapFormat
{
    /** Source-format family, e.g. nds.live; empty means unspecified legacy metadata. */
    std::string name_;

    /** Exact opaque base-format version; may be unspecified for modular formats. */
    std::string version_;

    /** Direct module/FTX pairs; one name may occur at several versions in a composed format. */
    std::set<std::pair<std::string, std::string>> subsystems_;

    bool operator==(MapFormat const&) const = default;
    [[nodiscard]] static MapFormat fromJson(nlohmann::json const& json);
    [[nodiscard]] nlohmann::json toJson() const;
};

/**
 * @brief Transforms a URI or path into a string by replacing special characters.
 *
 * This function takes any path or URL represented as a std::string,
 * and modifies it in the following manner:
 * 1. Converts all characters to lowercase.
 * 2. Replaces special characters (`:`, `\`, `/`, `.`) with dashes `-`.
 * 3. Merges consecutive dashes into a single dash.
 * 4. If the resulting string ends with `-openapi-json`, that suffix is removed.
 *
 * Examples:
 * "https://test.com/openapi.json" -> "https-test-com"
 * "C:\\my-dir\\x.sqlite" -> "c-my-dir-x-sqlite"
 *
 * @param uri The original URI or path string.
 * @return The transformed string.
 */
std::string mapNameFromUri(const std::string& uri);

/** Generate a random 16-digit hexadecimal string for an ad-hoc dictionary namespace. */
std::string generateNodeHexUuid();

/**
 * Percent-escape one identifier component before embedding it into a
 * delimiter-separated protocol string.
 *
 * This is intended for reversible string forms such as MapPartitionKey and
 * FeatureId, not for mutating model metadata names.
 */
std::string escapeIdentifierComponent(std::string_view input, std::string_view extraReserved = {});

/**
 * Reverse escapeIdentifierComponent().
 *
 * Returns false and writes an explanatory message when the input contains a
 * malformed percent escape.
 */
bool unescapeIdentifierComponent(
    std::string_view input,
    std::string& output,
    std::string* error = nullptr);

/**
 * Reject protocol-reserved characters in metadata identifiers that are stored
 * and queried in their raw form.
 *
 * Use extraReserved for context-specific delimiters such as the dot in
 * feature-id type names. Use allowedReserved for deliberate exceptions, e.g.
 * slash-separated map ids that erdblick renders as grouped paths.
 */
void validateIdentifierName(
    std::string_view kind,
    std::string_view value,
    std::string_view extraReserved = {},
    std::string_view allowedReserved = {});

/** Convert owned ID parts to KeyValueViewPairs by borrowing keys and string values.
 * The source container and strings must remain alive.
 */
KeyValueViewPairs castToKeyValueView(KeyValuePairs const& kvp);

/** Convert owned ID parts to KeyValueViewPairs by borrowing keys and string values.
 * The source container and strings must remain alive.
 */
KeyValueViewPairs castToKeyValueView(KeyValuePairVec const& kvp);

/** Convert KeyValueViewPairs to KeyValuePairs. */
KeyValuePairs castToKeyValue(KeyValueViewPairs const& kvp);

/**
 * Version Definition - This is used to recognize whether a stored blob of a
 * PartitionFeatureLayer should be parsed by this version of the mapget library.
 * When a PartitionFeatureLayer is serialized, the current Version value for the
 * map layer and the stream protocol are also stored. Upon deserialization,
 * the Major-Minor version values must match the parsed version Major-Minor
 * values, for both the map layer and the stream protocol.
 */
struct Version {
    uint16_t major_ = 0;
    uint16_t minor_ = 0;
    uint16_t patch_ = 0;

    /** Require equal major/minor values; patch differences remain compatible. */
    [[nodiscard]] bool isCompatible(Version const& other) const;
    [[nodiscard]] std::string toString() const;

    bool operator==(Version const& other) const;
    bool operator<(Version const& other) const;

    template<typename S>
    void serialize(S& s) {
        s.value2b(major_);
        s.value2b(minor_);
        s.value2b(patch_);
    }

    /** Create Version from JSON. */
    static Version fromJson(const nlohmann::json& j);

    /** Serialize Version to JSON. */
    [[nodiscard]] nlohmann::json toJson() const;
};

/** One geographic extent, with an optional exterior and its holes in WGS84 degrees. */
struct SpatialExtent
{
    std::array<double, 4> bounds_; // west, south, east, north; east < west crosses the dateline.
    std::optional<std::vector<std::array<double, 2>>> exterior_;
    std::vector<std::vector<std::array<double, 2>>> holes_;

    /** Read the compact geographic metadata without changing ring membership. */
    static SpatialExtent fromJson(nlohmann::json const& json);
    /** Preserve the authoritative shape separately from legacy grid approximations. */
    [[nodiscard]] nlohmann::json toJson() const;
};

/**
 * Structure to represent a list of coverage flags
 * as a rectangle between a minimum and a maximum tile id.
 */
struct Coverage
{
    /** Minimum packed-grid tile id (south-west AABB corner). */
    TileId min_;

    /** Maximum packed-grid tile id (north-east AABB corner). Must have same zoom level as min. */
    TileId max_;

    /**
     * Bitset indicating where the associated layer is filled.
     * Must have size (max.x() - min.x() + 1) * (max.y() - min.y() + 1).
     * Bits are stored row-major in packed-grid order:
     * [ south-row x0..., south-row xn, next-row x0..., next-row xn, ... ]
     * If the vector is completely empty, the rectangle is considered
     * to be fully filled.
     */
    std::vector<bool> filled_;

    /**
     * Deserializes a Coverage object from JSON.
     *
     * The JSON is expected to have the following structure:
     *
     * {
     *   "min": <int32_t>,                 // Mandatory: The signed packed minimum tile ID.
     *   "max": <int32_t>,                 // Mandatory: The signed packed maximum tile ID.
     *   "filled": [<bool>...]             // Optional: Flags for filled tiles; default is empty.
     * }
     *
     * Alternatively, a single integer is interpreted as a Coverage
     * where min=max, and `filled` is empty.
     *
     * @param j The JSON to deserialize.
     * @return The deserialized Coverage object.
     * @throws std::runtime_error if any mandatory field is missing.
     */
    static Coverage fromJson(const nlohmann::json& j);

    /** Serialize Coverage to JSON. */
    [[nodiscard]] nlohmann::json toJson() const;
};

/** Coverage applicable to one requested data level, independent of its grid resolution. */
struct LevelCoverage
{
    std::vector<Coverage> coverage_;
    bool complete_ = false;
};

/** Raw spatial metadata, independent of a layer's schema, addressing and labels. */
struct CoverageGeometry
{
    /**
     * List of Coverage structures.
     * Multiple coverages may exist for the same zoom level.
     */
    std::vector<Coverage> coverage_;

    /** Present geographic extents are authoritative, including an explicitly empty list. */
    std::optional<std::vector<SpatialExtent>> spatialExtent_;

    /** Only explicitly complete, valid coverage permits negative spatial filtering. */
    std::optional<bool> coverageComplete_;

    /** Authoritative per-data-level domains; absent levels are unknown, empty complete entries are
     * known empty. */
    std::optional<std::map<int, LevelCoverage>> coverageByLevel_;
};

namespace detail
{
struct PreparedCoverage;
}

/** Author once, then publish as shared_ptr<const CoverageDomain> on equivalent layers. */
struct CoverageDomain : CoverageGeometry
{
    /** Diagnostic size of the spatial index; observing it does not build the index. */
    [[nodiscard]] size_t preparedMemoryBytes() const;

private:
    friend class CoverageQuery;
    mutable std::once_flag prepareOnce_;
    mutable std::atomic_size_t preparedBytes_ = 0;
    mutable std::shared_ptr<detail::PreparedCoverage const> prepared_;
};

/** Availability and addressing of one public layer. */
struct LayerInfo : CoverageGeometry
{
    /** Unique identifier of the layer. */
    std::string layerId_;

    /** Optional presentation caption; never participates in layer identity. */
    std::optional<std::string> layerLabel_;

    /** Type of the layer */
    LayerType type_ = LayerType::Features;

    /** Borrow a map-wide identity; this does not imply that this layer produces it. */
    FeatureIdentity getTypeInfo(std::string_view const& sv, bool throwIfMissing = true) const;

    /** Validate raw metadata identifiers that cannot be safely auto-escaped. */
    void validateIdentifiers() const;

    /** List of zoom levels */
    std::vector<int> zoomLevels_;

    /** Shared authoritative geometry, with optional per-layer legacy overview in coverage_. */
    std::shared_ptr<const CoverageDomain> coverageDomain_;
    /** An explicit empty level list is distinct from an older source that supplied no levels. */
    bool zoomLevelsKnown_ = false;

    [[nodiscard]] CoverageGeometry const& coverageGeometry() const;
    /** Service-global SourceData; ordinary tile headers are spatial and leave this false. */
    bool serviceMetadata_ = false;

    /** Validate the address after resolving the layer, including the global SourceData sentinel. */
    [[nodiscard]] bool acceptsPartition(PartitionId partition) const;

    /** Can this layer be read from? */
    bool canRead_ = true;

    /** Can this layer be written to? */
    bool canWrite_ = false;

    /** Version of the map layer. */
    Version version_;

    /** Addressing of payloads; discovery tiles are independent of object identity. */
    PartitionKind partitionKind_ = PartitionKind::Tile;

    /** Required level in 0..15 for object discovery, not object resolution; absent on tile layers. */
    std::optional<int> tileAssociationLevel_;

    /** Optional presentation default; saved user visibility always takes precedence. */
    std::optional<bool> defaultVisible_;

    /**
     * Return the typed feature-model schema for this layer.
     * SchemaIds are assigned during schema construction and are independent of
     * datasource-owned StringPool state.
     */
    [[nodiscard]] simfil::model_ptr<LayerSchema> layerSchema() const;

    /** Keep this layer's immutable schema alive independently of datasource replacement. */
    [[nodiscard]] std::shared_ptr<MapSchema const> schemaOwner() const;

    /**
     * Return the index of the first unique ID composition that matches this feature ID.
     * The field values must match the limitations of the IdPartDataType, and
     * the order of values in KeyValuePairs must match the order in the composition.
     * @param typeId Feature type id, throws if the type was not registered.
     * @param featureIdParts Uniquely identifying information for the feature.
     * @param validateForNewFeature True if only the primary composition may match.
     */
    [[nodiscard]] std::optional<uint8_t> matchingFeatureIdCompositionIndex(
        const std::string_view& typeId,
        KeyValueViewPairs const& featureIdParts,
        bool validateForNewFeature) const;

    /**
     * Validate that a unique ID composition exists that matches this feature ID.
     * This is a convenience wrapper around matchingFeatureIdCompositionIndex().
     * @param typeId Feature type id, throws if the type was not registered.
     * @param featureIdParts Uniquely identifying information for the feature.
     * @param validateForNewFeature True if only the primary composition may match.
     */
    [[nodiscard]]
    bool validFeatureId(
        const std::string_view& typeId,
        KeyValueViewPairs const& featureIdParts,
        bool validateForNewFeature) const;

    /** Import one legacy layer into a shared builder, or finalize a standalone open/typed graph.
     * With schemaBuilder, the returned runtime metadata remains unbound until its
     * DataSourceInfo installs the finalized owner with setMapSchema().
     * Canonical catalogs should be parsed through DataSourceInfo with their exact schema resolver.
     */
    static std::shared_ptr<LayerInfo> fromJson(
        const nlohmann::json& j,
        std::string const& layerId = "",
        std::shared_ptr<MapSchema> const& schemaBuilder = {});

    /** Serialize LayerInfo to JSON. */
    [[nodiscard]] nlohmann::json toJson() const;

    /** Report layer-owned metadata; the shared schema is accounted once by its owner. */
    [[nodiscard]] MemoryUsageBreakdown memoryUsage() const;

private:
    friend struct DataSourceInfo;
    [[nodiscard]] nlohmann::json toJson(std::optional<size_t> domainIndex) const;

    /** Parse runtime fields without constructing a separate schema for each layer. */
    static std::shared_ptr<LayerInfo>
    fromJsonMetadata(nlohmann::json const& json, std::string const& layerId);

    /** Shared owner, never a second per-layer feature/schema registry. */
    std::shared_ptr<MapSchema const> schemaOwner_;
};

/**
 * Structure to represent the data source info
 */
struct DataSourceInfo
{
    /** Dictionary namespace: offsets from one string pool are meaningful only under this ID. */
    std::string stringPoolId_;

    /** Unique identifier of the map */
    std::string mapId_;

    /** List of layers (layerId -> LayerInfo) */
    std::unordered_map<std::string, std::shared_ptr<LayerInfo>> layers_;

    /** Maximum number of parallel jobs */
    int maxParallelJobs_ = 8;

    /** Declare the datasource as an add-on to other datasources for the same map. */
    bool isAddOn_ = false;

    /** Extra JSON attachment. May also be used to store style-sheets. */
    nlohmann::json extraJsonAttachment_;

    /** Used mapget protocol version */
    Version protocolVersion_;

    /** Descriptive source-format tuple; not a schema-cache key. */
    MapFormat mapFormat_;

    /** Exact immutable projected contract advertised on the wire. */
    std::string schemaId_;

    /** Required before native use; omitted from catalog JSON and shared by metadata snapshots. */
    std::shared_ptr<MapSchema const> mapSchema_;

    /** Optional leaf caption; map grouping and addressing still use mapId_. */
    std::optional<std::string> mapLabel_;

    /**
     * Bind a finalized artifact after validating copies of all layer metadata.
     * Failure leaves existing bindings intact; this does not synchronize concurrent callers.
     */
    void setMapSchema(std::shared_ptr<MapSchema const> schema);

    /** Reject incomplete or mismatched bindings before publishing a usable datasource. */
    void validateSchema() const;

    /** Get a layer; missing entries throw unless throwIfMissing is false, which returns null. */
    [[nodiscard]] std::shared_ptr<LayerInfo>
    getLayer(std::string const& layerId, bool throwIfMissing = true) const;

    /** Validate raw metadata identifiers that cannot be safely auto-escaped. */
    void validateIdentifiers() const;

    /**
     * Deserialize a DataSourceInfo catalog record or legacy inline schema input.
     * The canonical form identifies a map, its layers and an exact schema artifact.
     * This expanded example also shows optional runtime and layer metadata:
     *
     * @code{.json}
     * {
     *   "mapId": "roads",
     *   "layers": {
     *     "geometry": {
     *       "type": "Features",
     *       "partitionKind": "tile",
     *       "zoomLevels": [13],
     *       "coverage": [],
     *       "canRead": true,
     *       "canWrite": false,
     *       "version": {"major": 1, "minor": 0, "patch": 0}
     *     }
     *   },
     *   "mapFormat": {
     *     "name": "ExampleFormat",
     *     "version": "1.0",
     *     "subsystems": [{"name": "geometry", "version": "1.0"}]
     *   },
     *   "schemaId": "<identity advertised by MapSchema::schemaId()>",
     *   "maxParallelJobs": 8,
     *   "extraJsonAttachment": {},
     *   "addOn": false
     * }
     * @endcode
     *
     * mapId and layers are required. Layer defaults are type=Features,
     * partitionKind=tile, empty zoomLevels/coverage, canRead=true and canWrite=false.
     * version is optional; when supplied, its major, minor and patch fields are required.
     * Object-backed layers can also supply tileAssociationLevel for spatial discovery.
     *
     * maxParallelJobs defaults to 8, addOn to false and extraJsonAttachment to an
     * empty object. Optional protocolVersion uses the same major/minor/patch shape
     * and defaults to the current protocol. Optional stringPoolId identifies the
     * producer dictionary; omission generates a namespace, so normally let it default.
     *
     * mapFormat describes the source format; schemaId identifies the projected schema
     * artifact. The subsystems array contains name/version pairs, allowing one subsystem
     * at several versions. The format must agree with the referenced MapSchema artifact.
     *
     * Canonical catalog metadata references one MapSchema; it never embeds per-layer
     * featureTypes or featureModelSchema. With a resolver, that exact artifact is installed
     * before return. Without one, schema-referencing metadata is an unbound discovery record:
     * setMapSchema() must succeed before native use or datasource publication.
     *
     * Legacy input without schemaId may supply per-layer featureTypes (identity definitions)
     * and featureModelSchema (JSON Schema). These are imported into one shared finalized
     * MapSchema. Mixing legacy definitions with a schemaId is rejected. A feature-types-only
     * layer retains its identity contract and has open property domains.
     *
     * @param j The JSON to deserialize.
     * @return The deserialized DataSourceInfo object.
     * @throws std::runtime_error if any mandatory field is missing.
     */
    static DataSourceInfo fromJson(const nlohmann::json& j, SchemaResolveFun const& schemas = {});

    /** Serialize lightweight catalog metadata, referring to rather than copying the schema. */
    [[nodiscard]] nlohmann::json toJson() const;

    /** Report source-owned metadata; shared MapSchema allocations must be counted separately once.
     */
    [[nodiscard]] MemoryUsageBreakdown memoryUsage(bool includePreparedCoverage = true) const;
};

}  // End of namespace mapget
