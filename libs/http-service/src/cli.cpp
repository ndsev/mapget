#include "cli.h"
#include "http-client.h"
#include "http-service.h"
#include "mapget/log.h"

#include "mapget/http-datasource/datasource-client.h"
#include "mapget/service/config.h"
#include "mapget/service/memcache.h"
#include "mapget/service/nullcache.h"
#include "mapget/service/sqlitecache.h"

#include "geojsonsource/geojsonsource.h"
#include "gridsource/gridsource.h"

#include <yaml-cpp/yaml.h>
#include <CLI/CLI.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <nlohmann/json.hpp>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#elif __APPLE__
#include <mach-o/dyld.h>
#elif __linux__
#include <unistd.h>
#endif

namespace mapget
{

namespace
{

[[nodiscard]] bool isHttpHeaderTokenChar(unsigned char character)
{
    if (character > 0x7f) {
        return false;
    }
    if (std::isalnum(character)) {
        return true;
    }
    switch (character) {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case 0x60:
    case '|':
    case '~':
        return true;
    default:
        return false;
    }
}

[[nodiscard]] AuthHeaderRegexMap parseCacheResetAuthHeaderAlternatives(
    std::vector<std::string> const& configuredAlternatives)
{
    AuthHeaderRegexMap alternatives;
    for (auto const& configured : configuredAlternatives) {
        auto const separator = configured.find('=');
        if (separator == std::string::npos || separator == 0) {
            raise(
                "Each --cache-reset-auth-header value must use HEADER=REGEX syntax.");
        }

        auto header = configured.substr(0, separator);
        if (!std::ranges::all_of(
                header,
                [](unsigned char character) {
                    return isHttpHeaderTokenChar(character);
                }))
        {
            raise(fmt::format(
                "Invalid cache-reset auth header name: {}.",
                header));
        }

        try {
            if (!addAuthHeaderRegexMatchOption(
                    alternatives,
                    header,
                    std::regex(configured.substr(separator + 1))))
            {
                raise(fmt::format(
                    "Duplicate cache-reset auth header name: {}.",
                    header));
            }
        }
        catch (std::regex_error const& error) {
            raise(fmt::format(
                "Invalid regular expression for cache-reset auth header {}: {}",
                header,
                error.what()));
        }
    }
    return alternatives;
}

nlohmann::json dataSourceHostSchema()
{
    return {
        {"type", "object"},
        {"properties",
         {{"url",
           {{"type", "string"},
            {"title", "URL"},
            {"description", "Host:port for the remote datasource server."}}}}},
        {"required", nlohmann::json::array({"url"})},
        {"additionalProperties", false}};
}

nlohmann::json dataSourceProcessSchema()
{
    return {
        {"type", "object"},
        {"properties",
         {{"cmd",
           {{"type", "string"},
            {"title", "Command"},
            {"description", "Command line to start the datasource process."}}}}},
        {"required", nlohmann::json::array({"cmd"})},
        {"additionalProperties", false}};
}

nlohmann::json gridDataSourceSchema()
{
    const nlohmann::json trafficSchema = {
        {"type", "object"},
        {"properties", {
            {"roadLayer", {
                {"type", "string"},
                {"minLength", 1},
                {"description", "Enabled non-traffic line layer whose roads are sampled."}}},
            {"tileLevel", {
                {"type", "integer"}, {"minimum", 13}, {"maximum", 15}, {"default", 13}}},
            {"updateIntervalSeconds", {
                {"type", "integer"}, {"minimum", 1}, {"maximum", 60}, {"default", 5}}},
            {"seed", {
                {"type", "integer"}, {"minimum", 0}, {"maximum", 4294967295ULL}, {"default", 0}}}}},
        {"required", nlohmann::json::array({"roadLayer"})},
        {"additionalProperties", false}};

    const nlohmann::json geometrySchema = {
        {"type", "object"},
        {"properties", {
            {"type", {{"type", "string"}, {"enum", nlohmann::json::array({"point", "line", "polygon", "mesh"})}}},
            {"density", {{"type", "number"}}},
            {"complexity", {{"type", "integer"}}},
            {"curvature", {{"type", "number"}}},
            {"sizeRange", {{"type", "array"}, {"minItems", 2}, {"maxItems", 2}}},
            {"aspectRatio", {{"type", "array"}, {"minItems", 2}, {"maxItems", 2}}},
            {"avoidBuildings", {{"type", "boolean"}}},
            {"minBuildingDistance", {{"type", "number"}}}}},
        {"additionalProperties", true}};

    const nlohmann::json layerSchema = {
        {"type", "object"},
        {"properties", {
            {"name", {{"type", "string"}}},
            {"enabled", {{"type", "boolean"}, {"default", true}}},
            {"featureType", {{"type", "string"}}},
            {"kind", {{"type", "string"}, {"enum", nlohmann::json::array({"auto", "traffic"})}, {"default", "auto"}}},
            {"geometry", geometrySchema},
            {"attributes", {{"type", "object"}}},
            {"relations", {{"type", "array"}}},
            {"traffic", trafficSchema}}},
        {"oneOf", nlohmann::json::array({
            nlohmann::json{
                {"properties", {{"kind", {{"const", "auto"}}}}},
                {"not", {{"required", nlohmann::json::array({"traffic"})}}}},
            nlohmann::json{
                {"required", nlohmann::json::array({"name", "featureType", "kind", "traffic"})},
                {"properties", {
                    {"name", {{"type", "string"}, {"minLength", 1}}},
                    {"featureType", {{"type", "string"}, {"minLength", 1}}},
                    {"kind", {{"const", "traffic"}}},
                    {"geometry", {
                        {"type", "object"},
                        {"properties", {{"type", {{"const", "line"}}}}},
                        {"additionalProperties", false}}}}},
                {"not", {{"anyOf", nlohmann::json::array({
                    nlohmann::json{{"required", nlohmann::json::array({"attributes"})}},
                    nlohmann::json{{"required", nlohmann::json::array({"relations"})}}
                })}}}}
        })},
        {"additionalProperties", true}};

    return {
        {"type", "object"},
        {"properties",
         {{"mapId", {{"type", "string"}, {"title", "Map ID"}}},
          {"spatialCoherence", {{"type", "boolean"}}},
          {"collisionGridSize", {{"type", "number"}}},
          {"layers", {{"type", "array"}, {"items", layerSchema}}}}},
        {"additionalProperties", true}};
}

nlohmann::json geoJsonFolderSchema()
{
    return {
        {"type", "object"},
        {"properties",
         {{"folder",
           {{"type", "string"},
            {"title", "Folder"},
            {"description", "Path to a folder containing GeoJSON tiles."}}},
          {"mapId",
           {{"type", "string"},
            {"title", "Map ID"},
            {"description", "Custom map identifier. If not provided, derived from folder path."}}},
          {"withAttrLayers",
           {{"type", "boolean"},
            {"title", "With Attribute Layers"},
            {"description",
             "Convert nested GeoJSON property objects to mapget attribute layers. Default: true."},
            {"default", true}}},
          {"tilePathTemplate",
           {{"type", "string"},
            {"title", "Tile Path Template"},
            {"description",
             "Relative path template used with explicit dataSourceInfo, e.g. "
             "`{layerId}/{tileId}.geojson`."}}},
          {"dataSourceInfo",
           {{"title", "Datasource Info"},
            {"description",
             "Inline datasource info object, local YAML/JSON file path, or HTTP(S) URL."},
            {"oneOf",
             nlohmann::json::array(
                 {nlohmann::json{{"type", "string"}}, nlohmann::json{{"type", "object"}}})}}}}},
        {"required", nlohmann::json::array({"folder"})},
        {"additionalProperties", false}};
}

nlohmann::json geoJsonEndpointSchema()
{
    return {
        {"type", "object"},
        {"properties",
         {{"baseUrl",
           {{"type", "string"},
            {"title", "Base URL"},
            {"description", "Base HTTP(S) URL used to fetch GeoJSON tiles."}}},
          {"mapId",
           {{"type", "string"},
            {"title", "Map ID"},
            {"description", "Custom map identifier. If not provided, derived from the baseUrl."}}},
          {"withAttrLayers",
           {{"type", "boolean"},
            {"title", "With Attribute Layers"},
            {"description",
             "Convert nested GeoJSON property objects to mapget attribute layers. Default: true."},
            {"default", true}}},
          {"tileUrlTemplate",
           {{"type", "string"},
            {"title", "Tile URL Template"},
            {"description",
             "URL or relative path template used to fetch tiles, e.g. "
             "`{layerId}/{tileId}.geojson`."}}},
          {"dataSourceInfo",
           {{"title", "Datasource Info"},
            {"description",
             "Inline datasource info object, local YAML/JSON file path, or HTTP(S) URL."},
            {"oneOf",
             nlohmann::json::array(
                 {nlohmann::json{{"type", "string"}}, nlohmann::json{{"type", "object"}}})}}}}},
        {"required", nlohmann::json::array({"baseUrl"})},
        {"additionalProperties", false}};
}

[[nodiscard]] bool looksLikeHttpUrl(std::string_view value)
{
    static constexpr char cleartextScheme[] = {'h', 't', 't', 'p', '\0'};
    static constexpr char tlsScheme[] = {'h', 't', 't', 'p', 's', '\0'};
    constexpr std::string_view delimiter = "://";
    auto hasScheme = [&](std::string_view scheme)
    {
        return value.size() > scheme.size() + delimiter.size() &&
            value.compare(0, scheme.size(), scheme) == 0 &&
            value.compare(scheme.size(), delimiter.size(), delimiter) == 0;
    };
    return hasScheme({cleartextScheme, 4}) || hasScheme({tlsScheme, 5});
}

[[nodiscard]] std::string trimCopy(std::string value)
{
    auto isWhitespace = [](unsigned char ch)
    {
        return std::isspace(ch) != 0;
    };
    value.erase(
        value.begin(),
        std::find_if(
            value.begin(),
            value.end(),
            [&](char ch) { return !isWhitespace(static_cast<unsigned char>(ch)); }));
    value.erase(
        std::find_if(
            value.rbegin(),
            value.rend(),
            [&](char ch) { return !isWhitespace(static_cast<unsigned char>(ch)); })
            .base(),
        value.end());
    return value;
}

[[nodiscard]] std::filesystem::path configDirectory()
{
    if (auto configPath = DataSourceConfigService::get().getConfigFilePath()) {
        return std::filesystem::path(*configPath).parent_path();
    }
    return std::filesystem::current_path();
}

/** Accept inline metadata or resolve a local reference relative to the config file. */
void applyStructuredDocumentOption(
    const YAML::Node& config,
    std::optional<nlohmann::json>& inlineJsonOut,
    std::string& locationOut)
{
    if (!config) {
        return;
    }

    if (config.IsMap() || config.IsSequence()) {
        inlineJsonOut = yamlToJson(config, false);
        return;
    }

    if (!config.IsScalar()) {
        throw std::runtime_error("`dataSourceInfo` must be a mapping or scalar string.");
    }

    auto value = trimCopy(config.as<std::string>());
    if (value.empty()) {
        return;
    }

    if (value.front() == '{' || value.front() == '[') {
        inlineJsonOut = parseStructuredDocument(value, "inline dataSourceInfo");
        return;
    }

    if (looksLikeHttpUrl(value)) {
        locationOut = value;
        return;
    }

    auto path = std::filesystem::path(value);
    if (path.is_relative())
        path = configDirectory() / path;
    locationOut = path.lexically_normal().string();
}

[[nodiscard]] geojsonsource::GeoJsonSourceOptions makeGeoJsonFolderOptions(YAML::Node const& config)
{
    geojsonsource::GeoJsonSourceOptions options;
    if (auto withAttributeLayersNode = config["withAttrLayers"])
        options.withAttrLayers = withAttributeLayersNode.as<bool>();
    if (auto mapIdNode = config["mapId"])
        options.mapId = mapIdNode.as<std::string>();
    if (auto tilePathTemplateNode = config["tilePathTemplate"])
        options.tilePathTemplate = tilePathTemplateNode.as<std::string>();
    applyStructuredDocumentOption(
        config["dataSourceInfo"],
        options.dataSourceInfoJson,
        options.dataSourceInfoLocation);
    return options;
}

[[nodiscard]] geojsonsource::GeoJsonEndpointSourceOptions
makeGeoJsonEndpointOptions(YAML::Node const& config)
{
    geojsonsource::GeoJsonEndpointSourceOptions options;
    if (auto baseUrlNode = config["baseUrl"])
        options.baseUrl = baseUrlNode.as<std::string>();
    if (auto withAttributeLayersNode = config["withAttrLayers"])
        options.withAttrLayers = withAttributeLayersNode.as<bool>();
    if (auto mapIdNode = config["mapId"])
        options.mapId = mapIdNode.as<std::string>();
    if (auto tileUrlTemplateNode = config["tileUrlTemplate"])
        options.tileUrlTemplate = tileUrlTemplateNode.as<std::string>();
    applyStructuredDocumentOption(
        config["dataSourceInfo"],
        options.dataSourceInfoJson,
        options.dataSourceInfoLocation);
    return options;
}

class ConfigYAML : public CLI::Config
{
public:
    std::string to_config(const CLI::App* app, bool defaultAlso, bool, std::string) const override
    {
        std::string config_path = app->get_config_ptr() && *app->get_config_ptr() ?
            app->get_config_ptr()->as<std::string>() :
            "config.yaml";
        std::ifstream ifs(config_path);
        YAML::Node root = ifs ? YAML::Load(ifs) : YAML::Node();

        // Regenerate only mapget CLI settings, preserving unrelated top-level sections.
        auto mapgetNode = root["mapget"] = YAML::Node(YAML::NodeType::Map);

        toYaml(mapgetNode, app, defaultAlso);

        std::stringstream ss;
        ss << root;
        return ss.str();
    }

