#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <tuple>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
// Drogon uses Winsock 2; prevent windows.h from importing legacy winsock.h first.
#include <winsock2.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <drogon/HttpAppFramework.h>
#include <drogon/HttpClient.h>
#include <drogon/HttpRequest.h>
#include <drogon/WebSocketClient.h>
#include <trantor/net/EventLoopThread.h>

#include "process.hpp"

#include "mapget/http-datasource/datasource-client.h"
#include "mapget/http-service/cli.h"
#include "mapget/http-service/http-client.h"
#include "mapget/http-service/http-service.h"
#include "mapget/log.h"
#include "mapget/model/info.h"
#include "mapget/model/stream.h"
#include "mapget/service/config.h"

#include "nlohmann/json.hpp"

#include "../../libs/http-service/src/tiles-ws-controller.h"
#include "../../libs/http-service/src/tiles-request-json.h"
#include "shape-point-lane-fixture.h"
#include "test-http-service-fixture.h"
#include "utility.h"

namespace mapget
{
/** Hold the control lane, not any datasource worker or network event loop. */
struct InteractiveControlTest
{
    static std::promise<void> pause(HttpService& service)
    {
        std::promise<void> release;
        auto resume = release.get_future().share();
        for (size_t i = 0; i < service.INTERACTIVE_CONTROL_THREAD_COUNT; ++i) {
            REQUIRE(service.enqueueInteractiveControlTask([resume] { resume.wait(); }));
        }
        // Destruction on assertion failure also wakes every waiter (broken promise).
        return release;
    }
};
}  // namespace mapget

using namespace mapget;
namespace fs = std::filesystem;

namespace
{


constexpr int32_t kHttpTileIdValue = 131073;
constexpr int32_t kSecondHttpTileIdValue = 131076;
constexpr int32_t kThirdHttpTileIdValue = 131077;
constexpr int32_t kRelationSourceTileIdValue =
    kSecondHttpTileIdValue;
constexpr int32_t kRelationTargetTileIdValue =
    kThirdHttpTileIdValue;

class CountingRemoteDataSource final
    : public RemoteDataSource
{
public:
    using RemoteDataSource::RemoteDataSource;

    PartitionLayer::Ptr
    get(MapPartitionKey const& key,
        Cache::Ptr& cache,
        DataSourceInfo const& info,
        PartitionLayer::LoadStateCallback callback = {},
        TileCancellationCheck const& isCancelled = {}) override
    {
        {
            std::lock_guard lock(mutex_);
            ++getCalls_[key];
        }
        return RemoteDataSource::get(
            key,
            cache,
            info,
            std::move(callback), isCancelled);
    }

    [[nodiscard]] size_t getCalls(MapPartitionKey const& key) const
    {
        std::lock_guard lock(mutex_);
        auto found = getCalls_.find(key);
        return found == getCalls_.end()
            ? 0
            : found->second;
    }

private:
    mutable std::mutex mutex_;
    std::map<MapPartitionKey, size_t> getCalls_;
};

/** Produces empty finite-lifetime tiles for interactive handoff tests. */
class ExpiringInteractiveDataSource final : public DataSource
{
public:
    /** Construct the isolated synthetic map/layer metadata. */
    ExpiringInteractiveDataSource()
        : info_(DataSourceInfo::fromJson(nlohmann::json::parse(R"({
            "stringPoolId": "expiring-interactive-pool",
            "mapId": "ExpiringInteractiveMap",
            "maxParallelJobs": 1,
            "layers": {
                "ExpiringLayer": {
                    "type": "Features",
                    "featureTypes": []
                }
            }
        })")))
    {
    }

    /** Return the synthetic datasource metadata. */
    DataSourceInfo info() override { return info_; }

    /** Stamp one tile with a short positive semantic lifetime. */
    void fill(PartitionFeatureLayer::Ptr const& tile) override
    {
        ++fillCount_;
        tile->setTimestamp(std::chrono::system_clock::now());
        tile->setTtl(std::chrono::seconds(4));
    }

    /** Reject unsupported source-data requests. */
    void fill(PartitionSourceDataLayer::Ptr const&) override
    {
        throw std::runtime_error("ExpiringInteractiveDataSource has no source-data layer");
    }

    /** Return the number of actual datasource refreshes. */
    [[nodiscard]] size_t fillCount() const { return fillCount_; }

private:
    DataSourceInfo info_;
    std::atomic_size_t fillCount_ = 0;
};

/** Blocks individual tile fills so active interactive ownership can be reconciled deterministically. */
class BlockingInteractiveDataSource final : public DataSource
{
public:
    /** Construct isolated metadata with enough source concurrency for overlap tests. */
    explicit BlockingInteractiveDataSource(
        std::string mapId = "BlockingInteractiveMap", bool completeCoverage = false)
        : info_(DataSourceInfo::fromJson(nlohmann::json{
              {"stringPoolId", mapId + "-pool"},
              {"mapId", mapId},
              {"maxParallelJobs", 3},
              {"layers",
               {{"BlockingLayer",
                 {
                     {"type", "Features"},
                     {"featureTypes", nlohmann::json::array()},
                 }}}},
          }))
    {
        if (completeCoverage) {
            auto layer = info_.layers_.at("BlockingLayer");
            layer->coverageComplete_ = true;
            layer->coverage_ = {{TileId::fromValue(kHttpTileIdValue), TileId::fromValue(kHttpTileIdValue), {}}};
        }
    }

    /** Return the synthetic datasource metadata. */
    DataSourceInfo info() override { return info_; }

    /** Hold one source call until the test releases all active fills. */
    void fill(PartitionFeatureLayer::Ptr const& tile) override
    {
        std::unique_lock lock(mutex_);
        ++fillCounts_[tile->tileId()];
        started_.insert(tile->tileId());
        stateChanged_.notify_all();
        stateChanged_.wait(lock, [this, &tile] { return released_ || releasedTiles_.contains(tile->tileId()); });
    }

    /** Reject unsupported source-data requests. */
    void fill(PartitionSourceDataLayer::Ptr const&) override
    {
        throw std::runtime_error("BlockingInteractiveDataSource has no source-data layer");
    }

    /** Wait until every requested tile has entered its datasource call. */
    [[nodiscard]] bool
    waitForStarted(std::set<PartitionId> const& tileIds, std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(mutex_);
        return stateChanged_.wait_for(
            lock,
            timeout,
            [&]
            {
                return std::ranges::all_of(
                    tileIds,
                    [&](PartitionId tileId) { return started_.contains(tileId); });
            });
    }

    /** Return how often one tile reached the datasource. */
    [[nodiscard]] size_t fillCount(TileId tileId) const
    {
        std::lock_guard lock(mutex_);
        auto const found = fillCounts_.find(tileId);
        return found == fillCounts_.end() ? 0 : found->second;
    }

    /** Release selected fills while keeping other requests in flight. */
    void release(std::set<PartitionId> const& tileIds)
    {
        {
            std::lock_guard lock(mutex_);
            releasedTiles_.insert(tileIds.begin(), tileIds.end());
        }
        stateChanged_.notify_all();
    }

    /** Release every currently blocked datasource call. */
    void releaseAll()
    {
        {
            std::lock_guard lock(mutex_);
            released_ = true;
        }
        stateChanged_.notify_all();
    }

private:
    DataSourceInfo info_;
    mutable std::mutex mutex_;
    std::condition_variable stateChanged_;
    std::map<PartitionId, size_t> fillCounts_;
    std::set<PartitionId> started_;
    std::set<PartitionId> releasedTiles_;
    bool released_ = false;
};

class SyncHttpClient
{
public:
    SyncHttpClient(std::string host, uint16_t port)
    {
        loopThread_ = std::make_unique<trantor::EventLoopThread>("MapgetTestHttpClient");
        loopThread_->run();

        client_ = drogon::HttpClient::newHttpClient(
            fmt::format("http://{}:{}/", host, port),
            loopThread_->getLoop());
    }

    std::pair<drogon::ReqResult, drogon::HttpResponsePtr>
    get(std::string path,
        std::vector<std::pair<std::string, std::string>> headers = {},
        std::vector<std::pair<std::string, std::string>> parameters = {})
    {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath(std::move(path));
        for (auto const& [key, value] : headers) {
            req->addHeader(key, value);
        }
        for (auto const& [key, value] : parameters)
            req->setParameter(key, value);
        return client_->sendRequest(req);
    }

    std::pair<drogon::ReqResult, drogon::HttpResponsePtr> postJson(
        std::string path,
        std::string body,
        std::vector<std::pair<std::string, std::string>> headers = {})
    {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Post);
        req->setPath(std::move(path));
        req->setContentTypeCode(drogon::CT_APPLICATION_JSON);
        for (auto const& [key, value] : headers) {
            req->addHeader(key, value);
        }
        req->setBody(std::move(body));
        return client_->sendRequest(req);
    }

    /** Sends one registered-field JSON PATCH with optional optimistic-concurrency headers. */
    std::pair<drogon::ReqResult, drogon::HttpResponsePtr> patchJson(
        std::string path,
        std::string body,
        std::vector<std::pair<std::string, std::string>> headers = {})
    {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Patch);
        req->setPath(std::move(path));
        req->setContentTypeCode(drogon::CT_APPLICATION_JSON);
        for (auto const& [key, value] : headers) {
            req->addHeader(key, value);
        }
        req->setBody(std::move(body));
        return client_->sendRequest(req);
    }

    /** Sends one plain-text PUT request to exercise writable static mounts. */
    std::pair<drogon::ReqResult, drogon::HttpResponsePtr> putText(
        std::string path,
        std::string body)
    {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Put);
        req->setPath(std::move(path));
        req->setContentTypeCode(drogon::CT_TEXT_PLAIN);
        req->setBody(std::move(body));
        return client_->sendRequest(req);
    }

    /** Sends one JSON PUT with optional optimistic-concurrency headers. */
    std::pair<drogon::ReqResult, drogon::HttpResponsePtr> putJson(
        std::string path,
        std::string body,
        std::vector<std::pair<std::string, std::string>> headers = {})
    {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Put);
        req->setPath(std::move(path));
        req->setContentTypeCode(drogon::CT_APPLICATION_JSON);
        for (auto const& [key, value] : headers) {
            req->addHeader(key, value);
        }
        req->setBody(std::move(body));
        return client_->sendRequest(req);
    }

private:
    std::unique_ptr<trantor::EventLoopThread> loopThread_;
    drogon::HttpClientPtr client_;
};

class WsTilesClient
{
public:
    WsTilesClient(
        uint16_t port,
        std::shared_ptr<LayerInfo> layerInfo,
        bool requireFeatureLayer = true,
        std::string pullPath = "/interactive/payload")
        : pullClient_("127.0.0.1", port),
          layerInfo_(std::move(layerInfo)),
          requireFeatureLayer_(requireFeatureLayer),
          pullPath_(std::move(pullPath)),
          reader_(
              [this](auto&&, auto&&) { return layerInfo_; },
              [this](auto&& tile) {
                  if (requireFeatureLayer_ && tile->id().layer_ != LayerType::Features) {
                      setError("Unexpected tile layer type");
                      return;
                  }
                  if (auto subset = std::dynamic_pointer_cast<PartitionSubsetLayer>(tile)) {
                      std::lock_guard lock(mutex_);
                      lastSubset_ = std::move(subset);
                  }
                  receivedTileCount_.fetch_add(1, std::memory_order_relaxed);
                  cv_.notify_all();
              })
    {
        loopThread_ = std::make_unique<trantor::EventLoopThread>("MapgetTestWsClient");
        loopThread_->run();

        client_ = drogon::WebSocketClient::newWebSocketClient(
            fmt::format("ws://127.0.0.1:{}", port),
            loopThread_->getLoop());

        client_->setMessageHandler(
            [this](std::string&& msg,
                   const drogon::WebSocketClientPtr&,
                   const drogon::WebSocketMessageType& msgType) {
                if (msgType != drogon::WebSocketMessageType::Binary) {
                    return;
                }
                handleBinaryMessage(std::move(msg));
            });
    }

    bool connect(bool sendAuthHeader, std::string_view path = "/interactive")
    {
        auto connectReq = drogon::HttpRequest::newHttpRequest();
        connectReq->setMethod(drogon::Get);
        connectReq->setPath(std::string(path));
        if (sendAuthHeader) {
            connectReq->addHeader("X-USER-ROLE", "Tropico-Viewer");
        }

        std::promise<drogon::ReqResult> connectPromise;
        auto connectFuture = connectPromise.get_future();
        client_->connectToServer(
            connectReq,
            [&connectPromise](
                drogon::ReqResult result,
                const drogon::HttpResponsePtr&,
                const drogon::WebSocketClientPtr&) { connectPromise.set_value(result); });

        if (connectFuture.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            return false;
        }
        return connectFuture.get() == drogon::ReqResult::Ok;
    }

    drogon::WebSocketConnectionPtr connection() const { return client_->getConnection(); }

    void send(std::string_view payload)
    {
        auto conn = connection();
        if (conn && conn->connected()) {
            conn->send(std::string(payload), drogon::WebSocketMessageType::Text);
        }
    }

    [[nodiscard]] bool waitForDone(std::chrono::seconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            auto allDone = false;
            {
                std::lock_guard lock(mutex_);
                if (!error_.empty()) {
                    return true;
                }
                allDone = lastStatus_.has_value() && lastStatus_->value("allDone", false);
            }

            const auto remainingMs = static_cast<int64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
            if (remainingMs <= 0) {
                break;
            }

            const auto id = clientId();
            if (!id.empty()) {
                // The WS status can arrive before the long-poll payload has
                // been drained. After allDone, wait for one empty payload poll
                // so tile-count assertions do not race the binary stream.
                const auto waitCapMs = allDone ? 100 : 1000;
                const auto waitMs = std::clamp<int64_t>(remainingMs, 1, waitCapMs);
                const auto [result, resp] = pullClient_.get(fmt::format(
                    "{}?clientId={}&waitMs={}&maxBytes={}",
                    pullPath_,
                    id,
                    waitMs,
                    64 * 1024 * 1024));

                if (result != drogon::ReqResult::Ok || !resp) {
                    setError("Failed to pull next tile frame");
                    return true;
                }

                if (resp->statusCode() == drogon::k200OK) {
                    try {
                        std::lock_guard readerLock(readerMutex_);
                        reader_.read(std::string(resp->body()));
                    }
                    catch (const std::exception& e) {
                        setError(std::string("Failed to parse pulled tile stream: ") + e.what());
                        return true;
                    }
                }
                else if (resp->statusCode() == drogon::k204NoContent) {
                    if (allDone) {
                        return true;
                    }
                    continue;
                }
                else if (resp->statusCode() == drogon::k410Gone) {
                    setError("Tiles pull session closed");
                    return true;
                }
                else {
                    setError(fmt::format("Unexpected {} response status: {}", pullPath_, static_cast<int>(resp->statusCode())));
                    return true;
                }

                continue;
            }

            if (allDone) {
                return true;
            }

            std::unique_lock lock(mutex_);
            cv_.wait_for(
                lock,
                std::chrono::milliseconds(std::min<int64_t>(remainingMs, 50)),
                [this]
                {
                    return !error_.empty() || !clientId_.empty() ||
                        (lastStatus_.has_value() && lastStatus_->value("allDone", false));
                });
        }

