// Copyright (c) Navigation Data Standard e.V. - See "LICENSE" file.

#include "geojsonsource/geojsonsource.h"

#include "mapget/log.h"
#include "mapget/model/featureid.h"
#include "mapget/model/mapschema.h"
#include "mapget/service/config.h"

#include <drogon/HttpClient.h>
#include <drogon/HttpRequest.h>
#include <trantor/net/EventLoopThread.h>

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>
#include <unordered_map>

#include "fmt/format.h"

#include <zlib.h>

namespace
{

using namespace mapget;

constexpr auto MANIFEST_FILENAME = "manifest.json";

[[nodiscard]] int defaultParallelJobs()
{
    const auto hardwareThreads = static_cast<int>(std::thread::hardware_concurrency());
    return std::max(static_cast<int>(0.33 * std::max(hardwareThreads, 1)), 2);
}

[[nodiscard]] std::string_view cleartextWebScheme()
{
    static constexpr char scheme[] = {'h', 't', 't', 'p', '\0'};
    return {scheme, 4};
}

[[nodiscard]] std::string_view tlsWebScheme()
{
    static constexpr char scheme[] = {'h', 't', 't', 'p', 's', '\0'};
    return {scheme, 5};
}

[[nodiscard]] bool hasUrlScheme(std::string_view value, std::string_view scheme)
{
    constexpr std::string_view delimiter = "://";
    return value.size() > scheme.size() + delimiter.size() &&
           value.compare(0, scheme.size(), scheme) == 0 &&
           value.compare(scheme.size(), delimiter.size(), delimiter) == 0;
}

[[nodiscard]] bool looksLikeHttpUrl(std::string_view value)
{
    return hasUrlScheme(value, cleartextWebScheme()) || hasUrlScheme(value, tlsWebScheme());
}

[[nodiscard]] std::string trimmed(std::string value)
{
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())))
        value.erase(value.begin());
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())))
        value.pop_back();
    return value;
}

[[nodiscard]] std::string replaceAll(
    std::string text,
    std::string_view needle,
    std::string_view replacement)
{
    if (needle.empty())
        return text;

    std::size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        text.replace(pos, needle.size(), replacement);
        pos += replacement.size();
    }
    return text;
}

[[nodiscard]] std::string renderTemplate(
    std::string const& input,
    int32_t tileId,
    std::string_view layerId,
    std::string_view baseUrl = {})
{
    auto result = replaceAll(input, "{tileId}", std::to_string(tileId));
    result = replaceAll(result, "{layerId}", layerId);
    if (!baseUrl.empty())
        result = replaceAll(result, "{baseUrl}", baseUrl);
    return result;
}

struct ParsedHttpUrl
{
    std::string origin;
    std::string pathAndQuery;
};

[[nodiscard]] ParsedHttpUrl splitHttpUrl(std::string_view url)
{
    if (!looksLikeHttpUrl(url))
        raise(fmt::format("Expected HTTP(S) URL, got `{}`.", url));

    auto schemeEnd = url.find("://");
    auto pathStart = url.find('/', schemeEnd + 3);
    if (pathStart == std::string_view::npos)
        return {std::string(url), "/"};
    return {
        std::string(url.substr(0, pathStart)),
        std::string(url.substr(pathStart))};
}

[[nodiscard]] std::string joinUrlPrefixAndPath(
    std::string_view baseUrl,
    std::string_view relativePath)
{
    std::string result(baseUrl);
    if (!result.empty() && result.back() == '/' &&
        !relativePath.empty() && relativePath.front() == '/') {
        result.pop_back();
    }
    else if (!result.empty() && result.back() != '/' &&
             !relativePath.empty() && relativePath.front() != '/') {
        result.push_back('/');
    }
    result.append(relativePath);
    return result;
}

[[nodiscard]] bool hasGzipContentEncoding(std::string_view contentEncoding)
{
    if (contentEncoding.empty())
        return false;

    std::string normalized(contentEncoding);
    std::ranges::transform(
        normalized,
        normalized.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return normalized.find("gzip") != std::string::npos;
}

[[nodiscard]] bool looksLikeGzip(std::string_view bytes)
{
    return bytes.size() >= 2 &&
           static_cast<unsigned char>(bytes[0]) == 0x1f &&
           static_cast<unsigned char>(bytes[1]) == 0x8b;
}

[[nodiscard]] std::optional<std::string> gunzip(std::string_view input)
{
    if (input.empty())
        return std::string{};
    if (input.size() > static_cast<std::size_t>(std::numeric_limits<uInt>::max()))
        return std::nullopt;

    z_stream stream{};
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    stream.avail_in = static_cast<uInt>(input.size());

    if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK)
        return std::nullopt;

    std::string output;
    output.reserve(input.size() * 2);

    char outBuffer[8192];
    int inflateResult = Z_OK;
    do {
        stream.next_out = reinterpret_cast<Bytef*>(outBuffer);
        stream.avail_out = sizeof(outBuffer);
        inflateResult = inflate(&stream, Z_NO_FLUSH);
        if (inflateResult != Z_OK && inflateResult != Z_STREAM_END) {
            inflateEnd(&stream);
            return std::nullopt;
        }
        output.append(outBuffer, sizeof(outBuffer) - stream.avail_out);
    } while (inflateResult != Z_STREAM_END);

    inflateEnd(&stream);
    return output;
}