    void toYaml(YAML::Node root, const CLI::App* app, bool defaultAlso) const
    {
        for (const CLI::Option* opt : app->get_options({})) {
            if (!opt->get_lnames().empty() && opt->get_configurable()) {
                std::string name = opt->get_lnames()[0];

                if (opt->get_type_size() != 0) {
                    if (opt->count() == 1)
                        root[name] = opt->results().at(0);
                    else if (opt->count() > 0)
                        root[name] = opt->results();
                    else if (defaultAlso && !opt->get_default_str().empty())
                        root[name] = opt->get_default_str();
                }
                else if (opt->count()) {
                    root[name] = opt->count() > 1 ? YAML::Node(opt->count()) : YAML::Node(true);
                }
                else {
                    root[name] = defaultAlso ? YAML::Node(false) : YAML::Node();
                }
            }
        }

        for (const CLI::App* subcom : app->get_subcommands({}))
            toYaml(root[subcom->get_name()], subcom, defaultAlso);
    }

    std::vector<CLI::ConfigItem> from_config(std::istream& input) const override
    {
        try {
            YAML::Node root = YAML::Load(input);
            YAML::Node mapgetNode = root["mapget"];
            return mapgetNode ? fromYaml(mapgetNode) : std::vector<CLI::ConfigItem>();
        }
        catch (YAML::ParserException const& e) {
            raise(fmt::format("Failed to parse config file! Error: {}", e.what()));
        }
    }