        std::lock_guard lock(mutex_);
        return !error_.empty() || (lastStatus_.has_value() && lastStatus_->value("allDone", false));
    }

    void resetStatus()
    {
        std::lock_guard lock(mutex_);
        lastStatus_.reset();
        statusHistory_.clear();
        error_.clear();
    }

    void resetTileCount() { receivedTileCount_.store(0, std::memory_order_relaxed); }

    /** Drain payloads until at least the requested number of tile frames arrives. */
    [[nodiscard]] bool waitForTileCount(
        int expected,
        std::chrono::milliseconds timeout)
    {
        auto const deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (receivedTileCount() >= expected || !error().empty()) {
                return receivedTileCount() >= expected;
            }
            auto const id = clientId();
            if (id.empty()) {
                std::unique_lock lock(mutex_);
                cv_.wait_for(lock, std::chrono::milliseconds(20));
                continue;
            }
            auto const remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            auto const waitMs = std::clamp<int64_t>(remaining.count(), 1, 100);
            auto const [result, resp] = pullClient_.get(fmt::format(
                "{}?clientId={}&waitMs={}&maxBytes={}",
                pullPath_,
                id,
                waitMs,
                64 * 1024 * 1024));
            if (result != drogon::ReqResult::Ok || !resp) {
                setError("Failed to pull tile frame");
                return false;
            }
            if (resp->statusCode() == drogon::k200OK) {
                try {
                    std::lock_guard readerLock(readerMutex_);
                    reader_.read(std::string(resp->body()));
                }
                catch (std::exception const& e) {
                    setError(std::string("Failed to parse tile stream: ") + e.what());
                    return false;
                }
            }
            else if (resp->statusCode() != drogon::k204NoContent) {
                setError(fmt::format(
                    "Unexpected payload response status: {}",
                    static_cast<int>(resp->statusCode())));
                return false;
            }
        }
        return receivedTileCount() >= expected;
    }

    [[nodiscard]] bool waitForStatus(std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(
            lock,
            timeout,
            [this] { return !error_.empty() || lastStatus_.has_value(); });
    }

    /** Observe every status frame, including an obsolete frame following completion. */
    std::vector<nlohmann::json> waitForStatuses(size_t count, std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(mutex_);
        cv_.wait_for(lock, timeout, [&] { return !error_.empty() || statusHistory_.size() >= count; });
        return statusHistory_;
    }

    /** Observe one request by id without draining payloads (a deliberately slow consumer). */
    std::optional<nlohmann::json> waitForRequestStatus(uint64_t id)
    {
        std::unique_lock lock(mutex_);
        auto find = [&]
        {
            return std::ranges::find_if(
                statusHistory_,
                [id](auto const& status) { return status.value("requestId", uint64_t{}) == id; });
        };
        if (!cv_.wait_for(
                lock,
                std::chrono::seconds(5),
                [&] { return find() != statusHistory_.end(); }))
            return std::nullopt;
        return *find();
    }

    /** Return the hard limits actually advertised on this socket. */
    nlohmann::json requestWindow() const
    {
        std::lock_guard lock(mutex_);
        return requestWindow_;
    }

    std::optional<nlohmann::json> lastStatus() const
    {
        std::lock_guard lock(mutex_);
        return lastStatus_;
    }

    std::optional<nlohmann::json> waitForActionControl(std::chrono::seconds timeout)
    {
        std::unique_lock lock(mutex_);
        cv_.wait_for(
            lock,
            timeout,
            [this] { return !error_.empty() || lastActionControl_.has_value(); });
        return lastActionControl_;
    }

    std::string error() const
    {
        std::lock_guard lock(mutex_);
        return error_;
    }

    /** Copy the opaque connection identifier without racing websocket callbacks. */
    std::string clientId() const
    {
        std::lock_guard lock(mutex_);
        return clientId_;
    }

    /** Wait for identity negotiation without issuing a tile request. */
    bool waitForClientId(std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(mutex_);
        return cv_.wait_for(lock, timeout, [this] { return !clientId_.empty(); });
    }

    PartitionSubsetLayer::Ptr lastSubset() const
    {
        std::lock_guard lock(mutex_);
        return lastSubset_;
    }

    int receivedTileCount() const { return receivedTileCount_.load(std::memory_order_relaxed); }

    void stop() { client_->stop(); }

private:
    void handleBinaryMessage(std::string&& msg)
    {
        TileLayerStream::MessageType type = TileLayerStream::MessageType::None;
        uint32_t payloadSize = 0;
        size_t headerBytes = 0;
        auto bytes = std::span<const uint8_t>{
            reinterpret_cast<const uint8_t*>(msg.data()),
            msg.size()};
        if (!TileLayerStream::Reader::readMessageHeader(bytes, type, payloadSize, &headerBytes)) {
            setError("Failed to read stream message header");
            return;
        }
        if (bytes.size() < headerBytes + payloadSize) {
            setError("Invalid stream message size");
            return;
        }

        if (type == TileLayerStream::MessageType::Status ||
            type == TileLayerStream::MessageType::ActionControl)
        {
            auto payload = std::string_view{
                msg.data() + static_cast<std::ptrdiff_t>(headerBytes),
                payloadSize};
            try {
                auto parsed = nlohmann::json::parse(payload);
                {
                    std::lock_guard lock(mutex_);
                    if (type == TileLayerStream::MessageType::Status) {
                        statusHistory_.push_back(parsed);
                        lastStatus_ = std::move(parsed);
                    }
                    else
                        lastActionControl_ = std::move(parsed);
                }
                cv_.notify_all();
            }
            catch (const std::exception& e) {
                setError(std::string("Failed to parse status JSON: ") + e.what());
            }
            return;
        }

        if (type == TileLayerStream::MessageType::RequestContext) {
            auto payload = std::string_view{
                msg.data() + static_cast<std::ptrdiff_t>(headerBytes),
                payloadSize};
            try {
                auto parsed = nlohmann::json::parse(payload);
                if (parsed.contains("clientId") && parsed["clientId"].is_string()) {
                    {
                        std::lock_guard lock(mutex_);
                        clientId_ = parsed["clientId"].get<std::string>();
                        requestWindow_ = parsed.value("requestWindow", nlohmann::json::object());
                    }
                    cv_.notify_all();
                }
                else {
                    setError("Request-context must carry a UUID string clientId");
                }
            }
            catch (const std::exception& e) {
                setError(std::string("Failed to parse request-context JSON: ") + e.what());
            }
            return;
        }

        try {
            std::lock_guard readerLock(readerMutex_);
            reader_.read(msg);
        }
        catch (const std::exception& e) {
            setError(std::string("Failed to parse tile stream: ") + e.what());
        }
    }

    void setError(std::string message)
    {
        {
            std::lock_guard lock(mutex_);
            error_ = std::move(message);
        }
        cv_.notify_all();
    }

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::optional<nlohmann::json> lastStatus_;
    PartitionSubsetLayer::Ptr lastSubset_;
    std::vector<nlohmann::json> statusHistory_;
    std::optional<nlohmann::json> lastActionControl_;
    std::string error_;
    std::mutex readerMutex_;
    std::atomic_int receivedTileCount_{0};
    std::string clientId_;
    nlohmann::json requestWindow_;
    std::unique_ptr<trantor::EventLoopThread> loopThread_;
    drogon::WebSocketClientPtr client_;
    SyncHttpClient pullClient_;
    std::shared_ptr<LayerInfo> layerInfo_;
    bool requireFeatureLayer_{true};
    std::string pullPath_;
    TileLayerStream::Reader reader_;
};

class ChildProcessWithPort
{
public:
    explicit ChildProcessWithPort(std::string exePath)
    {
        auto stderrCallback = [](const char* bytes, size_t n) {
            auto output = std::string(bytes, n);
            output.erase(output.find_last_not_of(" \n\r\t") + 1);
            if (!output.empty())
                std::cerr << output << std::endl;
        };

        auto stdoutCallback = [this](const char* bytes, size_t n) {
            std::lock_guard<std::mutex> lock(mutex_);
            stdoutBuffer_.append(bytes, n);

            for (;;) {
                auto nl = stdoutBuffer_.find_first_of("\r\n");
                if (nl == std::string::npos)
                    break;

                auto line = stdoutBuffer_.substr(0, nl);
                stdoutBuffer_.erase(0, nl + 1);
                line.erase(line.find_last_not_of(" \n\r\t") + 1);

                if (!portReady_) {
                    std::regex portRegex(R"(Running on port (\d+))");
                    std::smatch matches;
                    if (std::regex_search(line, matches, portRegex) && matches.size() > 1) {
                        port_ = static_cast<uint16_t>(std::stoi(matches.str(1)));
                        portReady_ = true;
                        cv_.notify_all();
                    }
                }
            }
        };

        process_ = std::make_unique<TinyProcessLib::Process>(
            fmt::format("\"{}\"", exePath),
            "",
            stdoutCallback,
            stderrCallback,
            true);

        std::unique_lock<std::mutex> lock(mutex_);
#if defined(NDEBUG)
        if (!cv_.wait_for(lock, std::chrono::seconds(10), [this] { return portReady_; })) {
            raise("Timeout waiting for the child process to start listening.");
        }
#else
        log().warn("Using Debug build: will wait forever!");
        cv_.wait(lock, [this] { return portReady_; });
#endif
    }

    ~ChildProcessWithPort()
    {
        if (process_) {
            process_->kill(true);
            process_->get_exit_status();
        }
    }

    [[nodiscard]] uint16_t port() const
    {
        return port_;
    }

private:
    std::unique_ptr<TinyProcessLib::Process> process_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::string stdoutBuffer_;
    uint16_t port_ = 0;
    bool portReady_ = false;
};

nlohmann::json testDataSourceInfoJson()
{
    using nlohmann::json;
    return json::parse(R"(
    {
        "stringPoolId": "test-datasource",
        "mapId": "Tropico",
        "layers": {
            "WayLayer": {
                "featureTypes":
                [
                    {
                        "name": "Way",
                        "uniqueIdCompositions":
                        [
                            [
                                {
                                    "partId": "areaId",
                                    "description": "String which identifies the map area.",
                                    "datatype": "STR"
                                },
                                {
                                    "partId": "wayId",
                                    "description": "Globally Unique 32b integer.",
                                    "datatype": "U32"
                                }
                            ]
                        ]
                    }
                ]
            },
            "Registry": { "type": "SourceData", "serviceMetadata": true },
            "SourceData-WayLayer": {
                "type": "SourceData"
            }
        }
    }
    )");
}

}  // namespace

TEST_CASE(
    "Interactive session IDs are opaque connection-scoped UUIDs",
    "[HttpDataSource][interactive-session]")
{
    auto& service = mapget::test::httpService();
    SyncHttpClient http("127.0.0.1", service.port());
    std::regex const
        uuidV4("^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$");

    for (auto const& path : {"/interactive/payload", "/tiles/next"}) {
        for (auto const& invalid :
             {"",
              "1",
              "-1",
              "1tail",
              "00000000-0000-0000-0000-000000000000",
              "00000000-0000-4000-7000-000000000000",
              "A0000000-0000-4000-8000-000000000000"})
        {
            auto [result, response] =
                http.get(fmt::format("{}?clientId={}&waitMs=0", path, invalid));
            REQUIRE(result == drogon::ReqResult::Ok);
            REQUIRE(response != nullptr);
            REQUIRE(response->statusCode() == drogon::k400BadRequest);
            REQUIRE(response->getHeader("Cache-Control") == "no-store");
        }
        auto [result, response] = http.get(
            fmt::format("{}?clientId=00000000-0000-4000-8000-000000000000&waitMs=0", path));
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(response != nullptr);
        REQUIRE(response->statusCode() == drogon::k410Gone);
        REQUIRE(response->getHeader("Cache-Control") == "no-store");
    }

    std::set<std::string> ids;
    for (auto const& path : {"/interactive", "/tiles"}) {
        WsTilesClient client(service.port(), nullptr);
        REQUIRE(client.connect(false, path));
        REQUIRE(client.waitForClientId(std::chrono::seconds(5)));
        auto const id = client.clientId();
        REQUIRE(std::regex_match(id, uuidV4));
        REQUIRE(ids.insert(id).second);
        client.send(R"({"requests":[]})");
        REQUIRE(client.waitForDone(std::chrono::seconds(5)));
        REQUIRE(client.error().empty());
        REQUIRE(client.clientId() == id);

        // Updates stay on one identity; a new connection must get a fresh one.
        client.resetStatus();
        client.send(R"({"requests":[]})");
        REQUIRE(client.waitForDone(std::chrono::seconds(5)));
        REQUIRE(client.clientId() == id);
        for (auto const& pullPath : {"/interactive/payload", "/tiles/next"}) {
            auto [result, response] =
                http.get(fmt::format("{}?clientId={}&waitMs=0", pullPath, id));
            REQUIRE(result == drogon::ReqResult::Ok);
            REQUIRE(response != nullptr);
            REQUIRE(response->statusCode() == drogon::k204NoContent);
            REQUIRE(response->getHeader("Cache-Control") == "no-store");
        }
        auto [result, status] = http.get("/status-data");
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(status != nullptr);
        REQUIRE(status->body().find(id) == std::string_view::npos);
        client.stop();

        // Close is asynchronous: wait for registry removal, not an arbitrary sleep.
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        bool removed = false;
        do {
            auto [pullResult, response] =
                http.get(fmt::format("/interactive/payload?clientId={}&waitMs=0", id));
            REQUIRE(pullResult == drogon::ReqResult::Ok);
            REQUIRE(response != nullptr);
            removed = response->statusCode() == drogon::k410Gone;
            if (!removed) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        } while (!removed && std::chrono::steady_clock::now() < deadline);
        REQUIRE(removed);
    }
}