/**
 * Accept bodies already decompressed by Drogon even if the gzip header remains.
 * A gzip magic prefix triggers decoding with or without that header; decoding
 * failure is reported to the caller, while ordinary text passes through.
 */
[[nodiscard]] std::optional<std::string> decodeResponseBody(
    const drogon::HttpResponsePtr& response)
{
    if (!response)
        return std::nullopt;

    auto body = std::string_view(response->body().data(), response->body().size());
    auto contentEncoding = response->getHeader("Content-Encoding");
    if (contentEncoding.empty())
        contentEncoding = response->getHeader("content-encoding");

    const auto headerSaysGzip = hasGzipContentEncoding(contentEncoding);
    const auto bodyLooksGzip = looksLikeGzip(body);
    if (headerSaysGzip && !bodyLooksGzip)
        return std::string(body);
    if (!headerSaysGzip && !bodyLooksGzip)
        return std::string(body);
    return gunzip(body);
}

[[nodiscard]] std::string fetchHttpTextOnce(std::string const& url)
{
    auto parsedUrl = splitHttpUrl(url);

    trantor::EventLoopThread loopThread("GeoJsonSourceHttpFetch");
    loopThread.run();

    auto client = drogon::HttpClient::newHttpClient(parsedUrl.origin, loopThread.getLoop());
    auto request = drogon::HttpRequest::newHttpRequest();
    request->setMethod(drogon::Get);
    request->setPath(parsedUrl.pathAndQuery);
    request->addHeader("Accept-Encoding", "gzip");

    auto [result, response] = client->sendRequest(request);
    if (result != drogon::ReqResult::Ok || !response) {
        raise(fmt::format(
            "Failed to fetch `{}`: [{}]",
            url,
            drogon::to_string_view(result)));
    }
    if (static_cast<int>(response->statusCode()) >= 300) {
        raise(fmt::format(
            "Failed to fetch `{}`: HTTP {}",
            url,
            static_cast<int>(response->statusCode())));
    }

    auto decodedBody = decodeResponseBody(response);
    if (!decodedBody)
        raise(fmt::format("Failed to decode response body from `{}`.", url));
    return *decodedBody;
}

[[nodiscard]] std::string decodeFetchedGeoJson(std::string body)
{
    if (!looksLikeGzip(body))
        return body;
    auto decoded = gunzip(body);
    if (!decoded)
        raise("Failed to decompress a fetched GeoJSON response.");
    return std::move(*decoded);
}

[[nodiscard]] std::optional<DataSourceInfo> loadConfiguredDataSourceInfo(
    std::optional<nlohmann::json> const& inlineJson,
    std::string const& location,
    std::function<std::string(std::string const&)> const& fetchText = {})
{
    if (inlineJson && !location.empty()) {
        raise("`dataSourceInfoJson` and `dataSourceInfoLocation` cannot be used together.");
    }

    if (inlineJson) {
        return DataSourceInfo::fromJson(*inlineJson);
    }

    if (location.empty())
        return std::nullopt;

    nlohmann::json infoJson;
    if (looksLikeHttpUrl(location)) {
        auto body = fetchText ? decodeFetchedGeoJson(fetchText(location)) : fetchHttpTextOnce(location);
        infoJson = parseStructuredDocument(body, location);
    }
    else
        infoJson = loadStructuredDocumentFile(location);
    return DataSourceInfo::fromJson(infoJson);
}

void ensureFeatureLayerInfoOnly(DataSourceInfo const& info, std::string_view context)
{
    for (auto const& [layerId, layerInfo] : info.layers_) {
        if (layerInfo->type_ != LayerType::Features) {
            raise(fmt::format(
                "{} only supports feature layers, but `{}` is configured as type `{}`.",
                context,
                layerId,
                nlohmann::json(layerInfo->type_).dump()));
        }
    }
}

void finalizeLoadedInfo(DataSourceInfo& info, std::string const& mapIdOverride)
{
    ensureFeatureLayerInfoOnly(info, "GeoJSON datasource");
    info.maxParallelJobs_ = std::max(info.maxParallelJobs_, 1);
    if (info.stringPoolId_.empty())
        info.stringPoolId_ = generateNodeHexUuid();
    if (!mapIdOverride.empty())
        info.mapId_ = mapIdOverride;
}

[[nodiscard]] DataSourceInfo synthesizeFallbackInfo(std::string const& mapId)
{
    auto fallbackLayerJson = nlohmann::json::parse(R"json(
    {
      "featureTypes": [
        {
          "name": "AnyFeature",
          "uniqueIdCompositions": [
            [
              {"partId": "tileId", "datatype": "I64"},
              {"partId": "featureIndex", "datatype": "U32"}
            ]
          ]
        }
      ]
    })json");

    return DataSourceInfo::fromJson(
        {{"mapId", mapId},
         {"maxParallelJobs", defaultParallelJobs()},
         {"layers", {{"GeoJsonAny", std::move(fallbackLayerJson)}}}});
}