    [[nodiscard]] std::vector<CLI::ConfigItem> fromYaml(
        const YAML::Node& node,
        const std::string& name = "",
        const std::vector<std::string>& prefix = {}) const
    {
        std::vector<CLI::ConfigItem> results;

        if (node.IsMap()) {
            for (const auto& item : node) {
                auto copy_prefix = prefix;
                if (!name.empty()) {
                    copy_prefix.push_back(name);
                }
                auto sub_results = fromYaml(item.second, item.first.as<std::string>(), copy_prefix);
                results.insert(results.end(), sub_results.begin(), sub_results.end());
            }
        }
        else if (!name.empty()) {
            CLI::ConfigItem& res = results.emplace_back();
            res.name = name;
            res.parents = prefix;
            if (node.IsScalar()) {
                res.inputs = {node.as<std::string>()};
            }
            else if (node.IsSequence()) {
                for (const auto& val : node) {
                    res.inputs.push_back(val.as<std::string>());
                }
            }
        }

        return results;
    }
};

void registerDefaultDatasourceTypes(GeoJsonEndpointTextFetcher geoJsonEndpointTextFetcher)
{
    auto& service = DataSourceConfigService::get();
    service.registerDataSourceType(
        "DataSourceHost",
        [](YAML::Node const& config, DataSourceInitContext& context) -> DataSource::Ptr
        {
            if (auto url = config["url"])
                return RemoteDataSource::fromHostPort(url.as<std::string>(), context.isCancelled);
            else
                throw std::runtime_error("Missing `url` field.");
        },
        dataSourceHostSchema());
    service.registerDataSourceType(
        "DataSourceProcess",
        [](YAML::Node const& config) -> DataSource::Ptr
        {
            if (auto cmd = config["cmd"])
                return std::make_shared<RemoteDataSourceProcess>(cmd.as<std::string>());
            else
                throw std::runtime_error("Missing `cmd` field.");
        },
        dataSourceProcessSchema());
    service.registerDataSourceType(
        "GridDataSource",
        [](YAML::Node const& config) -> DataSource::Ptr
        { return std::make_shared<gridsource::GridDataSource>(config); },
        gridDataSourceSchema());
    service.registerDataSourceType(
        "GeoJsonFolder",
        [](YAML::Node const& config) -> DataSource::Ptr
        {
            if (auto folder = config["folder"]) {
                return std::make_shared<geojsonsource::GeoJsonSource>(
                    folder.as<std::string>(),
                    makeGeoJsonFolderOptions(config));
            }
            throw std::runtime_error("Missing `folder` field.");
        },
        geoJsonFolderSchema());
    service.registerDataSourceType(
        "GeoJsonEndpoint",
        [fetchText = std::move(geoJsonEndpointTextFetcher)](YAML::Node const& config) -> DataSource::Ptr
        {
            auto options = makeGeoJsonEndpointOptions(config);
            if (options.baseUrl.empty())
                throw std::runtime_error("Missing `baseUrl` field.");
            options.fetchText = fetchText;
            return std::make_shared<geojsonsource::GeoJsonEndpointSource>(std::move(options));
        },
        geoJsonEndpointSchema());
}

void loadConfigSchemaPatch(const std::string& schemaPath)
{
    namespace fs = std::filesystem;
    try {
        if (fs::exists(schemaPath)) {
            std::ifstream in(schemaPath);
            nlohmann::json extra;
            in >> extra;
            DataSourceConfigService::get().setDataSourceConfigSchemaPatch(extra);
        }
    }
    catch (const std::exception& e) {
        log().warn("Failed to initialize schema: {}", e.what());
    }
}

bool isPostConfigEndpointEnabled_ = false;
bool isGetConfigEndpointEnabled_ = true;
}  // namespace

struct ServeCommand
{
    std::string host_ = "0.0.0.0";
    int port_ = 0;
    uint32_t waitMs_ = HttpServer::DefaultStartupWaitMs;
    std::vector<std::string> datasourceHosts_;
    std::vector<std::string> datasourceExecutables_;
    std::string cacheType_;
    std::string cachePath_;
    int64_t cacheMaxTiles_ = 1024;
    std::optional<uint64_t> cacheMaxBytes_;
    bool clearCache_ = false;
    bool allowPostConfigEndpoint_ = false;
    bool noGetConfigEndpoint_ = false;
    bool allowCacheReset_ = false;
    std::vector<std::string> cacheResetAuthHeaders_;
    std::string webapp_;
    std::vector<std::string> staticMounts_;
    int64_t ttlSeconds_ = 0;
    int64_t errorTileTtlSeconds_ = Service::DEFAULT_ERROR_TILE_TTL.count();
    int64_t emptyTileTtlSeconds_ = Service::DEFAULT_EMPTY_TILE_TTL.count();
    size_t workerCount_ = Service::defaultWorkerCount();
    uint64_t memoryTrimPeriodSeconds_ =
        static_cast<uint64_t>(HttpServiceConfig{}.memoryTrimPeriod.count());
    bool noLocation_ = false;
    std::string locationDbPath_;
    McpConfig mcp_;
    ProxyAuthentication proxyAuth_;
    int64_t locationMaxLimit_ = HttpServiceConfig{}.locationResultMaxLimit;
    ServeStartedCallback startedCallback_;
    GeoJsonEndpointTextFetcher geoJsonEndpointTextFetcher_;
    CLI::App& app_;