TEST_CASE(
    "Simultaneous viewport windows retain shared work and release request memory",
    "[HttpDataSource][interactive-window]")
{
    using namespace std::chrono_literals;
    auto& service = test::httpService();
    auto source = std::make_shared<BlockingInteractiveDataSource>("WindowMap");
    service.add(source);
    auto cleanup = [&](auto*)
    {
        source->releaseAll();
        service.remove(source);
    };
    std::unique_ptr<BlockingInteractiveDataSource, decltype(cleanup)>
        releaseOnExit(source.get(), cleanup);

    auto layer = source->info().getLayer("BlockingLayer");
    WsTilesClient first(service.port(), layer), slow(service.port(), layer, false),
        smallViewer(service.port(), layer);
    auto metrics = detail::tilesWebSocketMetricsSnapshot;
    auto const baseline = metrics();
    REQUIRE(first.connect(true));
    REQUIRE(smallViewer.connect(true));
    REQUIRE(first.waitForClientId(5s));
    REQUIRE(smallViewer.waitForClientId(5s));
    // MSVC's empty ordered containers allocate sentinels. An idle open
    // socket may own index bytes even though it holds no demand or credits.
    auto const twoIdleSessions = metrics();
    REQUIRE(slow.connect(true, "/tiles"));  // legacy route has the same hard admission boundary
    auto const limits = first.requestWindow();
    auto const count = limits.at("maxPartitions").get<size_t>();
    REQUIRE(count == 128);
    REQUIRE(limits.at("maxBytes") == 1024 * 1024);

    std::vector<int32_t> window;
    for (size_t i = 0; i != count; ++i)
        window.push_back(TileId::fromTileXY(i, 0, 10).value());
    auto request = [](int id, std::vector<int32_t> const& ids)
    {
        return nlohmann::json{
            {"requestId", id},
            {"requests",
             {{{"mapId", "WindowMap"}, {"layerId", "BlockingLayer"}, {"tileIds", ids}}}}};
    };
    first.send(request(1, window).dump());
    auto filtered = request(1, window);
    filtered["filterId"] = "viewport";
    filtered["generation"] = 1;
    filtered["channels"] = {{{"channelId", "features"}, {"scope", "feature"}}};
    slow.send(filtered.dump());
    REQUIRE(first.waitForRequestStatus(1));
    REQUIRE(slow.waitForRequestStatus(1));
    REQUIRE(source->waitForStarted({TileId::fromValue(window.front())}, 5s));

    // No tile has completed. This is index storage, not cache entries or queued frames.
    auto occupied = metrics();
    CHECK(occupied["active-output-keys"] == 2 * count);
    auto const indexBytes = occupied.at("request-index-allocated-bytes").get<size_t>();
    CAPTURE(indexBytes);
    CHECK(indexBytes > baseline.at("request-index-allocated-bytes").get<size_t>());
    CHECK(
        occupied["pending-controller-allocated-bytes"] ==
        baseline["pending-controller-allocated-bytes"]);
    auto const filters = service.getMemoryStatistics().at("active-filters");
    auto execution = std::ranges::find_if(
        filters,
        [](auto const& row)
        { return row.at("map-id") == "WindowMap" && row.at("filter-id") == "viewport"; });
    REQUIRE(execution != filters.end());
    auto const orchestrationBytes =
        execution->at("orchestration").at("current-bytes").get<size_t>();
    CAPTURE(orchestrationBytes);
    CHECK(orchestrationBytes > 0);
    CHECK(execution->at("source-tile-models").at("current-bytes") == 0);
    CHECK(execution->at("output-subset-models").at("current-bytes") == 0);

    auto oversized = window;
    oversized.push_back(window.front());  // even a duplicate consumes one ingress slot
    first.send(request(2, oversized).dump());
    auto rejection = first.waitForRequestStatus(2);
    REQUIRE(rejection);
    CHECK(rejection->at("admission").at("code") == "window_exceeded");
    CHECK(rejection->at("allDone") == true);

    // Not even an empty, final fragment may withdraw an active window. The
    // rejection must not reserve credits or supersede the admitted request.
    first.send(R"({"requestId":3,"chunk":{"index":0,"isLast":true},"requests":[]})");
    rejection = first.waitForRequestStatus(3);
    REQUIRE(rejection);
    CHECK(rejection->at("admission").at("code") == "unsupported_chunk");
    auto const unchanged = metrics();
    CHECK(
        unchanged["request-window"]["reserved-credits"] ==
        occupied["request-window"]["reserved-credits"]);
    CHECK(unchanged["active-output-keys"] == occupied["active-output-keys"]);
    CHECK(unchanged["request-index-allocated-bytes"] == occupied["request-index-allocated-bytes"]);

    // The small viewer can join, receive, and finish while neither bulk viewer drains.
    auto const shared = TileId::fromValue(window.front());
    smallViewer.send(request(1, {window.front()}).dump());
    REQUIRE(smallViewer.waitForRequestStatus(1));
    source->release({shared});
    REQUIRE(smallViewer.waitForDone(5s));
    REQUIRE(smallViewer.error().empty());
    CHECK(smallViewer.receivedTileCount() == 1);
    CHECK(source->fillCount(shared) == 1);

    // Sharing a tile is not required for progress. Allow just the leading bulk
    // fills to release worker permits, never the tail of either 128-tile request.
    auto const privateTile = TileId::fromTileXY(count + 1, 0, 10);
    smallViewer.send(request(2, {privateTile.value()}).dump());
    REQUIRE(smallViewer.waitForRequestStatus(2));
    std::set<PartitionId> leadingTiles{privateTile};
    for (size_t i = 0; i != 12; ++i)
        leadingTiles.insert(TileId::fromValue(window.at(i)));
    source->release(leadingTiles);
    REQUIRE(smallViewer.waitForDone(5s));
    REQUIRE(smallViewer.error().empty());
    CHECK(smallViewer.receivedTileCount() == 2);
    CHECK(source->fillCount(privateTile) == 1);
    CHECK(source->fillCount(TileId::fromValue(window.back())) == 0);

    // Keep only the last new key after a pan, and disconnect the other consumer
    // without draining its HTTP outbox. No stale payload should survive the replacement.
    auto const final = TileId::fromTileXY(count, 0, 10);
    first.send(request(4, {window.back(), final.value()}).dump());
    first.send(request(5, {final.value()}).dump());
    REQUIRE(first.waitForRequestStatus(5));
    slow.stop();
    source->releaseAll();
    REQUIRE(first.waitForDone(10s));
    REQUIRE(first.error().empty());
    CHECK(first.receivedTileCount() == 1);
    CHECK(source->fillCount(final) == 1);

    // A real browser includes dictionary offsets even with its final empty replacement.
    auto const withdraw = R"({"requestId":6,"requests":[],"stringPoolOffsets":{}})";
    first.send(withdraw);
    smallViewer.send(withdraw);
    REQUIRE(first.waitForRequestStatus(6));
    REQUIRE(smallViewer.waitForRequestStatus(6));
    auto footprint = [](nlohmann::json const& counters)
    {
        return nlohmann::json{
            {"sessions", counters.at("active-sessions")},
            {"indexBytes", counters.at("request-index-allocated-bytes")},
            {"credits", counters.at("request-window").at("reserved-credits")},
            {"activeKeys", counters.at("active-output-keys")},
            {"queuedKeys", counters.at("queued-output-keys")},
            {"handoffs", counters.at("handoff-output-keys")}};
    };
    auto expectRestored = [&](nlohmann::json const& before)
    {
        auto const expected = footprint(before);
        auto observed = footprint(metrics());
        auto const deadline = std::chrono::steady_clock::now() + 5s;
        while (observed != expected && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(5ms);
            observed = footprint(metrics());
        }
        CHECK(observed == expected);
    };
    expectRestored(twoIdleSessions);
    first.stop();
    smallViewer.stop();
    expectRestored(baseline);
}

