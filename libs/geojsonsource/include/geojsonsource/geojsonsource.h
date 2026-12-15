#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <functional>
#include <unordered_map>
#include <unordered_set>

#include "mapget/model/featurelayer.h"
#include "mapget/model/sourcedatalayer.h"
#include "mapget/service/datasource.h"

#include <nlohmann/json.hpp>

namespace mapget::geojsonsource
{

/**
 * Entry describing a single GeoJSON file in the legacy manifest.
 */
struct FileEntry
{
    std::string filename;
    int32_t tileId = 0;
    std::string layer;
};

/**
 * Metadata section of the legacy GeoJSON manifest.
 */
struct ManifestMetadata
{
    std::optional<std::string> name;
    std::optional<std::string> description;
    std::optional<std::string> source;
    std::optional<std::string> created;
    std::optional<std::string> author;
    std::optional<std::string> license;
};

/**
 * Parsed legacy manifest.json structure.
 */
struct Manifest
{
    int version = 1;
    ManifestMetadata metadata;
    std::string defaultLayer = "GeoJsonAny";
    std::vector<FileEntry> files;
};

/**
 * Key for looking up legacy manifest files by tile and layer.
 */
struct TileLayerKey
{
    int32_t tileId = 0;
    std::string layer;

    bool operator==(const TileLayerKey& other) const
    {
        return tileId == other.tileId && layer == other.layer;
    }
};

struct TileLayerKeyHash
{
    std::size_t operator()(const TileLayerKey& key) const
    {
        return std::hash<int32_t>()(key.tileId) ^ (std::hash<std::string>()(key.layer) << 1);
    }
};

/**
 * Optional overrides for GeoJsonFolder.
 *
 * `dataSourceInfoJson` and `dataSourceInfoLocation` are mutually exclusive.
 * The location may point to a local YAML/JSON file or to an HTTP(S) URL.
 */
struct GeoJsonSourceOptions
{
    bool withAttrLayers = true;
    std::string mapId;
    std::string tilePathTemplate;
    std::optional<nlohmann::json> dataSourceInfoJson;
    std::string dataSourceInfoLocation;
};

/**
 * Optional overrides for GeoJsonEndpoint.
 *
 * `dataSourceInfoJson` and `dataSourceInfoLocation` are mutually exclusive.
 * The location may point to a local YAML/JSON file or to an HTTP(S) URL.
 */
struct GeoJsonEndpointSourceOptions
{
    std::string baseUrl;
    bool withAttrLayers = true;
    std::string mapId;
    std::string tileUrlTemplate;
    std::optional<nlohmann::json> dataSourceInfoJson;
    std::string dataSourceInfoLocation;

    /**
     * Optional text fetch override used for tests or custom transports.
     * Returns text or a gzip-compressed body. When unset, HTTP(S) URLs are
     * fetched via the built-in HTTP client.
     * It may be called concurrently by fill() and must synchronize shared state.
     */
    std::function<std::string(std::string const&)> fetchText;
};

/**
 * Data source which loads GeoJSON tiles from a local folder.
 *
 * The datasource supports three modes:
 * - explicit `dataSourceInfo` plus `tilePathTemplate`
 * - legacy `manifest.json` filename mapping
 * - legacy directory scanning for `<tileId>.geojson`
 *
 * Explicit metadata wins over a manifest. Missing tile files produce an empty
 * feature layer; read/parse failures set the layer error. Metadata and file indexes
 * are fixed at construction, while tile contents are read on each fill().
 */
class GeoJsonSource : public mapget::DataSource
{
public:
    GeoJsonSource(
        const std::string& inputDir,
        bool withAttrLayers,
        const std::string& mapId = "");
    explicit GeoJsonSource(std::string inputDir, GeoJsonSourceOptions options);

    mapget::DataSourceInfo info() override;
    void fill(mapget::PartitionFeatureLayer::Ptr const&) override;
    void fill(mapget::PartitionSourceDataLayer::Ptr const&) override;

    /** Locate primary feature IDs carrying tileId without reading GeoJSON files. */
    std::vector<LocateCandidate> locate(LocateRequest const& request) override;

    /** Estimate immutable manifest, coverage, path, and metadata storage. */
    [[nodiscard]] std::optional<uint64_t> estimatedRetainedMemoryBytes() const override;

    [[nodiscard]] bool hasManifest() const { return hasManifest_; }

    [[nodiscard]] const Manifest& manifest() const { return manifest_; }

private:
    /** Compute immutable ownership once construction has finalized all indexes. */
    [[nodiscard]] uint64_t computeRetainedMemoryBytes() const;
    [[nodiscard]] bool parseManifest();
    void initFromManifest();
    void initFromDirectory();
    [[nodiscard]] std::string resolveTilePath(int32_t tileId, std::string_view layerId) const;
    [[nodiscard]] std::optional<std::string> readTileBody(int32_t tileId, std::string_view layerId) const;
    [[nodiscard]] static nlohmann::json createLayerInfoJson(const std::string& layerName);

    mapget::DataSourceInfo info_;
    std::string inputDir_;
    bool withAttrLayers_ = true;
    bool hasManifest_ = false;
    bool usesTemplatePaths_ = false;
    std::string tilePathTemplate_;
    Manifest manifest_;
    std::unordered_map<TileLayerKey, std::string, TileLayerKeyHash> tileLayerToFile_;
    std::unordered_map<std::string, std::unordered_set<int32_t>> layerCoverage_;
    uint64_t retainedMemoryBytes_ = 0;
};

/**
 * Datasource which synchronously loads GeoJSON tiles from an HTTP(S) endpoint.
 * Construction resolves optional metadata; without it, only GeoJsonAny is
 * advertised. Each fill fetches and parses a tile; HTTP/parse errors set its error.
 */
class GeoJsonEndpointSource : public mapget::DataSource
{
public:
    explicit GeoJsonEndpointSource(GeoJsonEndpointSourceOptions options);
    ~GeoJsonEndpointSource();

    mapget::DataSourceInfo info() override;
    void fill(mapget::PartitionFeatureLayer::Ptr const&) override;
    void fill(mapget::PartitionSourceDataLayer::Ptr const&) override;

    /** Locate primary feature IDs carrying tileId without fetching GeoJSON tiles. */
    std::vector<LocateCandidate> locate(LocateRequest const& request) override;

    /** Estimate endpoint configuration and datasource metadata storage. */
    [[nodiscard]] std::optional<uint64_t> estimatedRetainedMemoryBytes() const override;

private:
    /** Compute immutable endpoint/configuration ownership once during construction. */
    [[nodiscard]] uint64_t computeBaselineRetainedMemoryBytes() const;
    [[nodiscard]] std::string renderTileUrl(int32_t tileId, std::string_view layerId) const;
    [[nodiscard]] std::string fetchTileBody(int32_t tileId, std::string_view layerId) const;

    mapget::DataSourceInfo info_;
    std::string baseUrl_;
    std::string tileUrlTemplate_;
    bool withAttrLayers_ = true;
    std::function<std::string(std::string const&)> fetchText_;

    struct Impl;
    std::unique_ptr<Impl> impl_;
    uint64_t baselineRetainedMemoryBytes_ = 0;
};

}  // namespace mapget::geojsonsource