    ServeCommand(CLI::App& app, ServeStartedCallback startedCallback,
                 GeoJsonEndpointTextFetcher geoJsonEndpointTextFetcher)
        : startedCallback_(std::move(startedCallback)),
          geoJsonEndpointTextFetcher_(std::move(geoJsonEndpointTextFetcher)), app_(app)
    {
        auto serveCmd = app.add_subcommand("serve", "Starts the server.");
        serveCmd
            ->add_option(
                "--host",
                host_,
                "Local address to bind the server to. Default is 0.0.0.0 (all IPv4 interfaces).")
            ->default_val(host_);
        serveCmd->add_option("-p,--port", port_, "Port to start the server on. Default is 0.")
            ->default_val("0");
        serveCmd
            ->add_option(
                "--wait-ms",
                waitMs_,
                "Maximum milliseconds to wait for the HTTP listener to start.")
            ->default_val(waitMs_);
        CLI::deprecate_option(
            serveCmd->add_option(
                "-d,--datasource-host",
                datasourceHosts_,
                "This option is deprecated. Use a config file instead!. "
                "Data sources in format <host:port>. Can be specified multiple times."),
            "--config <yaml-file>");
        CLI::deprecate_option(
            serveCmd->add_option(
                "-e,--datasource-exe",
                datasourceExecutables_,
                "This option is deprecated. Use a config file instead!. "
                "Data source executable paths, including arguments. "
                "Can be specified multiple times."),
            "--config <yaml-file>");
        serveCmd
            ->add_option(
                "-c,--cache-type",
                cacheType_,
                "From [memory|persistent|none], default memory. 'persistent' uses SQLite for "
                "disk-based caching, 'none' disables caching.")
            ->default_val("memory");
        serveCmd
            ->add_option(
                "--cache-dir",
                cachePath_,
                "Path to store persistent cache (SQLite DB file).")
            ->default_val("mapget-cache");
        serveCmd->add_option("--cache-max-tiles", cacheMaxTiles_, "0 for unlimited, default 1024.")
            ->default_val(1024);
        serveCmd->add_option(
            "--cache-max-bytes",
            cacheMaxBytes_,
            "Maximum serialized tile bytes retained by the memory cache (0 for unlimited). "
            "Defaults to cache-max-tiles multiplied by 512 KiB.");
        serveCmd
            ->add_option(
                "--clear-cache",
                clearCache_,
                "Clear existing persistent cache at startup.")
            ->default_val(false);
        serveCmd
            ->add_option(
                "--ttl",
                ttlSeconds_,
                "Default TTL for successful nonempty source tiles in seconds (0 = infinite).")
            ->default_val(ttlSeconds_);
        serveCmd
            ->add_option(
                "--error-tile-ttl",
                errorTileTtlSeconds_,
                "Maximum TTL for failed tiles in seconds (0 disables expiry-based retries).")
            ->default_val(errorTileTtlSeconds_);
        serveCmd
            ->add_option(
                "--empty-tile-ttl",
                emptyTileTtlSeconds_,
                "Maximum TTL for successful empty source tiles in seconds (0 disables expiry-based "
                "retries).")
            ->default_val(emptyTileTtlSeconds_);
        serveCmd
            ->add_option(
                "--worker-count",
                workerCount_,
                "Maximum number of tile-loading and derived-evaluation jobs executing across the "
                "service.")
            ->default_val(workerCount_);
        serveCmd->add_option(
            "-w,--webapp",
            webapp_,
            "Serve a static web application, in the format [<url-scope>:]<filesystem-path>.");
        serveCmd->add_option(
            "--static-mount",
            staticMounts_,
            "Serve an additional static filesystem mount, in the format "
            "[<url-scope>:]<filesystem-path>. Can be specified multiple times.");
        serveCmd->add_flag(
            "--allow-post-config",
            allowPostConfigEndpoint_,
            "Allow configuration writes through /config (datasource POST and registered-field PATCH).");
        serveCmd->add_flag(
            "--no-get-config",
            noGetConfigEndpoint_,
            "Disable the GET /config datasource model endpoint.");
        serveCmd->add_flag(
            "--allow-cache-reset",
            allowCacheReset_,
            "Allow the guarded POST /cache/reset endpoint.");
        serveCmd->add_option(
            "--cache-reset-auth-header",
            cacheResetAuthHeaders_,
            "Required HEADER=REGEX authorization alternative for cache reset. Can be specified "
            "multiple times.");
        serveCmd
            ->add_option(
                "--memory-trim-period-seconds",
                memoryTrimPeriodSeconds_,
                "Seconds between periodic allocator trims which return unused heap pages to the OS "
                "(0=disabled). Only effective with glibc on Linux; jemalloc uses background "
                "purging.")
            ->default_val(memoryTrimPeriodSeconds_);
        serveCmd->add_option(
            "--location-db",
            locationDbPath_,
            "Path to a prepared WOF location database. Defaults to mapget-places.sqlite next to "
            "the "
            "mapget binary module.");
        serveCmd
            ->add_option(
                "--location-max-limit",
                locationMaxLimit_,
                "Maximum accepted /location result limit. Default 50.")
            ->default_val(locationMaxLimit_);
        serveCmd->add_flag("--no-location", noLocation_, "Disable the /location endpoint.");
        mcp_.addOptions(*serveCmd);
        proxyAuth_.addOptions(*serveCmd);
        serveCmd->callback([this]() { serve(); });
    }

