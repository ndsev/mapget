#pragma once

#include "mapget/detail/http-server.h"
#include "mapget/http-service/mcp-config.h"
#include "mapget/http-service/proxy-auth.h"
#include "mapget/model/featurelayer.h"
#include "mapget/model/stream.h"
#include "mapget/service/service.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

namespace mapget::detail
{
class TilesWsSession;
}

namespace mapget
{

/**
 * Configuration for HttpService
 */
struct HttpServiceConfig
{
    /** Subscribe to configuration changes and reconcile datasource workers when enabled. */
    bool watchConfig = false;

    /** Successful nonempty payload fallback, after tile/datasource TTLs; zero means no expiry. */
    std::chrono::milliseconds defaultTtl{0};

    /** Failed-payload lifetime cap; zero disables expiry, source overrides take precedence. */
    std::chrono::milliseconds errorTileTtl = Service::DEFAULT_ERROR_TILE_TTL;

    /** Successful-empty source lifetime cap; zero disables expiry, source overrides win. */
    std::chrono::milliseconds emptyTileTtl = Service::DEFAULT_EMPTY_TILE_TTL;

    /** Maximum number of jobs executing across the homogeneous service worker pool. */
    size_t workerCount = Service::defaultWorkerCount();

    /** Enable POST /cache/reset. Disabled by default. */
    bool cacheResetEnabled = false;

    /** Global caller gate for cache reset; required whenever the endpoint is enabled. */
    AuthHeaderRegexMap cacheResetAuthHeaderAlternatives;

    /** Enable the /location endpoint and initialize the configured lookup backend. */
    bool locationLookupEnabled = true;

    /** Optional SQLite database path for /location; defaults beside the mapget binary module. */
    std::optional<std::filesystem::path> locationDatabasePath;

    /** Server-side cap for accepted /location limit values. */
    uint32_t locationResultMaxLimit = 50;

    /** Explicit, restart-scoped MCP opt-in and trust settings; disabled by default. */
    McpConfig mcp;

    /** Verified datasource claims from an explicitly trusted authenticating reverse proxy. */
    ProxyAuthentication proxyAuth;

    /**
     * Period between glibc allocator trims which return unused heap pages to the OS.
     *
     * A periodic worker covers datasource initialization and interactive traffic,
     * neither of which necessarily completes a REST response. Zero disables it.
     * Ignored when jemalloc is active: its own background workers handle purging.
     */
#if defined(__linux__) && defined(__GLIBC__)
    std::chrono::seconds memoryTrimPeriod{10};
#else
    std::chrono::seconds memoryTrimPeriod{0};
#endif
};

/**
 * HTTP/WebSocket boundary around Service: registers public routes and owns the
 * request executors, transport sessions and optional MCP endpoint. Construction
 * initializes service state; inherited go() starts the listener.
 */
class HttpService : public HttpServer, public Service
{
public:
    explicit HttpService(
        Cache::Ptr cache = std::make_shared<MemCache>(),
        const HttpServiceConfig& config = HttpServiceConfig{});
    ~HttpService() override;

protected:
    void setup(drogon::HttpAppFramework& app) override;

private:
    friend class detail::TilesWsSession;
    friend struct InteractiveControlTest;

    /** Two control workers prevent a long reconciliation from blocking every session. */
    static constexpr size_t INTERACTIVE_CONTROL_THREAD_COUNT = 2;

    /** Queue one interactive reconciliation away from Drogon's I/O threads. */
    [[nodiscard]] bool enqueueInteractiveControlTask(std::function<void()> task);

    struct Impl;
    friend struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace mapget