enum class TileIdEncoding
{
    Auto,
    Packed,
    LegacyMapget
};

[[nodiscard]] TileIdEncoding parseTileIdEncoding(std::string const& value)
{
    if (value.empty() || value == "auto")
        return TileIdEncoding::Auto;
    if (value == "packed")
        return TileIdEncoding::Packed;
    if (value == "legacy-mapget")
        return TileIdEncoding::LegacyMapget;
    raise(fmt::format(
        "Unsupported GeoJSON manifest tileIdEncoding `{}`. Expected `auto`, `packed`, or `legacy-mapget`.",
        value));
    return TileIdEncoding::Auto;
}

[[nodiscard]] std::optional<int32_t> tryParsePackedTileId(int64_t value)
{
    if (value < std::numeric_limits<int32_t>::min() ||
        value > std::numeric_limits<int32_t>::max()) {
        return std::nullopt;
    }
    try {
        return TileId::fromValue(static_cast<int32_t>(value)).value();
    }
    catch (std::out_of_range const&) {
        return std::nullopt;
    }
}

[[nodiscard]] int32_t parseConfiguredTileId(
    int64_t value,
    std::string_view context,
    TileIdEncoding encoding,
    bool& convertedLegacyTileId)
{
    if (encoding != TileIdEncoding::LegacyMapget) {
        if (auto packed = tryParsePackedTileId(value))
            return *packed;
        if (encoding == TileIdEncoding::Packed)
            raise(fmt::format("{} contains invalid packed tile id `{}`.", context, value));
    }

    if (encoding != TileIdEncoding::Packed && isLegacyTileId(value)) {
        convertedLegacyTileId = true;
        return legacyTileIdToPacked(value).value();
    }

    raise(fmt::format("{} contains invalid tile id `{}`.", context, value));
    return 0;
}

[[nodiscard]] int32_t parseConfiguredTileId(
    nlohmann::json const& tileIdJson,
    std::string_view context,
    TileIdEncoding encoding,
    bool& convertedLegacyTileId)
{
    if (!tileIdJson.is_number_integer())
        raise(fmt::format("{} tile id must be an integer.", context));
    return parseConfiguredTileId(tileIdJson.get<int64_t>(), context, encoding, convertedLegacyTileId);
}

[[nodiscard]] std::string featureTypeNameForTile(const PartitionFeatureLayer::Ptr& tile)
{
    auto layerInfo = tile->layerInfo();
    auto const producedTypes = layerInfo->layerSchema()->featureTypes();
    if (!producedTypes.empty())
        return producedTypes.front();

    if (layerInfo->layerId_ == "GeoJsonAny")
        return "AnyFeature";
    return layerInfo->layerId_ + "Feature";
}

/** Plan exact-ID candidates from metadata only; secondary-ID translation needs a source-specific
 * resolver. */
std::vector<LocateCandidate>
locateGeoJsonFeature(LocateRequest const& request, DataSourceInfo const& info)
{
    // A datasource must not offer candidates for another map, even when type names overlap.
    if (request.mapId_ != info.mapId_)
        return {};

    std::vector<LocateCandidate> candidates;
    std::string reason =
        "no feature layer declares this feature type/ID; provide matching "
        "dataSourceInfo.layers.<layer>.featureTypes and uniqueIdCompositions";
    for (auto const& [layerId, layer] : info.layers_) {
        if (!layer || layer->type_ != LayerType::Features)
            continue;

        ParsedFeatureId parsed{request.typeId_, request.featureId_};
        // Service normally expands canonical strings, but direct datasource calls support them too.
        if (request.canonicalFeatureId_ &&
            !parseFeatureIdString(*request.canonicalFeatureId_, *layer, parsed))
            continue;
        if (!layer->layerSchema()->producesFeatureType(parsed.typeId_))
            continue;

        auto const composition = layer->matchingFeatureIdCompositionIndex(
            parsed.typeId_,
            castToKeyValueView(parsed.keyValuePairs_),
            false);
        if (!composition) {
            reason = fmt::format(
                "layer '{}' has no matching uniqueIdCompositions entry (check part names, order "
                "and datatypes)",
                layerId);
            continue;
        }
        // A secondary composition describes identity, not how it maps to the stored primary ID.
        if (*composition != 0) {
            reason = fmt::format(
                "layer '{}' matches secondary ID composition {}; GeoJSON metadata supplies no "
                "secondary-to-primary mapping. Use the primary feature ID or a custom datasource "
                "locate resolver",
                layerId,
                *composition);
            continue;
        }

        auto const tilePart = std::find_if(
            parsed.keyValuePairs_.begin(),
            parsed.keyValuePairs_.end(),
            [](auto const& part) { return part.first == "tileId"; });
        if (tilePart == parsed.keyValuePairs_.end() ||
            !std::holds_alternative<int64_t>(tilePart->second)) {
            reason = fmt::format(
                "layer '{}' requires an integer 'tileId' in the actual primary feature ID and "
                "featureTypes[].uniqueIdCompositions[0] (I64 supports signed packed IDs). "
                "No full-source scan is performed; other ID layouts need a custom locate resolver",
                layerId);
            continue;
        }
        auto const rawTileId = std::get<int64_t>(tilePart->second);
        auto packed = tryParsePackedTileId(rawTileId);
        // Old manifests may route to packed tiles while retaining legacy tileId values in feature
        // IDs.
        if (!packed && isLegacyTileId(rawTileId))
            packed = legacyTileIdToPacked(rawTileId).value();
        if (!packed) {
            reason = fmt::format(
                "layer '{}' has invalid tileId {}; expected a signed packed or convertible legacy "
                "mapget tile ID",
                layerId,
                rawTileId);
            continue;
        }

        // Preserve the complete primary ID (including escaped strings and legacy-valued parts).
        // All matching layers are candidates; the service verifies actual feature existence after
        // loading.
        candidates.emplace_back(
            MapPartitionKey{LayerType::Features, info.mapId_, layerId, TileId::fromValue(*packed)},
            formatFeatureIdString(parsed.typeId_, parsed.keyValuePairs_, layer.get()));
    }
    if (candidates.empty())
        log().warn(
            "GeoJSON locate could not route reference {}: {}.",
            request.serialize().dump(),
            reason);
    return candidates;
}