    void serve()
    {
        auto config = app_.get_config_ptr();
        if (mcp_.mode != McpConfig::Mode::Off) {
            auto* serveCmd = app_.get_subcommand("serve");
            auto const& commandLineOptions = serveCmd->parse_order();
            if (config && *config &&
                std::find(
                    commandLineOptions.begin(),
                    commandLineOptions.end(),
                    serveCmd->get_option("--mcp-help-docs")) == commandLineOptions.end())
            {
                for (auto& path : mcp_.helpDocs)
                    if (path.is_relative())
                        path = std::filesystem::absolute(config->as<std::string>()).parent_path() /
                            path;
            }
            for (auto const& [path, name] :
                 {std::pair{&mcp_.catalogPath, "--mcp-catalog"},
                  std::pair{&mcp_.jwksFile, "--mcp-jwks-file"}})
            {
                // CLI paths belong to the caller's cwd; YAML paths belong to that config file.
                // CLI11's parse_order excludes options read from configuration.
                if (!path->empty() && path->is_relative() && config && *config &&
                    std::find(
                        commandLineOptions.begin(),
                        commandLineOptions.end(),
                        serveCmd->get_option(name)) == commandLineOptions.end())
                {
                    *path = std::filesystem::absolute(config->as<std::string>()).parent_path() /
                        *path;
                }
            }
            auto const webRoot = webapp_.empty() ?
                std::nullopt :
                HttpServer::fileSystemMountRoot(webapp_);
            mcp_.resolveDefaults(host_, port_, webRoot.value_or(std::filesystem::path{}));
            mcp_.validate();
        }
        if (host_.empty()) {
            raise("Host must not be empty.");
        }
        if (waitMs_ == 0) {
            raise("Server startup wait must be at least 1 ms.");
        }
        if (ttlSeconds_ < 0) {
            raise("TTL must not be negative.");
        }
        if (errorTileTtlSeconds_ < 0 ||
            errorTileTtlSeconds_ >
                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::milliseconds::max())
                    .count())
        {
            raise("Error tile TTL must be non-negative and fit a millisecond duration.");
        }
        if (emptyTileTtlSeconds_ < 0 ||
            emptyTileTtlSeconds_ >
                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::milliseconds::max())
                    .count())
        {
            raise("Empty tile TTL must be non-negative and fit a millisecond duration.");
        }
        if (workerCount_ == 0) {
            raise("Worker count must be greater than zero.");
        }
        if (cacheMaxTiles_ < 0 ||
            static_cast<uint64_t>(cacheMaxTiles_) > std::numeric_limits<uint32_t>::max())
        {
            raise("Cache tile limit must fit an unsigned 32-bit integer.");
        }
        if (locationMaxLimit_ < 1) {
            raise("Location max limit must be at least 1.");
        }
        auto cacheResetAuthHeaderAlternatives =
            parseCacheResetAuthHeaderAlternatives(
                cacheResetAuthHeaders_);
        if (allowCacheReset_ &&
            cacheResetAuthHeaderAlternatives.empty())
        {
            raise(
                "--allow-cache-reset requires at least one --cache-reset-auth-header value.");
        }
        setPostConfigEndpointEnabled(allowPostConfigEndpoint_);
        setGetConfigEndpointEnabled(!noGetConfigEndpoint_);
        log().info("Starting server on {}:{}.", host_, port_);
        log().info("Service worker cap: {}.", workerCount_);