TEST_CASE("Interactive aggregate status is sampled when sent", "[HttpDataSource][interactive-status]")
{
    auto& service = test::httpService();
    auto source = std::make_shared<BlockingInteractiveDataSource>("StatusFreshnessMap");
    service.add(source);
    auto releaseFills = [&service, &source](BlockingInteractiveDataSource* value) {
        try {
            value->releaseAll();
            service.remove(source);
        }
        catch (...) {
            // Preserve assertion failures; normal-path removal is checked below.
        }
    };
    std::unique_ptr<BlockingInteractiveDataSource, decltype(releaseFills)> releaseOnExit(source.get(), releaseFills);
    WsTilesClient client(service.port(), source->info().getLayer("BlockingLayer"));
    REQUIRE(client.connect(true));

    auto sendRequest = [&](uint64_t id, std::initializer_list<int32_t> tileIds) {
        client.send(nlohmann::json{
            {"requestId", id},
            {"requests", {{{"mapId", "StatusFreshnessMap"}, {"layerId", "BlockingLayer"},
                           {"tileIds", tileIds}, {"priorityTileIds", tileIds}}}}}.dump());
    };
    auto const tileA = TileId::fromValue(kHttpTileIdValue);
    auto const tileB = TileId::fromValue(kSecondHttpTileIdValue);
    auto const tileC = TileId::fromValue(kThirdHttpTileIdValue);
    sendRequest(101, {kHttpTileIdValue, kSecondHttpTileIdValue});
    REQUIRE(source->waitForStarted({tileA, tileB}, std::chrono::seconds(5)));
    REQUIRE(client.waitForStatus(std::chrono::seconds(5)));
    client.resetStatus();
    sendRequest(102, {kSecondHttpTileIdValue, kThirdHttpTileIdValue});
    REQUIRE(source->waitForStarted({tileC}, std::chrono::seconds(5)));
    REQUIRE(client.waitForStatus(std::chrono::seconds(5)));
    REQUIRE(client.error().empty());
    auto const openStatus = client.lastStatus();
    REQUIRE(openStatus.has_value());
    REQUIRE(openStatus->at("requestId") == 102);
    REQUIRE_FALSE(openStatus->at("allDone").get<bool>());
    client.resetStatus();

    // Hold the send loop, not the source workers. Destruction of releaseLoop
    // also unblocks wait() on assertion unwind, before client teardown.
    std::promise<void> releaseLoop;
    auto entered = std::make_shared<std::promise<void>>();
    auto enteredFuture = entered->get_future();
    drogon::app().getLoop()->queueInLoop(
        [entered, release = releaseLoop.get_future().share()] {
            entered->set_value();
            release.wait();
        });
    REQUIRE(enteredFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    auto waitForWorkers = [&](size_t count) {
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        do {
            // Unlike in-flight-tile-jobs, running includes completion callbacks.
            auto stats = service.getStatistics(false, false);
            if (stats["workers"]["running"] == count && stats["queued-service-tasks"] == 0)
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    };
    source->release({tileA, tileB});
    REQUIRE(waitForWorkers(1));
    source->releaseAll();
    REQUIRE(waitForWorkers(0));
    releaseLoop.set_value();

    // Both callbacks completed before any queued status could be sent. This
    // tests send-time freshness, not the separate producer enqueue inversion.
    auto statuses = client.waitForStatuses(2, std::chrono::seconds(5));
    REQUIRE(client.error().empty());
    REQUIRE(statuses.size() >= 2);
    for (auto const& status : statuses) {
        INFO(status.dump());
        CHECK(status.at("requestId") == 102);
        CHECK(status.at("allDone").get<bool>());
    }
    REQUIRE(client.waitForDone(std::chrono::seconds(5)));
    CHECK(client.receivedTileCount() == 2);
    client.stop();
    service.remove(source);
}

TEST_CASE(
    "HTTP and interactive filters carry individual point sample locators",
    "[HttpDataSource][point-samples]")
{
    class SampleSource final : public DataSource
    {
    public:
        using DataSource::fill;
        SampleSource()
        {
            auto fixture = test::shapePointLane(true);
            catalog.mapId_ = "SampleFilterTransport";
            catalog.stringPoolId_ = "sample-transport";
            catalog.layers_.emplace("Lane", fixture->layerInfo());
            catalog.setMapSchema(fixture->layerInfo()->schemaOwner());
        }
        DataSourceInfo info() override { return catalog; }
        void fill(PartitionFeatureLayer::Ptr const& out) override
        {
            test::fillShapePointLane(out, true);
        }
        void fill(PartitionSourceDataLayer::Ptr const&) override
        {
            throw std::logic_error("Not a source-data fixture");
        }
        DataSourceInfo catalog;
    };
    auto& service = test::httpService();
    auto source = std::make_shared<SampleSource>();
    service.add(source);
    auto unregister = [&](SampleSource*)
    {
        service.remove(source);
    };
    std::unique_ptr<SampleSource, decltype(unregister)> guard(source.get(), unregister);

    using Json = nlohmann::json;
    auto layer = source->catalog.getLayer("Lane");
    Json binding{
        {"attributeType", "CURV.*"},
        {"attributeLayerType", "LaneAdasLayerWithGeo"},
        {"field", "curvature"}};
    Json request = {
        {"channels",
         {{{"channelId", "samples"},
           {"scope", "shapepoint-attribute"},
           {"geometryName", "ADAS"},
           {"pointSeries", binding},
           {"entryFilter", "$candidateIndex == 1"},
           {"entryFields", {"$sample.value", "$sample.contributors.*.recordIndex", "$heading"}}}}},
        {"requests",
         {{{"mapId", source->catalog.mapId_}, {"layerId", "Lane"}, {"tileIds", {545555028}}}}},
        {"responseType", "binary"}};
    auto parsed = detail::parseRestFilterEnvelopeJson(request);
    CHECK(detail::filterRequestToJson(parsed).at("channels").at(0).at("pointSeries") == binding);
    auto invalid = request;
    invalid["channels"][0]["pointSeries"]["field"] = Json::array({"curvature"});
    CHECK_THROWS(detail::parseRestFilterEnvelopeJson(invalid));
    invalid = request;
    invalid["channels"][0]["scope"] = "shapepoint";
    CHECK_THROWS(detail::parseRestFilterEnvelopeJson(invalid));

    SyncHttpClient http("127.0.0.1", service.port());
    constexpr auto maxSigned = std::numeric_limits<int64_t>::max();
    for (auto outside : {uint64_t(maxSigned) + 1, std::numeric_limits<uint64_t>::max()}) {
        auto outOfRange = request;
        outOfRange["bindings"]["bound"] = outside;
        auto [result, rejected] = http.postJson("/filter", outOfRange.dump());
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(rejected);
        CHECK(rejected->statusCode() == drogon::k400BadRequest);
        CHECK(
            rejected->body().find("binding 'bound' exceeds signed 64-bit range") !=
            std::string_view::npos);
    }
    request["bindings"]["bound"] = uint64_t(maxSigned);
    request["channels"][0]["entryFields"].push_back("bound");
    auto [status, response] = http.postJson("/filter", request.dump());
    REQUIRE(status == drogon::ReqResult::Ok);
    REQUIRE(response);
    REQUIRE(response->statusCode() == drogon::k200OK);
    PartitionSubsetLayer::Ptr rest;
    TileLayerStream::Reader reader(
        [&layer](auto const&, auto const&) { return layer; },
        [&rest](auto const& partition)
        { rest = std::dynamic_pointer_cast<PartitionSubsetLayer>(partition); });
    reader.read(std::string(response->body()));
    REQUIRE(rest);
    INFO(rest->toJson().dump());
    REQUIRE(rest->issues().empty());
    REQUIRE(rest->at(0)->shapePointEntryCount() == 1);
    auto row = rest->at(0)->shapePointEntryAt(0);
    CHECK(row->geometryOrdinal() == 1);
    CHECK(row->pointIndex() == 1);
    REQUIRE(row->sampleLocator());
    CHECK(*row->sampleLocator() == ShapePointSampleLocator{0, "curvature", 1});
    CHECK(row->values()->toJson().at(1) == Json::array({1}));
    CHECK(row->values()->toJson().at(3) == Json::array({maxSigned}));

    request.erase("responseType");
    request["filterId"] = "sample-parity";
    request["generation"] = 1;
    WsTilesClient client(service.port(), layer, false);
    REQUIRE(client.connect(false));
    REQUIRE(client.connection());
    client.connection()->send(request.dump(), drogon::WebSocketMessageType::Text);
    REQUIRE(client.waitForDone(std::chrono::seconds(10)));
    REQUIRE(client.error().empty());
    auto interactive = client.lastSubset();
    client.stop();
    REQUIRE(interactive);
    CHECK(interactive->at(0)->toJson() == rest->at(0)->toJson());
    CHECK(interactive->dependencies() == rest->dependencies());
}

TEST_CASE("HttpDataSource", "[HttpDataSource]")
{
    setLogLevel("trace", log());

    // Start datasource server in a separate process (Drogon is singleton).
    ChildProcessWithPort dsProc(MAPGET_TEST_DATASOURCE_SERVER_EXE);

    // Expected datasource info.
    auto info = DataSourceInfo::fromJson(testDataSourceInfoJson());

    SyncHttpClient dsClient("127.0.0.1", dsProc.port());

    // Fetch /info
    {
        auto [result, resp] = dsClient.get("/info");
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(resp != nullptr);
        REQUIRE(resp->statusCode() == drogon::k200OK);

        auto fetchedInfo = DataSourceInfo::fromJson(nlohmann::json::parse(std::string(resp->body())));
        REQUIRE(fetchedInfo.toJson() == info.toJson());
    }

    // Fetch /tile
    {
        auto [result, resp] = dsClient.get(fmt::format("/tile?layer=WayLayer&tileId={}", kHttpTileIdValue));
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(resp != nullptr);
        REQUIRE(resp->statusCode() == drogon::k200OK);

        auto receivedTileCount = 0;
        TileLayerStream::Reader reader(
            [&](auto&& mapId, auto&& layerId)
            {
                REQUIRE(mapId == info.mapId_);
                return info.getLayer(std::string(layerId));
            },
            [&](auto&& tile) {
                REQUIRE(tile->id().layer_ == LayerType::Features);
                receivedTileCount++;
            });
        reader.read(std::string(resp->body()));

        REQUIRE(receivedTileCount == 1);
    }

    // The global raw layer uses the same sentinel through old numeric and tagged requests.
    for (auto key : {std::string{"tileId"}, std::string{"partition"}}) {
        CAPTURE(key);
        auto value = key == "tileId" ? "0" : PartitionId{}.toJson().dump();
        auto [res, reply] = dsClient.get("/tile", {}, {{"layer", "Registry"}, {key, value}});
        REQUIRE(res == drogon::ReqResult::Ok);
        REQUIRE(reply);
        INFO((reply->statusCode() == drogon::k200OK ? "" : std::string(reply->body())));
        REQUIRE(reply->statusCode() == drogon::k200OK);
        size_t count = 0;
        TileLayerStream::Reader reader(
            [&](auto&&, auto&& id) { return info.getLayer(std::string(id)); },
            [&](auto&& layer)
            {
                CHECK(layer->layerInfo()->type_ == LayerType::SourceData);
                CHECK(layer->partitionId().value() == 0);
                ++count;
            });
        reader.read(std::string(reply->body()));
        CHECK(count == 1);
    }
    for (auto malformed : {"{", R"({"id":0})", R"({"kind":"object","id":7})"}) {
        CAPTURE(malformed);
        auto [res, reply] =
            dsClient.get("/tile", {}, {{"layer", "Registry"}, {"partition", malformed}});
        REQUIRE(res == drogon::ReqResult::Ok);
        REQUIRE(reply);
        CHECK(reply->statusCode() == drogon::k400BadRequest);
    }
    CHECK(
        dsClient.get("/tile?layer=WayLayer&tileId=0").second->statusCode() ==
        drogon::k400BadRequest);
    CHECK(
        dsClient.get("/tile?layer=SourceData-WayLayer&tileId=0").second->statusCode() ==
        drogon::k400BadRequest);
    // A valid request whose supplier fails conversion is a server error, not a bad address.
    auto failureTile = TileId::fromWgs84(3.2, -4.1, 7);
    auto [status, error] = dsClient.get(
        "/tile",
        {},
        {{"layer", "SourceData-WayLayer"}, {"tileId", std::to_string(failureTile.value())}});
    REQUIRE(status == drogon::ReqResult::Ok);
    REQUIRE(error);
    CHECK(error->statusCode() == drogon::k500InternalServerError);

    // Fetch /tile SourceData
    {
        auto [result, resp] = dsClient.get(fmt::format("/tile?layer=SourceData-WayLayer&tileId={}", kHttpTileIdValue));
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(resp != nullptr);
        REQUIRE(resp->statusCode() == drogon::k200OK);

        auto receivedTileCount = 0;
        TileLayerStream::Reader reader(
            [&](auto&& mapId, auto&& layerId)
            {
                REQUIRE(mapId == info.mapId_);
                return info.getLayer(std::string(layerId));
            },
            [&](auto&& tile) {
                REQUIRE(tile->id().layer_ == LayerType::SourceData);
                receivedTileCount++;
            });
        reader.read(std::string(resp->body()));

        REQUIRE(receivedTileCount == 1);
    }

    // Fetch a separately transferred tile attachment.
    {
        auto [result, resp] = dsClient.get(
            fmt::format(
                "/attachment?layer=WayLayer&tileId={}&name=ways.glb",
                kHttpTileIdValue));
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(resp != nullptr);
        REQUIRE(resp->statusCode() == drogon::k200OK);
        REQUIRE(resp->contentTypeString() == "model/gltf-binary");
        REQUIRE(resp->getHeader("ETag") == "\"ways-v1\"");
        REQUIRE(std::string(resp->body()) == "glTF");

        auto [notModifiedResult, notModified] =
            dsClient.get(
                fmt::format(
                    "/attachment?layer=WayLayer&tileId={}&name=ways.glb",
                    kHttpTileIdValue),
                {{"If-None-Match", "\"ways-v1\""}});
        REQUIRE(
            notModifiedResult ==
            drogon::ReqResult::Ok);
        REQUIRE(notModified != nullptr);
        REQUIRE(
            notModified->statusCode() ==
            drogon::k304NotModified);
    }

    // Fetch /locate
    {
        auto [result, resp] = dsClient.postJson(
            "/locate",
            R"({
                "mapId": "Tropico",
                "typeId": "Way",
                "featureId": ["wayId", 0]
            })");

        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(resp != nullptr);
        REQUIRE(resp->statusCode() == drogon::k200OK);

        LocateCandidate responseParsed(nlohmann::json::parse(std::string(resp->body()))[0]);
        REQUIRE(responseParsed.tileKey_.mapId_ == "Tropico");
        REQUIRE(responseParsed.tileKey_.layer_ == LayerType::Features);
        REQUIRE(responseParsed.tileKey_.layerId_ == "WayLayer");
        REQUIRE(responseParsed.tileKey_.partitionId_.value() == kHttpTileIdValue);
        REQUIRE(
            responseParsed.selector_.canonicalFeatureId_ ==
            std::optional<std::string>{
                "Way.Area42.0"});
    }

    // Query mapget HTTP service (in-process, started once for entire test binary)
    {
        auto& service = test::httpService();
        auto remoteDataSource =
            std::make_shared<
                CountingRemoteDataSource>(
                "127.0.0.1",
                dsProc.port());
        service.add(remoteDataSource);

        // The MapTileStream attachment endpoint validates the name against
        // the normally cached source tile and forwards remote datasource
        // bytes without embedding them in that tile.
        {
            SyncHttpClient serviceClient(
                "127.0.0.1",
                service.port());
            auto path = fmt::format(
                "/attachment?mapId=Tropico&layerId=WayLayer&tileId={}&name=ways.glb",
                kHttpTileIdValue);
            auto [result, resp] =
                serviceClient.get(path);
            REQUIRE(
                result ==
                drogon::ReqResult::Ok);
            REQUIRE(resp != nullptr);
            REQUIRE(
                resp->statusCode() ==
                drogon::k200OK);
            REQUIRE(
                resp->contentTypeString() ==
                "model/gltf-binary");
            REQUIRE(
                std::string(resp->body()) ==
                "glTF");
            auto etag =
                resp->getHeader("ETag");
            REQUIRE(etag == "\"ways-v1\"");

            auto [notModifiedResult,
                  notModified] =
                serviceClient.get(
                    path,
                    {{"If-None-Match",
                      etag}});
            REQUIRE(
                notModifiedResult ==
                drogon::ReqResult::Ok);
            REQUIRE(notModified != nullptr);
            REQUIRE(
                notModified->statusCode() ==
                drogon::k304NotModified);

            HttpClient mapgetClient(
                "127.0.0.1",
                service.port(),
                {},
                false);
            auto attachment = mapgetClient.attachment({
                .tileKey_ = MapPartitionKey(
                    LayerType::Features,
                    "Tropico",
                    "WayLayer",
                    TileId::fromValue(kHttpTileIdValue)),
                .name_ = "ways.glb",
            });
            REQUIRE(attachment);
            REQUIRE(attachment->bytes_);
            REQUIRE(
                std::string(
                    attachment->bytes_->begin(),
                    attachment->bytes_->end()) ==
                "glTF");
        }

        // `/sources` keeps the legacy array body while exposing catalog metadata.
        {
            SyncHttpClient serviceClient("127.0.0.1", service.port());
            auto [result, resp] = serviceClient.get("/sources");
            REQUIRE(result == drogon::ReqResult::Ok);
            REQUIRE(resp != nullptr);
            REQUIRE(resp->statusCode() == drogon::k200OK);
            REQUIRE_FALSE(resp->getHeader("X-Mapget-Sources-Revision").empty());
            REQUIRE(resp->getHeader("X-Mapget-Sources-Config-Status") == "ok");

            auto sources = nlohmann::json::parse(std::string(resp->body()));
            REQUIRE(sources.is_array());
            REQUIRE_FALSE(sources.empty());
            auto const& source = sources.front();
            REQUIRE(source.value("status", "") == "ready");
            REQUIRE(source.contains("configIndex"));

            auto etag = resp->getHeader("ETag");
            REQUIRE_FALSE(etag.empty());
            auto [notModifiedResult, notModifiedResp] = serviceClient.get(
                "/sources",
                {{"If-None-Match", etag}});
            REQUIRE(notModifiedResult == drogon::ReqResult::Ok);
            REQUIRE(notModifiedResp != nullptr);
            REQUIRE(notModifiedResp->statusCode() == drogon::k304NotModified);

            auto [nonBlockingResult, nonBlockingResp] = serviceClient.get("/sources?blocking=false");
            REQUIRE(nonBlockingResult == drogon::ReqResult::Ok);
            REQUIRE(nonBlockingResp != nullptr);
            REQUIRE(nonBlockingResp->statusCode() == drogon::k200OK);

            auto [statusResult, statusResp] = serviceClient.get("/status-data");
            REQUIRE(statusResult == drogon::ReqResult::Ok);
            REQUIRE(statusResp != nullptr);
            REQUIRE(statusResp->statusCode() == drogon::k200OK);
            auto const status = nlohmann::json::parse(std::string(statusResp->body()));
            REQUIRE(status["service"].contains("queued-tile-work-items"));
            REQUIRE_FALSE(status["service"].contains("cached-feature-tree-bytes"));
            REQUIRE_FALSE(status["service"].contains("cached-feature-tile-size-distribution"));
            REQUIRE_FALSE(status["memory"].contains("unattributed-resident-bytes"));
            auto const& reconciliation = status["memory"]["reconciliation"];
            REQUIRE(reconciliation["measurement"] == "diagnostic-residuals");
            REQUIRE(
                reconciliation["known-ownership-bytes"] ==
                status["memory"]["known-current-bytes"]);
            auto const& trim = status["memory"]["allocator-trim"];
            REQUIRE(trim.contains("attempts"));
            REQUIRE(trim.contains("successful-trims"));
            REQUIRE(trim.contains("last-duration-microseconds"));
            REQUIRE(trim.contains("last-free-arena-before-bytes"));
            REQUIRE(trim.contains("last-free-arena-after-bytes"));
#if defined(__linux__) && defined(__GLIBC__)
            auto const& allocator = status["memory"]["allocator"];
            bool const usesGlibc = allocator.is_object() &&
                allocator.value("backend", "") == "glibc";
            REQUIRE(trim["supported"] == usesGlibc);
            REQUIRE(trim["enabled"] == usesGlibc);
            REQUIRE(trim["period-seconds"] == 10);
            if (allocator.contains("allocated-bytes")) {
                REQUIRE(reconciliation["allocator-live-bytes"] == allocator["allocated-bytes"]);
            }
            else {
                REQUIRE_FALSE(reconciliation.contains("allocator-live-bytes"));
            }
            if (allocator.is_object() && allocator.value("backend", "") == "jemalloc") {
                REQUIRE(trim["attempts"] == 0);
                REQUIRE_FALSE(allocator.contains("in-use-arena-bytes"));
                REQUIRE(allocator.contains("background-thread-enabled"));
            }
#else
            REQUIRE(trim["supported"] == false);
            REQUIRE(trim["enabled"] == false);
            REQUIRE(trim["period-seconds"] == 0);
#endif

            auto [pageResult, pageResp] = serviceClient.get("/status");
            REQUIRE(pageResult == drogon::ReqResult::Ok);
            REQUIRE(pageResp != nullptr);
            REQUIRE(pageResp->statusCode() == drogon::k200OK);
            auto const page = std::string(pageResp->body());
            REQUIRE(page.find("Cache Report") != std::string::npos);
            REQUIRE(page.find("/status-data/cache-report") != std::string::npos);
            REQUIRE(page.find("includeTileSizeDistribution") == std::string::npos);
            REQUIRE(page.find("color-scheme: light") != std::string::npos);
            REQUIRE(page.find("color-scheme: dark") != std::string::npos);
            REQUIRE(page.find("id=\"themeSelect\"") != std::string::npos);
            REQUIRE(page.find("id=\"historyMetric\"") != std::string::npos);
            REQUIRE(page.find("id=\"historyWindow\"") != std::string::npos);
            REQUIRE(page.find("queued-tile-work-items") != std::string::npos);
            REQUIRE(page.find("class StatusHistoryGraph") != std::string::npos);
            REQUIRE(page.find("brand-mark") == std::string::npos);
            REQUIRE(page.find("info-bubble") != std::string::npos);
            REQUIRE(page.find("Unattributed process RSS") == std::string::npos);

            auto [reportResult, reportResp] = serviceClient.postJson(
                "/status-data/cache-report",
                "{}");
            REQUIRE(reportResult == drogon::ReqResult::Ok);
            REQUIRE(reportResp != nullptr);
            REQUIRE(reportResp->statusCode() == drogon::k200OK);
            auto const report = nlohmann::json::parse(std::string(reportResp->body()));
            REQUIRE(report.contains("generatedAtMs"));
            REQUIRE(report.contains("durationMs"));
            REQUIRE(report["featureTree"].is_object());
            REQUIRE(report["tileSizeDistribution"].is_object());
            REQUIRE(report["featureTree"]["tile-count"].get<uint64_t>() > 0);
        }

        // A remote relation target is planned by /locate and materialized only
        // through the ordinary service tile path. Neither the datasource
        // server nor RemoteDataSource reconstructs the target for location.
        {
            auto const sourceTile =
                TileId::fromValue(
                    kRelationSourceTileIdValue);
            auto const targetTile =
                TileId::fromValue(
                    kRelationTargetTileIdValue);
            auto const sourceKey =
                MapPartitionKey{LayerType::Features, "Tropico", "WayLayer", sourceTile};
            auto const targetKey =
                MapPartitionKey{LayerType::Features, "Tropico", "WayLayer", targetTile};
            auto const sourceCallsBefore =
                remoteDataSource->getCalls(
                    sourceKey);
            auto const targetCallsBefore =
                remoteDataSource->getCalls(
                    targetKey);

            auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
                "Tropico",
                "WayLayer",
                std::vector<PartitionId>{sourceTile},
                FeatureLayerFilterRequest{
                    .filterId_ = "remote-relation",
                    .generation_ = 1,
                    .channels_ =
                        {
                            FeatureLayerFilterChannel{
                                .channelId_ = "connected",
                                .featureFilter_ = "typeId == 'Way'",
                                .scope_ = FeatureLayerFilterScope::Relation,
                                .featureTypes_ = {"Way"},
                                .geometryName_ = "centerline",
                                .relation_ =
                                    FeatureLayerStoredRelationOptions{
                                        .relationNamePattern_ = "connected",
                                        .recursive_ = true,
                                    },
                            },
                        },
                });

            std::vector<PartitionSubsetLayer::Ptr> results;
            request->onFilterResult(
                [&](PartitionSubsetLayer::Ptr layer) { results.push_back(std::move(layer)); });
            REQUIRE(service.request(request));
            request->wait();

            REQUIRE(
                request->getStatus() ==
                RequestStatus::Success);
            REQUIRE(results.size() == 1);
            REQUIRE(
                results.front()
                    ->at(0)
                    ->relationEntryCount() ==
                1);
            REQUIRE(
                remoteDataSource->getCalls(
                    sourceKey) -
                    sourceCallsBefore ==
                1);
            REQUIRE(
                remoteDataSource->getCalls(
                    targetKey) -
                    targetCallsBefore ==
                1);
        }

        auto countReceivedTiles = [](auto& client, auto mapId, auto layerId, auto tiles) {
            auto tileCount = 0;
            auto request = std::make_shared<LayerTilesRequest>(mapId, layerId, tiles);
            request->onFeatureLayer([&](auto&&) { tileCount++; });
            client.request(request)->wait();
            return std::make_tuple(request, tileCount);
        };

        // Query through mapget HTTP service
        {
            HttpClient client("127.0.0.1", service.port());

            auto [request, receivedTileCount] = countReceivedTiles(
                client,
                "Tropico",
                "WayLayer",
                std::vector<PartitionId>{
                    TileId::fromValue(kHttpTileIdValue),
                    TileId::fromValue(kSecondHttpTileIdValue),
                    TileId::fromValue(kThirdHttpTileIdValue)});

            REQUIRE(receivedTileCount == 3);
            REQUIRE(request->getStatus() == RequestStatus::Success);
        }

        // Filter through the dedicated REST endpoint and C++ client helper.
        {
            SyncHttpClient serviceClient("127.0.0.1", service.port());
            auto filterBody = nlohmann::json::object({
                {"channels", nlohmann::json::array({
                    nlohmann::json::object({
                        {"channelId", "ways"},
                        {"scope", "feature"},
                        {"entryFilter", "typeId == 'Way'"},
                        {"featureFields",
                         nlohmann::json::array({"typeId"})},
                        {"featureTypes",
                         nlohmann::json::array({"Way"})},
                    }),
                })},
                {"responseType", "jsonl"},
                {"requests", nlohmann::json::array({nlohmann::json::object({
                    {"mapId", "Tropico"},
                    {"layerId", "WayLayer"},
                    {"tileIds", nlohmann::json::array({kHttpTileIdValue})},
                })})},
            }).dump();

            auto [result, resp] =
                serviceClient.postJson("/filter", filterBody);
            REQUIRE(result == drogon::ReqResult::Ok);
            REQUIRE(resp != nullptr);
            REQUIRE(resp->statusCode() == drogon::k200OK);

            bool sawResultLayer = false;
            std::istringstream lines(std::string(resp->body()));
            std::string line;
            while (std::getline(lines, line)) {
                if (line.empty()) {
                    continue;
                }
                auto parsed = nlohmann::json::parse(line);
                if (parsed.value("type", "") != "PartitionSubsetLayer") {
                    continue;
                }
                sawResultLayer = true;
                REQUIRE(parsed["filterId"] == "");
                REQUIRE(parsed["generation"] == 0);
                REQUIRE(parsed["channels"].size() == 1);
                REQUIRE(
                    parsed["channels"][0]["channelId"] ==
                    "ways");
                REQUIRE(
                    parsed["channels"][0]["featureFields"] ==
                    nlohmann::json::array({"typeId"}));
                REQUIRE(
                    parsed["channels"][0]["featureEntries"]
                        .size() == 1);
                REQUIRE(
                    parsed["channels"][0]["featureEntries"][0]["values"] ==
                    nlohmann::json::array({nlohmann::json::array({"Way"})}));
            }
            REQUIRE(sawResultLayer);

            HttpClient client("127.0.0.1", service.port());
            FeatureLayerFilterRequest filter{
                .filterId_ = "client-filter",
                .generation_ = 3,
                .channels_ = {
                    FeatureLayerFilterChannel{
                        .channelId_ = "ways",
                        .entryFilter_ =
                            "typeId == 'Way'",
                        .scope_ =
                            FeatureLayerFilterScope::Feature,
                        .featureTypes_ = {"Way"},
                        .featureFields_ = {"typeId"},
                    },
                },
            };

            auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
                "Tropico",
                "WayLayer",
                std::vector<PartitionId>{TileId::fromValue(kHttpTileIdValue)},
                std::move(filter));
            size_t resultCount = 0;
            size_t statusCount = 0;
            request->onFilterResult(
                [&](PartitionSubsetLayer::Ptr layer)
                {
                    REQUIRE(layer->size() == 1);
                    resultCount += layer->at(0)->featureEntryCount();
                    REQUIRE(layer->filterId().empty());
                    REQUIRE(layer->generation() == 0);
                    REQUIRE(layer->at(0)->featureFields() == std::vector<std::string>{"typeId"});
                });
            request->onStatus([&](nlohmann::json const&) {
                ++statusCount;
            });

            client.filter(request)->wait();
            REQUIRE(request->getStatus() == RequestStatus::Success);
            REQUIRE(resultCount == 1);
            REQUIRE(statusCount > 0);
        }

        // POST /tiles does not accept filter fields.
        {
            SyncHttpClient serviceClient("127.0.0.1", service.port());
            auto [result, resp] = serviceClient.postJson(
                "/tiles",
                nlohmann::json::object({
                    {"channels", nlohmann::json::array({
                        nlohmann::json::object({
                            {"channelId", "ways"},
                        }),
                    })},
                    {"requests", nlohmann::json::array({nlohmann::json::object({
                        {"mapId", "Tropico"},
                        {"layerId", "WayLayer"},
                        {"tileIds", nlohmann::json::array({kHttpTileIdValue})},
                    })})},
                }).dump());

            REQUIRE(result == drogon::ReqResult::Ok);
            REQUIRE(resp != nullptr);
            REQUIRE(resp->statusCode() == drogon::k400BadRequest);
            REQUIRE(
                std::string(resp->body()).find("POST /filter") !=
                std::string::npos);
        }

        // Trigger 400 responses
        {
            HttpClient client("127.0.0.1", service.port());

            {
                auto [request, receivedTileCount] = countReceivedTiles(
                    client,
                    "UnknownMap",
                    "WayLayer",
                    std::vector<PartitionId>{TileId::fromValue(kHttpTileIdValue)});
                REQUIRE(request->getStatus() == RequestStatus::NoDataSource);
                REQUIRE(receivedTileCount == 0);
            }

            {
                auto [request, receivedTileCount] = countReceivedTiles(
                    client,
                    "Tropico",
                    "UnknownLayer",
                    std::vector<PartitionId>{TileId::fromValue(kHttpTileIdValue)});
                REQUIRE(request->getStatus() == RequestStatus::NoDataSource);
                REQUIRE(receivedTileCount == 0);
            }
        }

        // Run /locate through service
        {
            SyncHttpClient serviceClient("127.0.0.1", service.port());

            auto [result, resp] = serviceClient.postJson(
                "/locate",
                R"({
                    "requests": [{
                        "mapId": "Tropico",
                        "typeId": "Way",
                        "featureId": ["wayId", 0]
                    }]
                })");

            REQUIRE(result == drogon::ReqResult::Ok);
            REQUIRE(resp != nullptr);
            REQUIRE(resp->statusCode() == drogon::k200OK);

            auto responseJsonLists = nlohmann::json::parse(std::string(resp->body()))["responses"];
            REQUIRE(responseJsonLists.size() == 1);
            auto responseJsonList = responseJsonLists[0];
            REQUIRE(responseJsonList.size() == 1);
            LocateResponse responseParsed(responseJsonList[0]);
            REQUIRE(responseParsed.tileKey_.mapId_ == "Tropico");
            REQUIRE(responseParsed.tileKey_.layer_ == LayerType::Features);
            REQUIRE(responseParsed.tileKey_.layerId_ == "WayLayer");
            REQUIRE(responseParsed.tileKey_.partitionId_.value() == kHttpTileIdValue);
        }

        // Test auth header requirement
        {
            remoteDataSource->requireAuthHeaderRegexMatchOption("X-USER-ROLE", std::regex("\\bTropico-Viewer\\b"));

            HttpClient badClient("127.0.0.1", service.port());
            HttpClient goodClient("127.0.0.1", service.port(), {{"X-USER-ROLE", "Tropico-Viewer"}});

            REQUIRE(badClient.sources().empty());
            REQUIRE(goodClient.sources().size() == 1);

            {
                auto [request, receivedTileCount] = countReceivedTiles(
                    badClient,
                    "Tropico",
                    "WayLayer",
                    std::vector<PartitionId>{TileId::fromValue(kHttpTileIdValue)});
                REQUIRE(request->getStatus() == RequestStatus::Unauthorized);
                REQUIRE(receivedTileCount == 0);
            }

            {
                auto [request, receivedTileCount] = countReceivedTiles(
                    goodClient,
                    "Tropico",
                    "WayLayer",
                    std::vector<PartitionId>{TileId::fromValue(kHttpTileIdValue)});
                REQUIRE(request->getStatus() == RequestStatus::Success);
                REQUIRE(receivedTileCount == 1);
            }

            const auto dsInfo = remoteDataSource->info();
            const auto layerInfo = dsInfo.getLayer("WayLayer");
            REQUIRE(layerInfo != nullptr);

            auto requireConnected = [](WsTilesClient& wsClient) {
                auto conn = wsClient.connection();
                if (!conn || !conn->connected()) {
                    wsClient.stop();
                    FAIL("WebSocket connection not established");
                }
                return conn;
            };

            auto runWsTilesRequestAtPath = [&](
                std::string_view path,
                bool sendAuthHeader,
                const std::string& requestJson,
                std::string pullPath = "/interactive/payload") {
                WsTilesClient wsClient(service.port(), layerInfo, true, std::move(pullPath));

                REQUIRE(wsClient.connect(sendAuthHeader, path));
                requireConnected(wsClient)->send(requestJson, drogon::WebSocketMessageType::Text);

                REQUIRE(wsClient.waitForDone(std::chrono::seconds(10)));
                if (!wsClient.error().empty()) {
                    wsClient.stop();
                    FAIL(wsClient.error());
                }

                auto status = wsClient.lastStatus();
                wsClient.stop();

                REQUIRE(status.has_value());
                return std::make_tuple(*status, wsClient.receivedTileCount());
            };

            auto runWsTilesRequest = [&](bool sendAuthHeader, const std::string& requestJson) {
                return runWsTilesRequestAtPath("/interactive", sendAuthHeader, requestJson);
            };

            // The identical channel selects original vertex 1 through both transports.
            // Compare the decoded binary rows including projection errors and source identity.
            {
                nlohmann::json request = {
                    {"channels",
                     {{{"channelId", "vertices"},
                       {"scope", "shapepoint"},
                       {"featureFilter", "typeId == 'Way'"},
                       {"geometryTypes", 2},
                       {"geometryName", "centerline"},
                       {"entryFilter", "$pointIndex == $pointCount - 1"},
                       {"featureFields", {"typeId"}},
                       {"entryFields", {"$pointIndex", "$feature.typeId", "brokenProjection()",
                                        "$heading", "$pointCount"}}}}},
                    {"requests",
                     {{{"mapId", "Tropico"},
                       {"layerId", "WayLayer"},
                       {"tileIds", {kHttpTileIdValue}}}}},
                    {"responseType", "binary"},
                };
                SyncHttpClient http("127.0.0.1", service.port());
                auto [result, resp] =
                    http.postJson("/filter", request.dump(), {{"X-USER-ROLE", "Tropico-Viewer"}});
                REQUIRE(result == drogon::ReqResult::Ok);
                REQUIRE(resp);
                REQUIRE(resp->statusCode() == drogon::k200OK);
                PartitionSubsetLayer::Ptr rest;
                TileLayerStream::Reader reader(
                    [&layerInfo](auto const&, auto const&) { return layerInfo; },
                    [&rest](auto const& tile)
                    { rest = std::dynamic_pointer_cast<PartitionSubsetLayer>(tile); });
                reader.read(std::string(resp->body()));
                REQUIRE(rest);
                REQUIRE(rest->at(0)->shapePointEntryCount() == 1);
                auto point = rest->at(0)->shapePointEntryAt(0);
                CHECK(point->geometryOrdinal() == 0);
                CHECK(point->pointIndex() == 1);
                CHECK(point->position() == Point{42., 12.});
                auto values = point->values()->toJson();
                CHECK(values.at(3) == nlohmann::json::array({0.}));
                CHECK(values.at(4) == nlohmann::json::array({2}));
                REQUIRE(point->valueErrors().size() == 1);
                CHECK(point->valueErrors()[0].expressionIndex_ == 2);

                request.erase("responseType");
                request["filterId"] = "shape-point-transport-parity";
                request["generation"] = 1;
                WsTilesClient wsClient(service.port(), layerInfo, false);
                REQUIRE(wsClient.connect(true));
                requireConnected(wsClient)
                    ->send(request.dump(), drogon::WebSocketMessageType::Text);
                REQUIRE(wsClient.waitForDone(std::chrono::seconds(10)));
                REQUIRE(wsClient.error().empty());
                auto interactive = wsClient.lastSubset();
                wsClient.stop();
                REQUIRE(interactive);
                CHECK(interactive->at(0)->toJson() == rest->at(0)->toJson());
                CHECK(interactive->dependencies() == rest->dependencies());
            }

            // WebSocket tiles: `/tiles` remains a legacy alias for `/interactive`.
            {
                auto req = nlohmann::json::object({
                    {"requests", nlohmann::json::array({nlohmann::json::object({
                        {"mapId", "Tropico"},
                        {"layerId", "WayLayer"},
                        {"tileIds", nlohmann::json::array({kHttpTileIdValue})},
                    })})},
                }).dump();

                auto [status, wsTileCount] = runWsTilesRequestAtPath("/tiles", true, req, "/tiles/next");
                REQUIRE(wsTileCount == 1);
                REQUIRE(status["requests"].size() == 1);
                REQUIRE(status["requests"][0]["status"].get<int>() ==
                        static_cast<int>(RequestStatus::Success));
            }

            // WebSocket tiles: unauthorized without auth header.
            {
                auto req = nlohmann::json::object({
                    {"requests", nlohmann::json::array({nlohmann::json::object({
                        {"mapId", "Tropico"},
                        {"layerId", "WayLayer"},
                        {"tileIds", nlohmann::json::array({kHttpTileIdValue})},
                    })})},
                }).dump();

                auto [status, wsTileCount] = runWsTilesRequest(false, req);
                REQUIRE(wsTileCount == 0);
                REQUIRE(status["requests"].size() == 1);
                REQUIRE(status["requests"][0]["status"].get<int>() ==
                        static_cast<int>(RequestStatus::Unauthorized));
            }

            // WebSocket tiles: include noDataSourceReason in status payload when available.
            {
                auto req = nlohmann::json::object({
                    {"requests", nlohmann::json::array({nlohmann::json::object({
                        {"mapId", "UnknownMap"},
                        {"layerId", "WayLayer"},
                        {"tileIds", nlohmann::json::array({kHttpTileIdValue})},
                    })})},
                }).dump();

                auto [status, wsTileCount] = runWsTilesRequest(true, req);
                REQUIRE(wsTileCount == 0);
                REQUIRE(status["requests"].size() == 1);
                REQUIRE(status["requests"][0]["status"].get<int>() ==
                        static_cast<int>(RequestStatus::NoDataSource));
                REQUIRE(status["requests"][0]["noDataSourceReason"].get<std::string>() == "missingMapOrLayer");
            }

            // WebSocket tiles: invalid request stays on the same connection, then succeeds.
            {
                WsTilesClient wsClient(service.port(), layerInfo);
                REQUIRE(wsClient.connect(true));

                auto conn = requireConnected(wsClient);

                // MCP is off in this fixture, including builds where it is not compiled.
                // Reject browser relay registration without breaking ordinary tile delivery.
                conn->send(
                    R"({"type":"mapget.actions.register"})",
                    drogon::WebSocketMessageType::Text);
                auto action = wsClient.waitForActionControl(std::chrono::seconds(5));
                REQUIRE(action.has_value());
                REQUIRE(action->at("error").at("code") == "not_available");
                REQUIRE(conn->connected());

                // Ping/Pong connection-health traffic is transport control,
                // not an invalid tile request.
                {
                    wsClient.resetStatus();
                    conn->send("health", drogon::WebSocketMessageType::Pong);
                    REQUIRE_FALSE(
                        wsClient.waitForStatus(std::chrono::milliseconds(200)));
                    REQUIRE(conn->connected());
                }

                // Invalid JSON: should yield a Status message but keep the socket open.
                {
                    conn->send("{not json", drogon::WebSocketMessageType::Text);
                    REQUIRE(wsClient.waitForDone(std::chrono::seconds(5)));
                    if (!wsClient.error().empty()) {
                        wsClient.stop();
                        FAIL(wsClient.error());
                    }

                    auto status = wsClient.lastStatus();
                    REQUIRE(status.has_value());
                    REQUIRE(status->value("message", "").find("Invalid JSON") != std::string::npos);
                    REQUIRE(conn->connected());
                }

                // Valid request should succeed afterwards.
                {
                    wsClient.resetStatus();
                    wsClient.resetTileCount();

                    auto req = nlohmann::json::object({
                        {"requests", nlohmann::json::array({nlohmann::json::object({
                            {"mapId", "Tropico"},
                            {"layerId", "WayLayer"},
                            {"tileIds", nlohmann::json::array({kHttpTileIdValue})},
                        })})},
                    }).dump();

                    conn->send(req, drogon::WebSocketMessageType::Text);

                    REQUIRE(wsClient.waitForDone(std::chrono::seconds(10)));
                    if (!wsClient.error().empty()) {
                        wsClient.stop();
                        FAIL(wsClient.error());
                    }

                    auto status = wsClient.lastStatus();
                    REQUIRE(wsClient.receivedTileCount() == 1);
                    REQUIRE(status.has_value());
                    REQUIRE(status->contains("requests"));
                    REQUIRE((*status)["requests"].size() == 1);
                    REQUIRE((*status)["requests"][0]["status"].get<int>() ==
                            static_cast<int>(RequestStatus::Success));
                }

                wsClient.stop();
            }

            // Repeating active work is idempotent, and replacing {A, B} with
            // {B, C} preserves B while suppressing A's eventual callback.
            {
                auto source = std::make_shared<BlockingInteractiveDataSource>();
                service.add(source);
                auto blockingLayerInfo = source->info().getLayer("BlockingLayer");
                REQUIRE(blockingLayerInfo);

                auto const tileA = TileId::fromValue(kHttpTileIdValue);
                auto const tileB = TileId::fromValue(kSecondHttpTileIdValue);
                auto const tileC = TileId::fromValue(kThirdHttpTileIdValue);
                WsTilesClient wsClient(service.port(), blockingLayerInfo);
                REQUIRE(wsClient.connect(true));
                auto conn = requireConnected(wsClient);
                auto makeRequest = [](std::initializer_list<int32_t> tileIds) {
                    return nlohmann::json::object({
                        {"requests", nlohmann::json::array({
                            nlohmann::json::object({
                                {"mapId", "BlockingInteractiveMap"},
                                {"layerId", "BlockingLayer"},
                                {"tileIds", tileIds},
                                {"priorityTileIds", tileIds},
                            }),
                        })},
                    }).dump();
                };

                conn->send(
                    makeRequest({kHttpTileIdValue, kSecondHttpTileIdValue}),
                    drogon::WebSocketMessageType::Text);
                REQUIRE(source->waitForStarted({tileA, tileB}, std::chrono::seconds(5)));

                wsClient.resetStatus();
                conn->send(
                    makeRequest({kHttpTileIdValue, kSecondHttpTileIdValue}),
                    drogon::WebSocketMessageType::Text);
                REQUIRE(wsClient.waitForStatus(std::chrono::seconds(5)));
                REQUIRE(source->fillCount(tileA) == 1);
                REQUIRE(source->fillCount(tileB) == 1);

                wsClient.resetStatus();
                conn->send(
                    makeRequest({kSecondHttpTileIdValue, kThirdHttpTileIdValue}),
                    drogon::WebSocketMessageType::Text);
                REQUIRE(source->waitForStarted({tileC}, std::chrono::seconds(5)));
                source->releaseAll();

                REQUIRE(wsClient.waitForDone(std::chrono::seconds(10)));
                if (!wsClient.error().empty()) {
                    wsClient.stop();
                    FAIL(wsClient.error());
                }
                REQUIRE(wsClient.receivedTileCount() == 2);
                REQUIRE(source->fillCount(tileA) == 1);
                REQUIRE(source->fillCount(tileB) == 1);
                REQUIRE(source->fillCount(tileC) == 1);
                wsClient.stop();
            }

            // Occupy both control workers before sending valid windows. FIFO tasks
            // make mailbox supersession deterministic without an oversized JSON fixture.
            {
                auto releaseControl = InteractiveControlTest::pause(service);
                auto source = std::make_shared<BlockingInteractiveDataSource>(
                    "CoalescingInteractiveMap");
                service.add(source);
                auto blockingLayerInfo = source->info().getLayer("BlockingLayer");
                REQUIRE(blockingLayerInfo);

                SyncHttpClient statusClient("127.0.0.1", service.port());
                auto supersededSnapshots = [&]() {
                    auto [result, response] = statusClient.get("/status-data");
                    REQUIRE(result == drogon::ReqResult::Ok);
                    REQUIRE(response != nullptr);
                    return nlohmann::json::parse(std::string(response->body()))
                        ["tilesWebsocket"]["superseded-snapshots"]
                            .get<int64_t>();
                };
                auto const supersededBefore = supersededSnapshots();

                WsTilesClient wsClient(service.port(), blockingLayerInfo);
                REQUIRE(wsClient.connect(true));
                auto conn = requireConnected(wsClient);
                auto requestFor = [](int32_t tileId, uint64_t requestId) {
                    return nlohmann::json::object({
                        {"requestId", requestId},
                        {"requests", nlohmann::json::array({
                            nlohmann::json::object({
                                {"mapId", "CoalescingInteractiveMap"},
                                {"layerId", "BlockingLayer"},
                                {"tileIds", nlohmann::json::array({tileId})},
                            }),
                        })},
                    }).dump();
                };

                conn->send(requestFor(kHttpTileIdValue, 800), drogon::WebSocketMessageType::Text);
                conn->send(
                    requestFor(kSecondHttpTileIdValue, 801),
                    drogon::WebSocketMessageType::Text);
                conn->send(
                    requestFor(kThirdHttpTileIdValue, 802),
                    drogon::WebSocketMessageType::Text);

                auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (supersededSnapshots() < supersededBefore + 2 &&
                       std::chrono::steady_clock::now() < deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                releaseControl.set_value();
                REQUIRE(supersededSnapshots() >= supersededBefore + 2);

                auto const finalTile = TileId::fromValue(kThirdHttpTileIdValue);
                REQUIRE(source->waitForStarted({finalTile}, std::chrono::seconds(10)));
                // Clear earlier snapshot statuses before the final tile can
                // complete, so its completion cannot be erased by the reset.
                wsClient.resetStatus();
                source->releaseAll();
                REQUIRE(wsClient.waitForDone(std::chrono::seconds(10)));
                REQUIRE(wsClient.error().empty());
                auto const finalStatus = wsClient.lastStatus();
                REQUIRE(finalStatus.has_value());
                REQUIRE(finalStatus->value("requestId", 0) == 802);
                REQUIRE(source->fillCount(finalTile) == 1);
                REQUIRE(supersededSnapshots() > supersededBefore);
                wsClient.stop();
            }

            // Pending filter snapshots suppress overlap while it is active,
            // queued, or represented by a lightweight handoff record.
            {
                WsTilesClient wsClient(
                    service.port(),
                    layerInfo,
                    false);
                REQUIRE(wsClient.connect(true));
                auto conn = requireConnected(wsClient);
                auto makeRequest =
                    [](std::initializer_list<int32_t> tileIds) {
                        return nlohmann::json::object({
                            {"filterId", "coverage-overlap"},
                            {"generation", 1},
                            {"channels", nlohmann::json::array({
                                nlohmann::json::object({
                                    {"channelId", "ways"},
                                    {"scope", "feature"},
                                    {"entryFilter", "typeId == 'Way'"},
                                    {"featureTypes", nlohmann::json::array({"Way"})},
                                }),
                            })},
                            {"requests", nlohmann::json::array({
                                nlohmann::json::object({
                                    {"mapId", "Tropico"},
                                    {"layerId", "WayLayer"},
                                    {"tileIds", tileIds},
                                    {"priorityTileIds", tileIds},
                                }),
                            })},
                        }).dump();
                    };
                auto sendAndDrain =
                    [&](std::initializer_list<int32_t> tileIds) {
                        wsClient.resetStatus();
                        wsClient.resetTileCount();
                        conn->send(
                            makeRequest(tileIds),
                            drogon::WebSocketMessageType::Text);
                        REQUIRE(
                            wsClient.waitForDone(
                                std::chrono::seconds(10)));
                        if (!wsClient.error().empty()) {
                            wsClient.stop();
                            FAIL(wsClient.error());
                        }
                        auto status = wsClient.lastStatus();
                        REQUIRE(status.has_value());
                        REQUIRE((*status)["requests"].size() == 1);
                        REQUIRE(
                            (*status)["requests"][0]["status"].get<int>() ==
                            static_cast<int>(RequestStatus::Success));
                        return wsClient.receivedTileCount();
                    };

                REQUIRE(
                    sendAndDrain({
                        kHttpTileIdValue,
                        kSecondHttpTileIdValue,
                    }) == 2);
                REQUIRE(
                    sendAndDrain({
                        kHttpTileIdValue,
                        kSecondHttpTileIdValue,
                    }) == 0);
                REQUIRE(
                    sendAndDrain({
                        kSecondHttpTileIdValue,
                        kThirdHttpTileIdValue,
                    }) == 1);
                // Omission acknowledges or withdraws the first handoff, so a
                // later ordinary pending snapshot evaluates it again.
                REQUIRE(
                    sendAndDrain({
                        kHttpTileIdValue,
                    }) == 1);
                wsClient.stop();
            }

            // A filter generation is immutable while any of its output keys
            // overlap. Rejecting a semantic mutation must leave the preceding
            // handoff and pending snapshot intact.
            {
                WsTilesClient wsClient(service.port(), layerInfo, false);
                REQUIRE(wsClient.connect(true));
                auto conn = requireConnected(wsClient);
                auto makeRequest = [](std::string entryFilter) {
                    return nlohmann::json::object({
                        {"filterId", "immutable-overlap"},
                        {"generation", 5},
                        {"channels", nlohmann::json::array({
                            nlohmann::json::object({
                                {"channelId", "ways"},
                                {"scope", "feature"},
                                {"entryFilter", std::move(entryFilter)},
                                {"featureTypes", nlohmann::json::array({"Way"})},
                            }),
                        })},
                        {"requests", nlohmann::json::array({
                            nlohmann::json::object({
                                {"mapId", "Tropico"},
                                {"layerId", "WayLayer"},
                                {"tileIds", nlohmann::json::array({kHttpTileIdValue})},
                            }),
                        })},
                    }).dump();
                };

                auto const originalRequest = makeRequest("typeId == 'Way'");
                conn->send(originalRequest, drogon::WebSocketMessageType::Text);
                REQUIRE(wsClient.waitForDone(std::chrono::seconds(10)));
                REQUIRE(wsClient.receivedTileCount() == 1);

                wsClient.resetStatus();
                wsClient.resetTileCount();
                conn->send(
                    makeRequest("typeId != 'Way'"),
                    drogon::WebSocketMessageType::Text);
                REQUIRE(wsClient.waitForStatus(std::chrono::seconds(5)));
                auto status = wsClient.lastStatus();
                REQUIRE(status.has_value());
                REQUIRE(
                    status->value("message", "").find("advance generation") !=
                    std::string::npos);
                REQUIRE(wsClient.receivedTileCount() == 0);

                wsClient.resetStatus();
                conn->send(originalRequest, drogon::WebSocketMessageType::Text);
                REQUIRE(wsClient.waitForDone(std::chrono::seconds(5)));
                REQUIRE(wsClient.receivedTileCount() == 0);
                wsClient.stop();
            }

            // A rejected fragment must not drop an already delivered key's
            // handoff. Reoffering A below is a no-op until an explicit withdrawal.
            {
                using nlohmann::json;
                WsTilesClient client(service.port(), layerInfo);
                REQUIRE(client.connect(true));
                auto requestFor = [](int32_t tileId)
                {
                    return json::array(
                        {{{"mapId", "Tropico"}, {"layerId", "WayLayer"}, {"tileIds", {tileId}}}});
                };
                auto const original = requestFor(kHttpTileIdValue);
                auto const other = requestFor(kSecondHttpTileIdValue);
                client.send(json{{"requestId", 699}, {"requests", original}}.dump());
                REQUIRE(client.waitForDone(std::chrono::seconds(10)));
                REQUIRE(client.receivedTileCount() == 1);
                client.resetTileCount();

                // A former first/last pair shares a requestId: each message gets
                // its own terminal refusal. Even malformed/empty markers are reserved.
                auto checkFragment = [&](json marker, json requests)
                {
                    client.resetStatus();
                    json fragment = {
                        {"requestId", 700},
                        {"chunk", std::move(marker)},
                        {"requests", std::move(requests)}};
                    // Field presence takes precedence even over invalid offset acknowledgements.
                    if (fragment["chunk"].is_null())
                        fragment["stringPoolOffsets"] = nullptr;
                    client.send(fragment.dump());
                    auto status = client.waitForRequestStatus(700);
                    REQUIRE(status);
                    CHECK(status->at("allDone") == true);
                    CHECK(status->at("requests") == json::array());
                    CHECK(status->at("admission") == json::object({{"code", "unsupported_chunk"}}));
                };
                checkFragment({{"index", 0}, {"isLast", false}}, other);
                checkFragment({{"index", 1}, {"isLast", true}}, original);
                checkFragment({{"index", 0}, {"isLast", true}}, json::array());
                checkFragment(nullptr, json::array());
                checkFragment(json::object(), other);

                // If any fragment was interpreted as a replacement, B could have
                // been delivered or repeating A could produce it a second time.
                auto replace = [&](unsigned id, json const& requests)
                {
                    client.resetStatus();
                    client.send(json{{"requestId", id}, {"requests", requests}}.dump());
                    REQUIRE(client.waitForRequestStatus(id));
                    REQUIRE(client.waitForDone(std::chrono::seconds(10)));
                    REQUIRE(client.error().empty());
                };
                replace(701, original);
                CHECK(client.receivedTileCount() == 0);
                replace(702, json::array());
                replace(703, original);
                CHECK(client.receivedTileCount() == 1);
                client.stop();
            }

            // A handoff uses the produced value's absolute semantic expiry.
            // Repeating the same pending key after expiry follows the normal
            // cache path without an omission or delivery attempt number.
            {
                auto source = std::make_shared<ExpiringInteractiveDataSource>();
                service.add(source);
                auto expiringLayerInfo = source->info().getLayer("ExpiringLayer");
                REQUIRE(expiringLayerInfo);

                WsTilesClient wsClient(service.port(), expiringLayerInfo);
                REQUIRE(wsClient.connect(true));
                auto conn = requireConnected(wsClient);
                auto const request = nlohmann::json::object({
                    {"requests", nlohmann::json::array({
                        nlohmann::json::object({
                            {"mapId", "ExpiringInteractiveMap"},
                            {"layerId", "ExpiringLayer"},
                            {"tileIds", nlohmann::json::array({kHttpTileIdValue})},
                        }),
                    })},
                }).dump();
                auto sendAndDrain = [&]() {
                    wsClient.resetStatus();
                    wsClient.resetTileCount();
                    conn->send(request, drogon::WebSocketMessageType::Text);
                    REQUIRE(wsClient.waitForDone(std::chrono::seconds(10)));
                    return wsClient.receivedTileCount();
                };

                wsClient.resetStatus();
                wsClient.resetTileCount();
                conn->send(request, drogon::WebSocketMessageType::Text);
                REQUIRE(wsClient.waitForTileCount(1, std::chrono::seconds(10)));
                REQUIRE(source->fillCount() == 1);
                std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                REQUIRE(sendAndDrain() == 0);
                REQUIRE(source->fillCount() == 1);
                // The repeated snapshot above must not move the original
                // four-second absolute handoff deadline forward.
                std::this_thread::sleep_for(std::chrono::milliseconds(2700));
                REQUIRE(sendAndDrain() == 1);
                REQUIRE(source->fillCount() == 2);
                wsClient.stop();
            }

            // Protocol 4 rejects the removed delivery-attempt operation and
            // field instead of silently accepting stale renewal semantics.
            {
                WsTilesClient wsClient(
                    service.port(),
                    layerInfo,
                    false);
                REQUIRE(wsClient.connect(true));
                auto conn = requireConnected(wsClient);
                auto const channels = nlohmann::json::array({
                    nlohmann::json::object({
                        {"channelId", "ways"},
                        {"scope", "feature"},
                        {"entryFilter", "typeId == 'Way'"},
                        {"featureTypes", nlohmann::json::array({"Way"})},
                    }),
                });
                auto const legacyRequest = nlohmann::json::object({
                    {"mapId", "Tropico"},
                    {"layerId", "WayLayer"},
                    {"tileIds", nlohmann::json::array({kHttpTileIdValue})},
                    {"filterId", "removed-renewal"},
                    {"generation", 7},
                    {"deliveryEpoch", 2},
                    {"channels", channels},
                });
                conn->send(
                    nlohmann::json::object({
                        {"renewals", nlohmann::json::array({legacyRequest})},
                    }).dump(),
                    drogon::WebSocketMessageType::Text);
                REQUIRE(wsClient.waitForStatus(std::chrono::seconds(5)));
                auto status = wsClient.lastStatus();
                REQUIRE(status.has_value());
                REQUIRE(status->value("message", "").find("renewals") != std::string::npos);

                wsClient.resetStatus();
                conn->send(
                    nlohmann::json::object({
                        {"requests", nlohmann::json::array({legacyRequest})},
                    }).dump(),
                    drogon::WebSocketMessageType::Text);
                REQUIRE(wsClient.waitForStatus(std::chrono::seconds(5)));
                status = wsClient.lastStatus();
                REQUIRE(status.has_value());
                REQUIRE(
                    status->value("message", "").find("deliveryEpoch") !=
                    std::string::npos);
                REQUIRE(wsClient.receivedTileCount() == 0);
                wsClient.stop();
            }

            // WebSocket tiles: staged bucket requests are rejected after the protocol-3 cutover.
            {
                auto req = nlohmann::json::object({
                    {"requests", nlohmann::json::array({nlohmann::json::object({
                        {"mapId", "Tropico"},
                        {"layerId", "WayLayer"},
                        {"tileIdsByNextStage", nlohmann::json::array({
                            nlohmann::json::array({kHttpTileIdValue}),
                        })},
                    })})},
                }).dump();

                auto [status, wsTileCount] = runWsTilesRequest(true, req);
                REQUIRE(wsTileCount == 0);
                REQUIRE(status["requests"].empty());
                REQUIRE(status["message"].get<std::string>().find("tileIdsByNextStage") !=
                        std::string::npos);
            }

            // Reset authorization is layered, and the next ordinary request
            // must miss the cleared service cache and reach the datasource.
            {
                SyncHttpClient resetClient(
                    "127.0.0.1",
                    service.port());
                auto const resetTile =
                    TileId::fromValue(131079);
                auto const resetKey =
                    MapPartitionKey(LayerType::Features, "Tropico", "WayLayer", resetTile);
                auto loadResetTile = [&]
                {
                    auto [request, receivedTileCount] = countReceivedTiles(
                        goodClient,
                        "Tropico",
                        "WayLayer",
                        std::vector<PartitionId>{resetTile});
                    REQUIRE(
                        request->getStatus() ==
                        RequestStatus::Success);
                    REQUIRE(receivedTileCount == 1);
                };

                auto const callsBefore =
                    remoteDataSource->getCalls(resetKey);
                loadResetTile();
                auto const callsAfterWarm =
                    remoteDataSource->getCalls(resetKey);
                REQUIRE(callsAfterWarm == callsBefore + 1);
                loadResetTile();
                REQUIRE(
                    remoteDataSource->getCalls(resetKey) ==
                    callsAfterWarm);

                auto [missingGateResult, missingGate] =
                    resetClient.postJson(
                        "/cache/reset",
                        R"({"mapId":"Tropico"})",
                        {{"X-USER-ROLE", "Tropico-Viewer"}});
                REQUIRE(missingGateResult == drogon::ReqResult::Ok);
                REQUIRE(missingGate->statusCode() == drogon::k403Forbidden);

                auto [wrongGateResult, wrongGate] =
                    resetClient.postJson(
                        "/cache/reset",
                        R"({"mapId":"Tropico"})",
                        {
                            {"X-CACHE-ROLE", "resetter-extra"},
                            {"X-USER-ROLE", "Tropico-Viewer"},
                        });
                REQUIRE(wrongGateResult == drogon::ReqResult::Ok);
                REQUIRE(wrongGate->statusCode() == drogon::k403Forbidden);

                auto [missingMapAuthResult, missingMapAuth] =
                    resetClient.postJson(
                        "/cache/reset",
                        R"({"mapId":"Tropico"})",
                        {{"X-CACHE-ROLE", "resetter"}});
                REQUIRE(missingMapAuthResult == drogon::ReqResult::Ok);
                REQUIRE(missingMapAuth->statusCode() == drogon::k404NotFound);

                auto const resetHeaders =
                    std::vector<std::pair<std::string, std::string>>{
                        {"X-CACHE-ROLE", "resetter"},
                        {"X-USER-ROLE", "Tropico-Viewer"},
                    };
                auto [malformedResult, malformed] =
                    resetClient.postJson(
                        "/cache/reset",
                        R"({"mapId":42})",
                        resetHeaders);
                REQUIRE(malformedResult == drogon::ReqResult::Ok);
                REQUIRE(malformed->statusCode() == drogon::k400BadRequest);

                auto [unknownResult, unknown] =
                    resetClient.postJson(
                        "/cache/reset",
                        R"({"mapId":"UnknownMap"})",
                        resetHeaders);
                REQUIRE(unknownResult == drogon::ReqResult::Ok);
                REQUIRE(unknown->statusCode() == drogon::k404NotFound);

                auto [resetResult, resetResponse] =
                    resetClient.postJson(
                        "/cache/reset",
                        R"({"mapId":"Tropico"})",
                        resetHeaders);
                REQUIRE(resetResult == drogon::ReqResult::Ok);
                REQUIRE(resetResponse->statusCode() == drogon::k204NoContent);

                loadResetTile();
                REQUIRE(
                    remoteDataSource->getCalls(resetKey) ==
                    callsAfterWarm + 1);

                auto [alternativeResult, alternativeResponse] =
                    resetClient.postJson(
                        "/cache/reset",
                        R"({"mapId":"Tropico"})",
                        {
                            {"x-cache-group", "operators"},
                            {"x-user-role", "Tropico-Viewer"},
                        });
                REQUIRE(alternativeResult == drogon::ReqResult::Ok);
                REQUIRE(alternativeResponse->statusCode() == drogon::k204NoContent);
            }
        }

        service.remove(remoteDataSource);
    }
}