void fillGeoJsonTile(
    const PartitionFeatureLayer::Ptr& tile,
    std::string const& geoJsonBody,
    bool withAttrLayers)
{
    tile->fromJson(
        nlohmann::json::parse(geoJsonBody),
        GeoJsonImportOptions{
            .strict_ = false,
            .fallbackFeatureType_ = featureTypeNameForTile(tile),
            .objectPropertiesAsAttributeLayers_ = withAttrLayers,
        });
}

}  // namespace

namespace mapget::geojsonsource
{

nlohmann::json GeoJsonSource::createLayerInfoJson(const std::string& layerName)
{
    std::string featureTypeName = layerName == "GeoJsonAny" ? "AnyFeature" : layerName + "Feature";
    return nlohmann::json::parse(fmt::format(R"json(
{{
  "featureTypes": [
    {{
      "name": "{}",
      "uniqueIdCompositions": [
        [
          {{
            "partId": "tileId",
            "description": "Mapget Tile ID.",
            "datatype": "I64"
          }},
          {{
            "partId": "featureIndex",
            "description": "Index of the feature within the GeoJSON collection.",
            "datatype": "U32"
          }}
        ]
      ]
    }}
  ]
}})json", featureTypeName));
}

bool GeoJsonSource::parseManifest()
{
    auto manifestPath = std::filesystem::path(inputDir_) / MANIFEST_FILENAME;
    if (!std::filesystem::exists(manifestPath))
        return false;

    try {
        auto manifestJson = loadStructuredDocumentFile(manifestPath.string());
        manifest_.version = manifestJson.value("version", 1);
        auto const tileIdEncoding = parseTileIdEncoding(manifestJson.value("tileIdEncoding", "auto"));
        bool convertedLegacyTileIds = false;

        if (manifestJson.contains("metadata")) {
            auto& meta = manifestJson["metadata"];
            if (meta.contains("name"))
                manifest_.metadata.name = meta["name"].get<std::string>();
            if (meta.contains("description"))
                manifest_.metadata.description = meta["description"].get<std::string>();
            if (meta.contains("source"))
                manifest_.metadata.source = meta["source"].get<std::string>();
            if (meta.contains("created"))
                manifest_.metadata.created = meta["created"].get<std::string>();
            if (meta.contains("author"))
                manifest_.metadata.author = meta["author"].get<std::string>();
            if (meta.contains("license"))
                manifest_.metadata.license = meta["license"].get<std::string>();
        }

        if (manifestJson.contains("index")) {
            auto& index = manifestJson["index"];
            manifest_.defaultLayer = index.value("defaultLayer", "GeoJsonAny");

            if (index.contains("files")) {
                for (auto& [filename, fileInfo] : index["files"].items()) {
                    FileEntry entry;
                    entry.filename = filename;

                    try {
                        if (fileInfo.is_object()) {
                            if (!fileInfo.contains("tileId")) {
                                mapget::log().warn(
                                    "Invalid file entry in manifest for '{}': missing tileId",
                                    filename);
                                continue;
                            }
                            entry.tileId = parseConfiguredTileId(
                                fileInfo.at("tileId"),
                                fmt::format("Manifest entry `{}`", filename),
                                tileIdEncoding,
                                convertedLegacyTileIds);
                            entry.layer = fileInfo.value("layer", std::string{});
                        }
                        else if (fileInfo.is_number()) {
                            entry.tileId = parseConfiguredTileId(
                                fileInfo,
                                fmt::format("Manifest entry `{}`", filename),
                                tileIdEncoding,
                                convertedLegacyTileIds);
                        }
                        else {
                            mapget::log().warn(
                                "Invalid file entry in manifest for '{}': expected object or number",
                                filename);
                            continue;
                        }
                    }
                    catch (const std::exception& e) {
                        mapget::log().warn(
                            "Invalid file entry in manifest for '{}': {}",
                            filename,
                            e.what());
                        continue;
                    }

                    if (entry.layer.empty())
                        entry.layer = manifest_.defaultLayer;

                    auto filePath = std::filesystem::path(inputDir_) / filename;
                    if (!std::filesystem::exists(filePath)) {
                        mapget::log().warn(
                            "File '{}' listed in manifest does not exist, skipping",
                            filename);
                        continue;
                    }

                    manifest_.files.push_back(std::move(entry));
                }
            }
        }

        if (convertedLegacyTileIds) {
            mapget::log().warn(
                "GeoJSON manifest '{}' contains legacy mapget tile IDs; "
                "converted them to signed NDS.Live packed tile IDs. Please rewrite the manifest.",
                manifestPath.string());
        }

        mapget::log().info(
            "Loaded manifest.json with {} file entries",
            manifest_.files.size());
        return true;
    }
    catch (const std::exception& e) {
        mapget::log().error("Failed to parse manifest.json: {}", e.what());
        return false;
    }
}

void GeoJsonSource::initFromManifest()
{
    auto schema = std::make_shared<MapSchema>();
    for (const auto& entry : manifest_.files) {
        layerCoverage_[entry.layer].insert(entry.tileId);
        tileLayerToFile_[{entry.tileId, entry.layer}] = entry.filename;
    }

    for (const auto& [layerName, tileIds] : layerCoverage_) {
        auto layerInfo =
            mapget::LayerInfo::fromJson(createLayerInfoJson(layerName), layerName, schema);
        for (int32_t tileId : tileIds) {
            auto packedTileId = mapget::TileId::fromValue(tileId);
            layerInfo->coverage_.emplace_back(mapget::Coverage{packedTileId, packedTileId, {}});
        }
        info_.layers_.emplace(layerName, std::move(layerInfo));
    }
    schema->finalize();
    info_.setMapSchema(std::move(schema));
}

void GeoJsonSource::initFromDirectory()
{
    const std::string defaultLayer = "GeoJsonAny";
    auto layerInfo = mapget::LayerInfo::fromJson(createLayerInfoJson(defaultLayer), defaultLayer);
    bool convertedLegacyTileIds = false;

    for (const auto& file : std::filesystem::directory_iterator(inputDir_)) {
        if (file.path().extension() != ".geojson")
            continue;

        try {
            auto const stem = file.path().stem().string();
            int64_t rawTileId = 0;
            auto parseResult = std::from_chars(stem.data(), stem.data() + stem.size(), rawTileId, 10);
            if (parseResult.ec != std::errc{} || parseResult.ptr != stem.data() + stem.size())
                throw std::invalid_argument("filename is not a complete integer tile ID");
            auto const tileId = parseConfiguredTileId(
                rawTileId,
                fmt::format("GeoJSON filename `{}`", file.path().filename().string()),
                TileIdEncoding::Auto,
                convertedLegacyTileIds);
            layerCoverage_[defaultLayer].insert(tileId);
            tileLayerToFile_[{tileId, defaultLayer}] = file.path().filename().string();
            auto packedTileId = mapget::TileId::fromValue(tileId);
            layerInfo->coverage_.emplace_back(mapget::Coverage{packedTileId, packedTileId, {}});
        }
        catch (const std::exception&) {
            mapget::log().debug(
                "Skipping file '{}': filename is not a valid tile ID",
                file.path().filename().string());
        }
    }

    if (convertedLegacyTileIds) {
        mapget::log().warn(
            "GeoJsonFolder '{}' contains legacy mapget tile-ID filenames; "
            "converted them to signed NDS.Live packed tile IDs. Please rename the files or add a manifest.",
            inputDir_);
    }

    auto schema = layerInfo->schemaOwner();
    info_.layers_.emplace(defaultLayer, std::move(layerInfo));
    info_.setMapSchema(std::move(schema));
}

GeoJsonSource::GeoJsonSource(
    const std::string& inputDir,
    bool withAttrLayers,
    const std::string& mapId)
    : GeoJsonSource(
        inputDir,
        GeoJsonSourceOptions{
            .withAttrLayers = withAttrLayers,
            .mapId = mapId})
{
}

GeoJsonSource::GeoJsonSource(std::string inputDir, GeoJsonSourceOptions options)
    : inputDir_(std::move(inputDir)),
      withAttrLayers_(options.withAttrLayers),
      tilePathTemplate_(options.tilePathTemplate.empty() ? "{tileId}.geojson" : options.tilePathTemplate)
{
    info_.maxParallelJobs_ = defaultParallelJobs();
    info_.mapId_ = options.mapId.empty() ? mapNameFromUri(inputDir_) : options.mapId;
    info_.stringPoolId_ = generateNodeHexUuid();

    if (auto loadedInfo = loadConfiguredDataSourceInfo(
            options.dataSourceInfoJson,
            options.dataSourceInfoLocation)) {
        info_ = std::move(*loadedInfo);
        finalizeLoadedInfo(info_, options.mapId);
        usesTemplatePaths_ = true;

        if (std::filesystem::exists(std::filesystem::path(inputDir_) / MANIFEST_FILENAME)) {
            mapget::log().info(
                "GeoJsonFolder is using explicit dataSourceInfo; manifest.json in '{}' is ignored.",
                inputDir_);
        }
    }
    else {
        if (!options.tilePathTemplate.empty()) {
            mapget::log().warn(
                "GeoJsonFolder ignores `tilePathTemplate` without explicit dataSourceInfo. "
                "Using manifest or legacy filename discovery instead.");
        }

        hasManifest_ = parseManifest();
        if (hasManifest_) {
            if (manifest_.files.empty()) {
                mapget::log().info(
                    "manifest.json found but has no index/files section - no tiles available");
            }
            initFromManifest();
        }
        else {
            mapget::log().warn(
                "No manifest.json found in '{}'. "
                "Using deprecated legacy mode with filename-based tile ID detection. "
                "Provide `dataSourceInfo` for template-based loading.",
                inputDir_);
            initFromDirectory();
        }
    }

    mapget::log().info(
        "GeoJsonFolder initialized: mapId='{}', layers={}, mode={}",
        info_.mapId_,
        info_.layers_.size(),
        usesTemplatePaths_ ? "template" : hasManifest_ ? "manifest" : "legacy");
    retainedMemoryBytes_ = computeRetainedMemoryBytes();
}

mapget::DataSourceInfo GeoJsonSource::info()
{
    return info_;
}

std::optional<uint64_t> GeoJsonSource::estimatedRetainedMemoryBytes() const
{
    return retainedMemoryBytes_;
}

std::vector<LocateCandidate> GeoJsonSource::locate(LocateRequest const& request)
{
    return locateGeoJsonFeature(request, info_);
}

uint64_t GeoJsonSource::computeRetainedMemoryBytes() const
{
    MemoryUsageBreakdown memory;
    memory.add("object", {sizeof(GeoJsonSource), sizeof(GeoJsonSource)});
    memory.merge("metadata", info_.memoryUsage());
    memory.add("paths", stringMemoryUsage(inputDir_));
    memory.add("paths", stringMemoryUsage(tilePathTemplate_));
    memory.add("manifest-files", vectorMemoryUsage(manifest_.files));
    memory.add("manifest-default-layer", stringMemoryUsage(manifest_.defaultLayer));
    for (auto const& file : manifest_.files) {
        memory.add("manifest-file-strings", stringMemoryUsage(file.filename));
        memory.add("manifest-file-strings", stringMemoryUsage(file.layer));
    }
    auto addOptionalString = [&](std::optional<std::string> const& value) {
        if (value) {
            memory.add("manifest-metadata", stringMemoryUsage(*value));
        }
    };
    addOptionalString(manifest_.metadata.name);
    addOptionalString(manifest_.metadata.description);
    addOptionalString(manifest_.metadata.source);
    addOptionalString(manifest_.metadata.created);
    addOptionalString(manifest_.metadata.author);
    addOptionalString(manifest_.metadata.license);

    memory.add("tile-file-index", {
        tileLayerToFile_.size() * sizeof(decltype(tileLayerToFile_)::value_type),
        tileLayerToFile_.bucket_count() * sizeof(void*) +
            tileLayerToFile_.size() *
                (sizeof(decltype(tileLayerToFile_)::value_type) + 2 * sizeof(void*)),
    });
    for (auto const& [key, filename] : tileLayerToFile_) {
        memory.add("tile-file-index-strings", stringMemoryUsage(key.layer));
        memory.add("tile-file-index-strings", stringMemoryUsage(filename));
    }
    memory.add("coverage-index", {
        layerCoverage_.size() * sizeof(decltype(layerCoverage_)::value_type),
        layerCoverage_.bucket_count() * sizeof(void*) +
            layerCoverage_.size() *
                (sizeof(decltype(layerCoverage_)::value_type) + 2 * sizeof(void*)),
    });
    for (auto const& [layer, tiles] : layerCoverage_) {
        memory.add("coverage-layer-ids", stringMemoryUsage(layer));
        memory.add("coverage-tiles", {
            tiles.size() * sizeof(decltype(tiles)::value_type),
            tiles.bucket_count() * sizeof(void*) +
                tiles.size() * (sizeof(decltype(tiles)::value_type) + 2 * sizeof(void*)),
        });
    }
    return memory.total().allocatedBytes;
}

std::string GeoJsonSource::resolveTilePath(int32_t tileId, std::string_view layerId) const
{
    auto rendered = renderTemplate(tilePathTemplate_, tileId, layerId);
    std::filesystem::path path(rendered);
    if (path.is_absolute())
        return path.string();
    return (std::filesystem::path(inputDir_) / path).string();
}

std::optional<std::string> GeoJsonSource::readTileBody(int32_t tileId, std::string_view layerId) const
{
    const auto readExistingFile = [](std::filesystem::path const& path) -> std::string {
        std::ifstream geojsonFile(path);
        if (!geojsonFile)
            raise(fmt::format("Failed to open GeoJSON file `{}`.", path.string()));

        std::ostringstream buffer;
        buffer << geojsonFile.rdbuf();
        return buffer.str();
    };

    if (usesTemplatePaths_) {
        auto path = resolveTilePath(tileId, layerId);
        std::error_code existsError;
        const auto fileExists = std::filesystem::exists(path, existsError);
        if (existsError) {
            raise(fmt::format("Failed to stat GeoJSON file `{}`: {}", path, existsError.message()));
        }
        if (!fileExists) {
            // Sparse GeoJSON folders commonly omit files for empty tiles.
            // Treat absence as "no features" instead of a datasource error.
            mapget::log().debug(
                "GeoJsonFolder has no file for tile {} in layer '{}' at '{}'.",
                tileId,
                layerId,
                path);
            return std::nullopt;
        }
        return readExistingFile(path);
    }

    TileLayerKey key{tileId, std::string(layerId)};
    auto fileIt = tileLayerToFile_.find(key);
    if (fileIt == tileLayerToFile_.end()) {
        // Manifest/legacy mode only indexes known files. Missing entries mean
        // the layer has no data for this tile, not that loading failed.
        mapget::log().debug(
            "GeoJsonFolder has no registered file for tile {} in layer '{}'.",
            tileId,
            layerId);
        return std::nullopt;
    }

    auto path = std::filesystem::path(inputDir_) / fileIt->second;
    std::error_code existsError;
    const auto fileExists = std::filesystem::exists(path, existsError);
    if (existsError) {
        raise(fmt::format("Failed to stat GeoJSON file `{}`: {}", path.string(), existsError.message()));
    }
    if (!fileExists) {
        // A registered file can disappear while the server is running, e.g. if
        // a folder export is refreshed. Keep sparse/freshening folders quiet.
        mapget::log().debug(
            "GeoJsonFolder registered file for tile {} in layer '{}' no longer exists at '{}'.",
            tileId,
            layerId,
            path.string());
        return std::nullopt;
    }
    return readExistingFile(path);
}

void GeoJsonSource::fill(const mapget::PartitionFeatureLayer::Ptr& tile)
{
    try {
        auto tileBody = readTileBody(tile->tileId().value(), tile->layerInfo()->layerId_);
        if (!tileBody) {
            return;
        }
        fillGeoJsonTile(tile, *tileBody, withAttrLayers_);
    }
    catch (const std::exception& e) {
        tile->setError(e.what());
        mapget::log().error(
            "GeoJsonFolder failed to fill tile {} for layer '{}': {}",
            tile->tileId().value(),
            tile->layerInfo()->layerId_,
            e.what());
    }
}

void GeoJsonSource::fill(mapget::PartitionSourceDataLayer::Ptr const&)
{
    // This datasource only serves feature tiles.
}

struct GeoJsonEndpointSource::Impl
{
    struct ClientPool
    {
        std::vector<drogon::HttpClientPtr> clients;
        std::size_t nextClient = 0;
    };

    explicit Impl(int clientCount)
        : clientCount_(std::max(clientCount, 1))
    {
        loopThread_ = std::make_unique<trantor::EventLoopThread>("GeoJsonEndpointSource");
        loopThread_->run();
    }

    [[nodiscard]] drogon::HttpClientPtr acquireClient(std::string const& origin)
    {
        std::lock_guard lock(mutex_);
        auto& pool = pools_[origin];
        if (pool.clients.empty()) {
            pool.clients.reserve(clientCount_);
            for (int i = 0; i < clientCount_; ++i) {
                pool.clients.push_back(drogon::HttpClient::newHttpClient(origin, loopThread_->getLoop()));
            }
        }
        auto client = pool.clients[pool.nextClient % pool.clients.size()];
        ++pool.nextClient;
        return client;
    }

    int clientCount_ = 1;
    std::unique_ptr<trantor::EventLoopThread> loopThread_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, ClientPool> pools_;
};

GeoJsonEndpointSource::GeoJsonEndpointSource(GeoJsonEndpointSourceOptions options)
    : baseUrl_(trimmed(options.baseUrl)),
      tileUrlTemplate_(options.tileUrlTemplate.empty() ? "{tileId}.geojson" : options.tileUrlTemplate),
      withAttrLayers_(options.withAttrLayers),
      fetchText_(std::move(options.fetchText))
{
    if (baseUrl_.empty())
        raise("GeoJsonEndpoint requires a non-empty `baseUrl`.");

    info_.maxParallelJobs_ = defaultParallelJobs();
    info_.mapId_ = options.mapId.empty() ? mapNameFromUri(baseUrl_) : options.mapId;
    info_.stringPoolId_ = generateNodeHexUuid();

    if (auto loadedInfo = loadConfiguredDataSourceInfo(
            options.dataSourceInfoJson,
            options.dataSourceInfoLocation,
            fetchText_)) {
        info_ = std::move(*loadedInfo);
        finalizeLoadedInfo(info_, options.mapId);
    }
    else {
        info_ = synthesizeFallbackInfo(info_.mapId_);
        if (!options.mapId.empty())
            info_.mapId_ = options.mapId;

        mapget::log().warn(
            "No `dataSourceInfo` configured for GeoJsonEndpoint '{}'. "
            "Only `GeoJsonAny` will be advertised, coverage stays empty, "
            "and conversion will run in best-effort mode.",
            baseUrl_);
    }

    impl_ = std::make_unique<Impl>(std::max(info_.maxParallelJobs_, 1));
    baselineRetainedMemoryBytes_ = computeBaselineRetainedMemoryBytes();

    mapget::log().info(
        "GeoJsonEndpoint initialized: mapId='{}', layers={}, baseUrl='{}'",
        info_.mapId_,
        info_.layers_.size(),
        baseUrl_);
}

GeoJsonEndpointSource::~GeoJsonEndpointSource() = default;

std::vector<LocateCandidate> GeoJsonEndpointSource::locate(LocateRequest const& request)
{
    return locateGeoJsonFeature(request, info_);
}

mapget::DataSourceInfo GeoJsonEndpointSource::info()
{
    return info_;
}

std::optional<uint64_t> GeoJsonEndpointSource::estimatedRetainedMemoryBytes() const
{
    auto bytes = baselineRetainedMemoryBytes_;
    if (!impl_) {
        return bytes;
    }

    MemoryUsageBreakdown dynamicMemory;
    std::lock_guard lock(impl_->mutex_);
    dynamicMemory.add("http-client-pools", {
        impl_->pools_.size() * sizeof(decltype(impl_->pools_)::value_type),
        impl_->pools_.bucket_count() * sizeof(void*) +
            impl_->pools_.size() *
                (sizeof(decltype(impl_->pools_)::value_type) + 2 * sizeof(void*)),
    });
    for (auto const& [origin, pool] : impl_->pools_) {
        dynamicMemory.add("http-origins", stringMemoryUsage(origin));
        dynamicMemory.add("http-client-handles", vectorMemoryUsage(pool.clients));
    }
    return bytes + dynamicMemory.total().allocatedBytes;
}

uint64_t GeoJsonEndpointSource::computeBaselineRetainedMemoryBytes() const
{
    MemoryUsageBreakdown memory;
    memory.add("object", {sizeof(GeoJsonEndpointSource), sizeof(GeoJsonEndpointSource)});
    memory.merge("metadata", info_.memoryUsage());
    memory.add("endpoint-strings", stringMemoryUsage(baseUrl_));
    memory.add("endpoint-strings", stringMemoryUsage(tileUrlTemplate_));
    if (impl_) {
        memory.add("http-state", {sizeof(Impl), sizeof(Impl)});
    }
    // Drogon client/event-loop internals remain opaque; this is deliberately a
    // lower-bound estimate rather than an allocator-level claim.
    return memory.total().allocatedBytes;
}

std::string GeoJsonEndpointSource::renderTileUrl(int32_t tileId, std::string_view layerId) const
{
    auto rendered = renderTemplate(tileUrlTemplate_, tileId, layerId, baseUrl_);
    if (looksLikeHttpUrl(rendered))
        return rendered;
    return joinUrlPrefixAndPath(baseUrl_, rendered);
}

std::string GeoJsonEndpointSource::fetchTileBody(int32_t tileId, std::string_view layerId) const
{
    auto url = renderTileUrl(tileId, layerId);
    if (fetchText_)
        return decodeFetchedGeoJson(fetchText_(url));

    auto parsedUrl = splitHttpUrl(url);
    auto client = impl_->acquireClient(parsedUrl.origin);

    auto request = drogon::HttpRequest::newHttpRequest();
    request->setMethod(drogon::Get);
    request->setPath(parsedUrl.pathAndQuery);
    request->addHeader("Accept-Encoding", "gzip");

    auto [result, response] = client->sendRequest(request);
    if (result != drogon::ReqResult::Ok || !response) {
        raise(fmt::format(
            "Failed to fetch tile `{}` for layer `{}` from `{}`: [{}]",
            tileId,
            layerId,
            url,
            drogon::to_string_view(result)));
    }
    if (static_cast<int>(response->statusCode()) >= 300) {
        raise(fmt::format(
            "Failed to fetch tile `{}` for layer `{}` from `{}`: HTTP {}",
            tileId,
            layerId,
            url,
            static_cast<int>(response->statusCode())));
    }

    auto decodedBody = decodeResponseBody(response);
    if (!decodedBody) {
        raise(fmt::format(
            "Failed to decode tile response for `{}` / `{}` from `{}`.",
            tileId,
            layerId,
            url));
    }
    return *decodedBody;
}

void GeoJsonEndpointSource::fill(const mapget::PartitionFeatureLayer::Ptr& tile)
{
    try {
        fillGeoJsonTile(
            tile,
            fetchTileBody(tile->tileId().value(), tile->layerInfo()->layerId_),
            withAttrLayers_);
    }
    catch (const std::exception& e) {
        tile->setError(e.what());
        mapget::log().error(
            "GeoJsonEndpoint failed to fill tile {} for layer '{}': {}",
            tile->tileId().value(),
            tile->layerInfo()->layerId_,
            e.what());
    }
}

void GeoJsonEndpointSource::fill(mapget::PartitionSourceDataLayer::Ptr const&)
{
    // This datasource only serves feature tiles.
}

}  // namespace mapget::geojsonsource