        auto const cacheMaxTiles = static_cast<uint32_t>(cacheMaxTiles_);
        auto const cacheMaxBytes =
            cacheMaxBytes_.value_or(MemCache::defaultMaxCachedBytes(cacheMaxTiles));
        std::shared_ptr<Cache> cache;
        if (cacheType_ == "rocksdb") {
            log().warn(
                "RocksDB cache support has been removed. Please use '--cache-type persistent' "
                "instead, "
                "which now uses SQLite for persistent caching. The '--cache-type rocksdb' option "
                "will be "
                "removed in a future version. Falling back to persistent cache using SQLite.");
            cacheType_ = "persistent";
        }

        if (cacheType_ == "persistent") {
            log().info("Initializing persistent SQLite cache.");
            if (cacheMaxBytes_) {
                log().warn(
                    "--cache-max-bytes applies only to the in-memory cache and is ignored for "
                    "persistent caching.");
            }
            cache = std::make_shared<SQLiteCache>(cacheMaxTiles, cachePath_, clearCache_);
        }
        else if (cacheType_ == "memory") {
            log().info("Initializing in-memory cache.");
            cache = std::make_shared<MemCache>(cacheMaxTiles, cacheMaxBytes);
        }
        else if (cacheType_ == "none") {
            log().info("Running without cache - all requests will go directly to data sources.");
            cache = std::make_shared<NullCache>();
        }
        else {
            raise(fmt::format("Cache type {} not supported!", cacheType_));
        }