TEST_CASE("Cache reset configuration fails closed", "[Configuration][Cache]")
{
    HttpServiceConfig enabledWithoutGate;
    enabledWithoutGate.cacheResetEnabled = true;

    REQUIRE_THROWS_AS(
        HttpService(
            std::make_shared<MemCache>(),
            enabledWithoutGate),
        std::invalid_argument);

    HttpServiceConfig disabledByDefault;
    REQUIRE_NOTHROW(
        HttpService(
            std::make_shared<MemCache>(),
            disabledByDefault));
}

TEST_CASE("Runtime static mounts can opt into writes", "[StaticMount]")
{
    auto& service = test::httpService();
    REQUIRE(service.isRunning() == true);

    auto tempDir = fs::current_path() / test::generateTimestampedDirectoryName("mapget_test_static_mount");
    auto stylesDir = tempDir / "styles";
    fs::create_directories(stylesDir);
    auto writableFile = stylesDir / "writable.yaml";
    auto readOnlyFile = tempDir / "readonly.yaml";
    {
        std::ofstream(writableFile) << "before";
        std::ofstream(readOnlyFile) << "unchanged";
    }

    auto const readOnlyPrefix = "/test-static";
    auto const writablePrefix = readOnlyPrefix + std::string("/styles");
    struct MountGuard {
        std::string writablePrefix;
        std::string readOnlyPrefix;
        fs::path tempDir;

        /** Explicit cleanup reports failures to the test on its normal exit path. */
        void cleanup()
        {
            removeStaticMount(writablePrefix);
            removeStaticMount(readOnlyPrefix);
            fs::remove_all(tempDir);
        }

        /** Best-effort cleanup during unwinding must preserve the original test failure. */
        ~MountGuard()
        {
            try {
                cleanup();
            }
            catch (...) {
                // Normal-path cleanup is checked explicitly below.
            }
        }
    } guard{writablePrefix, readOnlyPrefix, tempDir};
    REQUIRE(ensureStaticMount(readOnlyPrefix, tempDir));
    REQUIRE(ensureStaticMount(writablePrefix, stylesDir, StaticMountAccess::ReadWrite));

    SyncHttpClient client("127.0.0.1", service.port());
    auto [writeResult, writeResponse] = client.putText(
        writablePrefix + std::string("/writable.yaml"),
        "after");
    REQUIRE(writeResult == drogon::ReqResult::Ok);
    REQUIRE(writeResponse != nullptr);
    REQUIRE(writeResponse->statusCode() == drogon::k200OK);

    std::ifstream updatedFile(writableFile);
    REQUIRE(std::string(std::istreambuf_iterator<char>(updatedFile), {}) == "after");

    auto [getResult, getResponse] = client.get(writablePrefix + std::string("/writable.yaml"));
    REQUIRE(getResult == drogon::ReqResult::Ok);
    REQUIRE(getResponse != nullptr);
    REQUIRE(getResponse->body() == "after");
    REQUIRE(getResponse->getHeader("Cache-Control") == "no-store");

    auto [readOnlyResult, readOnlyResponse] = client.putText(
        readOnlyPrefix + std::string("/readonly.yaml"),
        "overwritten");
    REQUIRE(readOnlyResult == drogon::ReqResult::Ok);
    REQUIRE(readOnlyResponse != nullptr);
    REQUIRE(readOnlyResponse->statusCode() == drogon::k403Forbidden);

    std::ifstream unchangedFile(readOnlyFile);
    REQUIRE(std::string(std::istreambuf_iterator<char>(unchangedFile), {}) == "unchanged");

    updatedFile.close();
    unchangedFile.close();

    // Force a real cleanup failure without changing permissions: a sharing
    // violation on Windows, and an overlong filename on POSIX. Windows can treat
    // malformed paths as "not found", which would not exercise the catch path.
    {
#ifdef _WIN32
        auto failurePath = tempDir / "cleanup-locked.tmp";
        auto handle = CreateFileW(
            failurePath.c_str(), GENERIC_READ, 0, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        REQUIRE(handle != INVALID_HANDLE_VALUE);
        auto closeHandle = [](void* value) { CloseHandle(value); };
        std::unique_ptr<void, decltype(closeHandle)> lockedFile(handle, closeHandle);
#else
        auto failurePath = tempDir / std::string(4096, 'x');
#endif
        MountGuard failing{writablePrefix, readOnlyPrefix, failurePath};
        CHECK_THROWS_AS(failing.cleanup(), fs::filesystem_error);
    }
    guard.cleanup();
}

TEST_CASE("Startup root static mounts serve nested files", "[StaticMount]")
{
    auto& service = test::httpService();
    REQUIRE(service.isRunning() == true);

    SyncHttpClient client("127.0.0.1", service.port());
    auto [result, response] = client.get("/styles/nested.yaml");
    REQUIRE(result == drogon::ReqResult::Ok);
    REQUIRE(response != nullptr);
    REQUIRE(response->statusCode() == drogon::k200OK);
    REQUIRE(response->body().starts_with("nested startup mount"));
}

TEST_CASE("Configuration Endpoint Tests", "[Configuration]")
{
    auto& service = test::httpService();
    REQUIRE(service.isRunning() == true);

    SyncHttpClient cli("127.0.0.1", service.port());

    auto tempDir = fs::current_path() / test::generateTimestampedDirectoryName("mapget_test_http_config");
    fs::create_directory(tempDir);
    auto tempConfigPath = tempDir / "temp_config.yaml";
    auto tempMissingConfigPath = tempDir / "missing_config.yaml";

    DataSourceConfigService::get().reset();
    struct ConfigWatchGuard {
        ~ConfigWatchGuard() { DataSourceConfigService::get().end(); }
    } configWatchGuard;
    struct SchemaPatchGuard {
        ~SchemaPatchGuard() { DataSourceConfigService::get().setDataSourceConfigSchemaPatch(nlohmann::json::object()); }
    } schemaPatchGuard;
    struct EndpointToggleGuard {
        ~EndpointToggleGuard()
        {
            setGetConfigEndpointEnabled(true);
            setPostConfigEndpointEnabled(false);
        }
    } endpointToggleGuard;

    auto schemaPatch = nlohmann::json::parse(R"(
    {
        "properties": {
            "http-settings": {
                "type": "array"
            }
        },
        "required": ["sources", "http-settings"]
    }
    )");
    DataSourceConfigService::get().setDataSourceConfigSchemaPatch(schemaPatch);

    constexpr std::string_view publicFieldPath = "/extension/catalog";
    DataSourceConfigService::get().registerPublicConfigSection(
        "publicConfig",
        [](YAML::Node const& fullConfig) -> nlohmann::json {
            auto section = fullConfig["publicConfig"];
            if (!section || !section.IsMap() || section.size() == 0) {
                return nlohmann::json::object();
            }
            return yamlToJson(section, false);
        });
    DataSourceConfigService::get().registerPublicConfigSection(
        "capabilities",
        [path = std::string{publicFieldPath}](YAML::Node const& fullConfig) -> nlohmann::json {
            YAML::Node section{YAML::NodeType::Undefined};
            if (fullConfig.IsMap()) {
                for (auto const& entry : fullConfig) {
                    if (entry.first.IsScalar() && entry.first.Scalar() == "extensionConfig") {
                        section = entry.second;
                        break;
                    }
                }
            }
            YAML::Node catalog{YAML::NodeType::Undefined};
            if (section.IsMap()) {
                for (auto const& entry : section) {
                    if (entry.first.IsScalar() && entry.first.Scalar() == "catalog") {
                        catalog = entry.second;
                        break;
                    }
                }
            }
            auto& configService = DataSourceConfigService::get();
            return {{"configField", {
                {"configured", catalog.IsDefined()},
                {"valid", !catalog.IsDefined() || catalog.IsSequence()},
                {"write", isPostConfigEndpointEnabled()
                    && configService.hasPublicConfigFieldWriter(path)},
                {"endpoint", "/config"},
                {"method", "PATCH"},
                {"path", path},
                {"revision", DataSourceConfigService::get().getConfigFileRevision().value_or("")}
            }}};
        });
    DataSourceConfigService::get().registerPublicConfigFieldWriter(
        std::string{publicFieldPath},
        [](YAML::Node& fullConfig, nlohmann::json const& requested) {
            if (!requested.is_array()) {
                return DataSourceConfigService::PublicConfigWriteResult{
                    .error = "catalog must be an array"};
            }
            fullConfig["extensionConfig"]["catalog"] = jsonToYaml(requested);
            return DataSourceConfigService::PublicConfigWriteResult{
                .canonicalValue = requested};
        });

    auto writeConfigFile = [&](std::string const& contents) {
        std::ofstream configFile(tempConfigPath);
        configFile << contents;
        configFile.flush();
        configFile.close();
#ifndef _WIN32
        int fd = open(tempConfigPath.c_str(), O_RDONLY);
        if (fd != -1) {
            fsync(fd);
            close(fd);
        }
#endif
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    };

    auto getConfigPayload = [&](std::vector<std::pair<std::string, std::string>> headers = {}) {
        auto [result, res] = cli.get("/config", std::move(headers));
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(res != nullptr);
        REQUIRE(res->statusCode() == drogon::k200OK);
        REQUIRE(res->getHeader("Cache-Control") == "private, no-store");
        return nlohmann::json::parse(std::string(res->body()));
    };

    auto requireUnavailablePayload = [&](
        std::string_view reason,
        bool expectPublicConfig = false,
        bool expectReadOnly = true,
        bool expectSchema = false) {
        auto payload = getConfigPayload();
        REQUIRE(payload["datasourceConfigUnavailable"].get<bool>() == true);
        REQUIRE(payload["datasourceConfigUnavailableReason"].get<std::string>() == reason);
        REQUIRE(payload["model"] == nlohmann::json::object());
        REQUIRE(payload["readOnly"].get<bool>() == expectReadOnly);
        if (expectSchema) {
            REQUIRE(payload["schema"].is_object());
            REQUIRE(payload["schema"].empty() == false);
        }
        else {
            REQUIRE(payload["schema"] == nlohmann::json::object());
        }
        if (expectPublicConfig) {
            REQUIRE(payload["publicConfig"]["featureFlag"].get<bool>() == true);
        }
        else {
            REQUIRE(payload["publicConfig"] == nlohmann::json::object());
        }
    };

    writeConfigFile(
        "sources: []\n"
        "http-settings:\n"
        "  - password: hunter2\n"
        "    apiKey: camel-secret\n"
        "    oauth2:\n"
        "      clientSecret: oauth-secret\n"
        "publicConfig:\n"
        "  featureFlag: true\n"
        "  catalog: []\n");
    DataSourceConfigService::get().loadConfig(tempConfigPath.string());
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    SECTION("Get Configuration - Config File Missing")
    {
        DataSourceConfigService::get().loadConfig(tempMissingConfigPath.string());
        requireUnavailablePayload("configFileMissing");
    }

    SECTION("Get Configuration - Endpoint disabled returns flagged 200")
    {
        setGetConfigEndpointEnabled(false);
        requireUnavailablePayload("getConfigDisabled", true);
    }

    SECTION("Get Configuration - Endpoint hidden but POST enabled returns writable empty model")
    {
        setGetConfigEndpointEnabled(false);
        setPostConfigEndpointEnabled(true);
        requireUnavailablePayload("getConfigDisabled", true, false, true);
    }

    SECTION("Get Configuration - No Config File Path Set")
    {
        DataSourceConfigService::get().loadConfig("");
        requireUnavailablePayload("configPathUnset");
    }

    SECTION("Get Configuration - Validation failure is flagged")
    {
        writeConfigFile("sources: []\n");
        DataSourceConfigService::get().loadConfig(tempConfigPath.string());
        requireUnavailablePayload("configValidationFailed");
    }

    SECTION("Get Configuration - Success")
    {
        auto payload = getConfigPayload();
        REQUIRE(payload["datasourceConfigUnavailable"].get<bool>() == false);
        REQUIRE(payload["datasourceConfigUnavailableReason"].is_null());
        REQUIRE(payload["readOnly"].get<bool>() == true);
        REQUIRE(payload["model"].contains("sources"));
        REQUIRE(payload["model"].contains("http-settings"));
        REQUIRE(payload["model"].contains("publicConfig") == false);
        REQUIRE(payload["publicConfig"]["featureFlag"].get<bool>() == true);

        auto body = payload.dump();
        REQUIRE(body.find("hunter2") == std::string::npos);
        REQUIRE(body.find("camel-secret") == std::string::npos);
        REQUIRE(body.find("oauth-secret") == std::string::npos);

        auto settings = payload["model"]["http-settings"][0];
        auto passwordToken = settings["password"].get<std::string>();
        auto apiKeyToken = settings["apiKey"].get<std::string>();
        auto clientSecretToken = settings["oauth2"]["clientSecret"].get<std::string>();
        REQUIRE(passwordToken.starts_with("MASKED:"));
        REQUIRE(apiKeyToken.starts_with("MASKED:"));
        REQUIRE(clientSecretToken.starts_with("MASKED:"));
        REQUIRE(passwordToken != apiKeyToken);
        REQUIRE(apiKeyToken != clientSecretToken);
    }

    SECTION("Get Configuration - Cache reset capability is caller specific")
    {
        auto unavailable = getConfigPayload();
        REQUIRE(unavailable["capabilities"]["cacheReset"] == false);

        auto available = getConfigPayload({
            {"X-CACHE-ROLE", "resetter"},
        });
        REQUIRE(available["capabilities"]["cacheReset"] == true);
    }

    SECTION("Get Configuration - Public section serializer exceptions are tolerated")
    {
        struct ThrowingSectionError : std::runtime_error {
            using std::runtime_error::runtime_error;
        };

        DataSourceConfigService::get().registerPublicConfigSection(
            "throwingSection",
            [](YAML::Node const&) -> nlohmann::json { throw ThrowingSectionError("boom"); });

        auto payload = getConfigPayload();
        REQUIRE(payload["datasourceConfigUnavailable"].get<bool>() == false);
        REQUIRE(payload["throwingSection"] == nlohmann::json::object());
    }

    SECTION("Post Configuration - Not Enabled")
    {
        setPostConfigEndpointEnabled(false);
        REQUIRE(getConfigPayload()["capabilities"]["configField"]["write"] == false);
        auto [result, res] = cli.postJson("/config", "");
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(res != nullptr);
        REQUIRE(res->statusCode() == drogon::k403Forbidden);

        auto [patchResult, patchResponse] = cli.patchJson(
            "/config",
            nlohmann::json{{"path", publicFieldPath}, {"value", nlohmann::json::array()}}.dump(),
            {{"If-Match", "unused"}});
        REQUIRE(patchResult == drogon::ReqResult::Ok);
        REQUIRE(patchResponse->statusCode() == drogon::k403Forbidden);
    }

    SECTION("Registered-field PATCH requires a current revision and preserves config state")
    {
        setPostConfigEndpointEnabled(true);
        auto payload = getConfigPayload();
        auto const capability = payload["capabilities"]["configField"];
        REQUIRE(capability["configured"] == false);
        REQUIRE(capability["valid"] == true);
        REQUIRE(capability["write"] == true);
        auto const revision = capability["revision"].get<std::string>();
        REQUIRE_FALSE(revision.empty());

        auto const emptyPatch = nlohmann::json{
            {"path", publicFieldPath},
            {"value", nlohmann::json::array()}};
        auto [missingResult, missing] = cli.patchJson("/config", emptyPatch.dump());
        REQUIRE(missingResult == drogon::ReqResult::Ok);
        REQUIRE(missing->statusCode() == drogon::k428PreconditionRequired);

        auto [staleResult, stale] = cli.patchJson(
            "/config",
            emptyPatch.dump(),
            {{"If-Match", "stale"}});
        REQUIRE(staleResult == drogon::ReqResult::Ok);
        REQUIRE(stale->statusCode() == drogon::k412PreconditionFailed);

        std::atomic_size_t datasourceNotifications{0};
        auto subscription = DataSourceConfigService::get().subscribe(
            [&](auto const&) { ++datasourceNotifications; });
        auto const notificationsBeforeWrite = datasourceNotifications.load();

#ifndef _WIN32
        fs::permissions(tempConfigPath, fs::perms::owner_read | fs::perms::owner_write);
#endif
        nlohmann::json catalog = nlohmann::json::array({{{
            "id", "network"},
            {"name", "Network"},
            {"enabled", true},
            {"layerPresets", nlohmann::json::array({{{
                "layerId", "Lane"},
                {"styleId", "Lanes"},
                {"presetId", "topology"}}})}}});
        auto [writeResult, written] = cli.patchJson(
            "/config",
            nlohmann::json{{"path", publicFieldPath}, {"value", catalog}}.dump(),
            {{"If-Match", "\"" + revision + "\""}});
        REQUIRE(writeResult == drogon::ReqResult::Ok);
        REQUIRE(written->statusCode() == drogon::k200OK);
        auto response = nlohmann::json::parse(std::string(written->body()));
        REQUIRE(response["path"].get<std::string>() == publicFieldPath);
        REQUIRE(response["value"] == catalog);
        REQUIRE(response["revision"].get<std::string>() != revision);
        REQUIRE(written->getHeader("ETag") == "\"" + response["revision"].get<std::string>() + "\"");

        std::this_thread::sleep_for(std::chrono::milliseconds(750));
        REQUIRE(datasourceNotifications == notificationsBeforeWrite);
        auto stored = YAML::LoadFile(tempConfigPath.string());
        REQUIRE(yamlToJson(stored["extensionConfig"]["catalog"], false) == catalog);
        REQUIRE(stored["publicConfig"]["featureFlag"].as<bool>());
        REQUIRE(stored["http-settings"][0]["password"].as<std::string>() == "hunter2");
#ifndef _WIN32
        REQUIRE(
            (fs::status(tempConfigPath).permissions() & fs::perms::owner_all)
            == (fs::perms::owner_read | fs::perms::owner_write));
#endif
    }

    SECTION("Registered-field PATCH rejects malformed and unregistered requests")
    {
        setPostConfigEndpointEnabled(true);
        auto const revision = DataSourceConfigService::get().getConfigFileRevision().value();
        std::ifstream original(tempConfigPath, std::ios::binary);
        std::string const originalContents(
            std::istreambuf_iterator<char>(original), {});

        auto [invalidResult, invalid] = cli.patchJson(
            "/config",
            nlohmann::json{{"path", publicFieldPath}}.dump(),
            {{"If-Match", revision}});
        REQUIRE(invalidResult == drogon::ReqResult::Ok);
        REQUIRE(invalid->statusCode() == drogon::k400BadRequest);

        auto [unknownResult, unknown] = cli.patchJson(
            "/config",
            nlohmann::json{{"path", "/unregistered/value"}, {"value", 1}}.dump(),
            {{"If-Match", revision}});
        REQUIRE(unknownResult == drogon::ReqResult::Ok);
        REQUIRE(unknown->statusCode() == drogon::k400BadRequest);

        std::ifstream unchanged(tempConfigPath, std::ios::binary);
        REQUIRE(std::string(std::istreambuf_iterator<char>(unchanged), {}) == originalContents);
    }

    SECTION("Registered-field PATCH restores original bytes after canonical read-back failure")
    {
        setPostConfigEndpointEnabled(true);
        auto const revision = DataSourceConfigService::get().getConfigFileRevision().value();
        std::ifstream original(tempConfigPath, std::ios::binary);
        std::string const originalContents(
            std::istreambuf_iterator<char>(original), {});
#ifndef _WIN32
        auto const originalPermissions = fs::status(tempConfigPath).permissions();
#endif
        auto calls = std::make_shared<size_t>(0);
        DataSourceConfigService::get().registerPublicConfigFieldWriter(
            std::string{publicFieldPath},
            [calls](YAML::Node& fullConfig, nlohmann::json const& requested) {
                if ((*calls)++ > 0) {
                    return DataSourceConfigService::PublicConfigWriteResult{
                        .error = "intentional read-back failure"};
                }
                fullConfig["extensionConfig"]["catalog"] = jsonToYaml(requested);
                return DataSourceConfigService::PublicConfigWriteResult{
                    .canonicalValue = requested};
            });

        auto [result, response] = cli.patchJson(
            "/config",
            nlohmann::json{
                {"path", publicFieldPath},
                {"value", nlohmann::json::array({"will-roll-back"})}}.dump(),
            {{"If-Match", revision}});
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(response->statusCode() == drogon::k500InternalServerError);

        std::ifstream restored(tempConfigPath, std::ios::binary);
        REQUIRE(std::string(std::istreambuf_iterator<char>(restored), {}) == originalContents);
#ifndef _WIN32
        REQUIRE(fs::status(tempConfigPath).permissions() == originalPermissions);
#endif
        REQUIRE(DataSourceConfigService::get().getConfigFileRevision() == revision);
    }

    SECTION("Post Configuration - Invalid JSON Format")
    {
        setPostConfigEndpointEnabled(true);
        auto [result, res] = cli.postJson("/config", "this is not valid json");
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(res != nullptr);
        REQUIRE(res->statusCode() == drogon::k400BadRequest);
        REQUIRE(std::string(res->body()).find("Invalid JSON format") != std::string::npos);
    }

    SECTION("Post Configuration - Missing Sources")
    {
        setPostConfigEndpointEnabled(true);
        auto [result, res] = cli.postJson("/config", R"({"http-settings": []})");
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(res != nullptr);
        REQUIRE(res->statusCode() == drogon::k500InternalServerError);
        REQUIRE(std::string(res->body()).starts_with("Validation failed"));
    }

    SECTION("Post Configuration - Missing Http Settings")
    {
        setPostConfigEndpointEnabled(true);
        auto [result, res] = cli.postJson("/config", R"({"sources": []})");
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(res != nullptr);
        REQUIRE(res->statusCode() == drogon::k500InternalServerError);
        REQUIRE(std::string(res->body()).starts_with("Validation failed"));
    }

    SECTION("Post Configuration - Valid JSON Config preserves registered public sections")
    {
        setPostConfigEndpointEnabled(true);
        auto payload = getConfigPayload();
        auto settings = payload["model"]["http-settings"][0];
        auto newConfig = nlohmann::json::object({
            {"sources", nlohmann::json::array({
                nlohmann::json::object({{"type", "TestDataSource"}})
            })},
            {"http-settings", nlohmann::json::array({
                nlohmann::json::object({
                    {"scope", "https://example.com"},
                    {"password", settings["password"].get<std::string>()},
                    {"apiKey", settings["apiKey"].get<std::string>()},
                    {"oauth2", nlohmann::json::object({
                        {"clientSecret", settings["oauth2"]["clientSecret"].get<std::string>()}
                    })}
                })
            })}
        });

        auto [result, res] = cli.postJson("/config", newConfig.dump());
        REQUIRE(result == drogon::ReqResult::Ok);
        REQUIRE(res != nullptr);
        REQUIRE(res->statusCode() == drogon::k200OK);
        REQUIRE(std::string(res->body()) == "Configuration updated and applied successfully.");

        std::ifstream config(*mapget::DataSourceConfigService::get().getConfigFilePath());
        std::stringstream configContentStream;
        configContentStream << config.rdbuf();
        auto configContent = configContentStream.str();
        REQUIRE(configContent.find("hunter2") != std::string::npos);
        REQUIRE(configContent.find("camel-secret") != std::string::npos);
        REQUIRE(configContent.find("oauth-secret") != std::string::npos);
        REQUIRE(configContent.find("MASKED:") == std::string::npos);
        REQUIRE(configContent.find("publicConfig") != std::string::npos);
        REQUIRE(configContent.find("featureFlag") != std::string::npos);
        auto stored = YAML::Load(configContent);
        REQUIRE(yamlToJson(stored["publicConfig"]["catalog"], false)
            == nlohmann::json::array());
    }

    DataSourceConfigService::get().end();
    fs::remove_all(tempDir);
}

TEST_CASE("Interactive requests serve selected roots independently of spatial preferences", "[Coverage][HttpDataSource]")
{
    auto& service = test::httpService();
    auto source = std::make_shared<BlockingInteractiveDataSource>("SpatialTransportMap", true);
    source->releaseAll();
    service.add(source);
    auto cleanup = [&service, &source](auto*) { service.remove(source); };
    std::unique_ptr<BlockingInteractiveDataSource, decltype(cleanup)> owner(source.get(), cleanup);
    auto const outside = TileId::fromValue(kSecondHttpTileIdValue);
    HttpClient http("127.0.0.1", service.port());
    auto request = std::make_shared<LayerTilesRequest>("SpatialTransportMap", "BlockingLayer", std::vector<PartitionId>{outside});
    size_t delivered = 0;
    request->onFeatureLayer([&](auto) { ++delivered; });
    http.request(request);
    CHECK(request->getStatus() == RequestStatus::Success);
    CHECK(delivered == 1);

    WsTilesClient ws(service.port(), source->info().getLayer("BlockingLayer"));
    REQUIRE(ws.connect(true));
    auto send = [&](bool limit) {
        ws.resetStatus(); ws.resetTileCount();
        nlohmann::json item{{"mapId", "SpatialTransportMap"}, {"layerId", "BlockingLayer"},
            {"tileIds", {outside.value()}}, {"spatialExtentPolicy", {{"defaultLimit", limit}}}};
        ws.send(nlohmann::json{{"requests", nlohmann::json::array({item})}}.dump());
        REQUIRE(ws.waitForDone(std::chrono::seconds(5)));
    };
    send(true);
    CHECK(ws.receivedTileCount() == 1);
    CHECK(source->fillCount(outside) == 1);
    send(false);
    CHECK(ws.receivedTileCount() == 0);
    CHECK(source->fillCount(outside) == 1);
    send(true);
    CHECK(ws.receivedTileCount() == 0);
    CHECK(source->fillCount(outside) == 1);
    ws.stop();
}