        HttpServiceConfig httpConfig;
        httpConfig.watchConfig = config && *config;
        httpConfig.defaultTtl = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::seconds(ttlSeconds_));
        httpConfig.errorTileTtl = std::chrono::seconds(errorTileTtlSeconds_);
        httpConfig.emptyTileTtl = std::chrono::seconds(emptyTileTtlSeconds_);
        httpConfig.workerCount = workerCount_;
        httpConfig.memoryTrimPeriod = std::chrono::seconds(memoryTrimPeriodSeconds_);
        httpConfig.cacheResetEnabled = allowCacheReset_;
        httpConfig.cacheResetAuthHeaderAlternatives =
            std::move(cacheResetAuthHeaderAlternatives);
        httpConfig.locationLookupEnabled = !noLocation_;
        httpConfig.locationResultMaxLimit = static_cast<uint32_t>(locationMaxLimit_);
        if (!locationDbPath_.empty()) {
            httpConfig.locationDatabasePath = std::filesystem::path(locationDbPath_);
        }
        httpConfig.mcp = mcp_;
        httpConfig.proxyAuth = proxyAuth_;

        // HttpService will subscribe to DataSourceConfigService.
        HttpService srv(cache, httpConfig);

        if (config && *config) {
            // Register factories and schemas now; constructing datasource instances
            // waits until the listener is bound.
            registerDefaultDatasourceTypes(std::move(geoJsonEndpointTextFetcher_));
            loadConfigSchemaPatch(getPathToSchemaPatch());
        }

        if (!webapp_.empty()) {
            log().info("Webapp: {}", webapp_);
            if (!srv.mountFileSystem(webapp_)) {
                log().error("  ...failed to mount!");
                raise("Failed to mount webapp filesystem path.");
            }
        }

        if (!staticMounts_.empty()) {
            for (auto const& staticMount : staticMounts_) {
                log().info("Static mount: {}", staticMount);
                if (!srv.mountFileSystem(staticMount)) {
                    log().error("  ...failed to mount!");
                    raise("Failed to mount static filesystem path.");
                }
            }
        }

        // Trantor terminates the process directly when listener binding fails.
        // Bind before launching datasource threads or child processes so that
        // this failure cannot race their teardown against global destruction.
        srv.go(host_, port_, waitMs_);

        if (config && *config) {
            DataSourceConfigService::get().loadConfig(config->as<std::string>());
        }

        if (!datasourceHosts_.empty()) {
            for (auto& ds : datasourceHosts_) {
                try {
                    srv.add(RemoteDataSource::fromHostPort(ds));
                }
                catch (std::exception const& e) {
                    log().error("  ...failed: {}", e.what());
                }
            }
        }

        if (!datasourceExecutables_.empty()) {
            for (auto& ds : datasourceExecutables_) {
                log().info("Launching datasource exe: {}", ds);
                try {
                    srv.add(std::make_shared<RemoteDataSourceProcess>(ds));
                }
                catch (std::exception const& e) {
                    log().error("  ...failed: {}", e.what());
                }
            }
        }

        if (startedCallback_) {
            startedCallback_(host_, srv.port());
        }
        srv.waitForSignal();
    }
};

struct FetchCommand
{
    std::string server_, map_, layer_;
    std::vector<uint64_t> tiles_;
    bool mute_ = false;
    bool noCompression_ = false;

    explicit FetchCommand(CLI::App& app)
    {
        auto fetchCmd = app.add_subcommand("fetch", "Connects to the server to fetch tiles.");
        fetchCmd->add_option("-s,--server", server_, "Server to connect to in format <host:port>.")
            ->required();
        fetchCmd->add_option("-m,--map", map_, "Map to retrieve.")->required();
        fetchCmd->add_option("-l,--layer", layer_, "Layer of the map to retrieve.")->required();
        fetchCmd->add_option("--mute", mute_, "Mute the actual tile GeoJSON output.");
        fetchCmd->add_option(
            "--no-compression",
            noCompression_,
            "Disable gzip compression for responses.");
        fetchCmd
            ->add_option(
                "-t,--tile",
                tiles_,
                "Tile of the map to retrieve. Can be specified multiple times.")
            ->required();
        fetchCmd->callback([this]() { fetch(); });
    }

    void fetch()
    {
        if (log().level() <= spdlog::level::debug) {
            // Skips building the tile list string if it will not be logged.
            std::string tileList;
            for (auto& tile : tiles_) {
                tileList += std::to_string(tile) + " ";
            }
            log().debug(
                "Connecting client to server {} for map {} and layer {} with tiles: {}",
                server_,
                map_,
                layer_,
                tileList);
        }

        auto delimiterPos = server_.find(':');
        std::string host = server_.substr(0, delimiterPos);
        int port = std::stoi(server_.substr(delimiterPos + 1, server_.size()));

        mapget::HttpClient cli(host, port, {}, !noCompression_);
        auto request = std::make_shared<LayerTilesRequest>(
            map_,
            layer_,
            [&]
            {
                std::vector<PartitionId> ids;
                for (auto value : tiles_)
                    ids.push_back(PartitionId::fromJson({{"kind", "tile"}, {"id", value}}));
                return ids;
            }());
        auto fn = [this](auto const& tile)
        {
            if (!mute_)
                std::cout << tile->toServiceJson().dump() << std::endl;
            if (tile->error())
                raise(fmt::format("Tile {}: {}", tile->id().toString(), *tile->error()));
        };
        request->onFeatureLayer(fn);
        request->onSourceDataLayer(fn);
        cli.request(request)->wait();

        if (request->getStatus() == RequestStatus::NoDataSource)
            raise("Failed to fetch sources: no matching data source.");
        if (request->getStatus() == RequestStatus::Aborted)
            raise("Failed to fetch sources: request aborted.");
    }
};

std::string pathToSchema = "";

int runFromCommandLine(
    std::vector<std::string> args,
    bool requireSubcommand,
    std::function<void(CLI::App&)> additionalCommandLineSetupFun,
    ServeStartedCallback serveStartedCallback,
    GeoJsonEndpointTextFetcher geoJsonEndpointTextFetcher)
{
    CLI::App app{"A client/server application for map data retrieval."};
    // YAML options need the same typo protection as CLI arguments, especially trust settings.
    // ConfigYAML reads only the mapget section; datasource/frontend keys are unaffected.
    app.allow_config_extras(CLI::config_extras_mode::error);
    std::string log_level_;

    app.add_option(
           "--log-level",
           log_level_,
           "From [trace|debug|info|warn|error|critical], overrides MAPGET_LOG_LEVEL.")
        ->default_val("");
    app.set_config(
        "--config",
        "",
        "Optional path to a file with configuration arguments for mapget.");
    app.add_option(
        "--config-schema",
        pathToSchema,
        "Optional path to a file with configuration schema amendments for mapget.");
    app.config_formatter(std::make_shared<ConfigYAML>());

    if (requireSubcommand)
        app.require_subcommand(1);

    if (!log_level_.empty()) {
        mapget::setLogLevel(log_level_, log());
    }

    ServeCommand serveCommand(app, std::move(serveStartedCallback), std::move(geoJsonEndpointTextFetcher));
    FetchCommand fetchCommand(app);

    if (additionalCommandLineSetupFun) {
        additionalCommandLineSetupFun(app);
    }

    try {
        std::reverse(args.begin(), args.end());
        app.parse(std::move(args));
    }
    catch (const CLI::ParseError& e) {
        return app.exit(e);
    }
    catch (std::exception const& e) {
        // Invalid startup settings are CLI errors, not unhandled exceptions in native embedders.
        log().error("{}", e.what());
        return 1;
    }
    return 0;
}

bool isPostConfigEndpointEnabled()
{
    return isPostConfigEndpointEnabled_;
}

bool isGetConfigEndpointEnabled()
{
    return isGetConfigEndpointEnabled_;
}

void setPostConfigEndpointEnabled(bool enabled)
{
    isPostConfigEndpointEnabled_ = enabled;
}

void setGetConfigEndpointEnabled(bool enabled)
{
    isGetConfigEndpointEnabled_ = enabled;
}

const std::string& getPathToSchemaPatch()
{
    return pathToSchema;
}

void setPathToSchema(const std::string& path)
{
    pathToSchema = path;
}

}  // namespace mapget
