#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "mapget/model/featurelayer-filter.h"
#include "mapget/model/featureid.h"
#include "mapget/service/memcache.h"
#include "mapget/service/service.h"
#include "../../libs/http-service/src/tiles-request-json.h"



using namespace mapget;

namespace
{

TileId firstTile()
{
    return TileId::fromTileXY(1, 0, 1);
}

TileId secondTile()
{
    return TileId::fromTileXY(2, 0, 1);
}

std::vector<PartitionId> tileSequence(size_t count)
{
    std::vector<PartitionId> result;
    result.reserve(count);
    for (size_t index = 0; index < count; ++index) {
        result.push_back(TileId::fromTileXY(static_cast<int>(index + 1), 0, 6));
    }
    return result;
}

DataSourceInfo filterDataSourceInfo(
    std::string const& stringPoolId =
        "FilterServicePool",
    bool addOn = false)
{
    auto json = nlohmann::json::parse(R"({
        "stringPoolId": "placeholder",
        "mapId": "FilterMap",
        "maxParallelJobs": 1,
        "layers": {
            "Road": {
                "type": "Features",
                "featureTypes": [{
                    "name": "Road",
                    "uniqueIdCompositions": [[
                        {
                            "partId": "tileId",
                            "description": "Synthetic tile id.",
                            "datatype": "U32"
                        },
                        {
                            "partId": "roadId",
                            "description": "Synthetic road id.",
                            "datatype": "U64"
                        }
                    ], [
                        {
                            "partId": "tileId",
                            "description": "Synthetic tile id.",
                            "datatype": "U32"
                        },
                        {
                            "partId": "externalRoadId",
                            "description": "Synthetic secondary road id.",
                            "datatype": "U64"
                        }
                    ]]
                }]
            }
        }
    })");
    json["stringPoolId"] = stringPoolId;
    json["addOn"] = addOn;
    return DataSourceInfo::fromJson(json);
}

class FilterDataSource : public DataSource
{
public:
    explicit FilterDataSource(
        std::string stringPoolId =
            "FilterServicePool",
        bool addOn = false)
        : info_(
              filterDataSourceInfo(
                  stringPoolId,
                  addOn))
    {}

    DataSourceInfo info() override
    {
        return info_;
    }

    void fill(PartitionFeatureLayer::Ptr const& tile) override
    {
        {
            std::lock_guard lock(mutex_);
            requestedTiles_.push_back(tile->tileId());
        }

        tile->setInfo("Producer/backend", "synthetic");
        auto feature = tile->newFeature(
            "Road",
            {
                {
                    "tileId",
                    static_cast<int64_t>(
                        tile->tileId().value())},
                {"roadId", int64_t{42}},
            });
        auto geometry = tile->newGeometry(GeomType::Line, 2);
        geometry->setName("centerline");
        geometry->append(Point{11.0, 48.0, 0.0});
        geometry->append(Point{11.1, 48.1, 0.0});
        feature->addGeometry(geometry);
        auto attribute =
            feature->attributeLayers()
                ->newLayer("rules")
                ->newAttribute("speedLimit");
        attribute->addField(
            "limit",
            tile->newValue(int64_t{80}));
    }

    void fill(PartitionSourceDataLayer::Ptr const&) override
    {
        throw std::runtime_error(
            "FilterDataSource does not provide source-data tiles");
    }

    std::vector<PartitionId> requestedTiles() const
    {
        std::lock_guard lock(mutex_);
        return requestedTiles_;
    }

private:
    DataSourceInfo info_;
    mutable std::mutex mutex_;
    std::vector<PartitionId> requestedTiles_;
};

class FailingFilterDataSource : public FilterDataSource
{
public:
    FailingFilterDataSource()
        : FilterDataSource("FailingFilterPool")
    {}

    void fill(PartitionFeatureLayer::Ptr const&) override
    {
        ++attempts_;
        throw std::runtime_error(
            "synthetic source failure");
    }

    size_t attempts() const
    {
        return attempts_;
    }

private:
    std::atomic_size_t attempts_ = 0;
};

/** Returns an expiring error tile until the test restores the source. */
class ErrorReportingFilterDataSource : public FilterDataSource
{
public:
    /** Preserve the normal filter fixture's metadata with a separate string pool. */
    explicit ErrorReportingFilterDataSource(
        std::optional<std::chrono::milliseconds> errorTtl = std::nullopt)
        : FilterDataSource("ErrorReportingFilterPool"), errorTtl_(errorTtl)
    {
    }

    /** Report a source error in the tile payload, as remote datasources do. */
    void fill(TileFeatureLayer::Ptr const& tile) override
    {
        if (recovered_ || tile->tileId() != firstTile()) {
            FilterDataSource::fill(tile);
        }
        else {
            tile->setTtl(errorTtl_);
            tile->setError("synthetic recoverable tile error");
            tile->setErrorCode(503);
        }
    }

    /** Make subsequent loads succeed without replacing the source or cache. */
    void recover() { recovered_ = true; }

private:
    std::optional<std::chrono::milliseconds> errorTtl_;
    std::atomic_bool recovered_ = false;
};

class VersionedFilterDataSource : public FilterDataSource
{
public:
    VersionedFilterDataSource(
        std::string stringPoolId,
        std::string revision)
        : FilterDataSource(std::move(stringPoolId)),
          revision_(std::move(revision))
    {}

    void fill(PartitionFeatureLayer::Ptr const& tile) override
    {
        FilterDataSource::fill(tile);
        tile->setInfo(
            "Producer/revision",
            revision_);
    }

private:
    std::string revision_;
};

class LifetimeFilterDataSource : public FilterDataSource
{
public:
    LifetimeFilterDataSource(
        std::string stringPoolId,
        std::chrono::system_clock::time_point timestamp,
        std::chrono::milliseconds ttl,
        bool addOn = false)
        : FilterDataSource(std::move(stringPoolId), addOn),
          timestamp_(timestamp),
          ttl_(ttl)
    {}

    void fill(PartitionFeatureLayer::Ptr const& tile) override
    {
        FilterDataSource::fill(tile);
        tile->setTimestamp(timestamp_);
        tile->setTtl(ttl_);
    }

private:
    std::chrono::system_clock::time_point timestamp_;
    std::chrono::milliseconds ttl_;
};

class BlockingResetDataSource : public FilterDataSource
{
public:
    BlockingResetDataSource()
        : FilterDataSource("BlockingResetPool")
    {}

    void fill(PartitionFeatureLayer::Ptr const& tile) override
    {
        auto const fillNumber =
            fillCount_.fetch_add(1) + 1;
        FilterDataSource::fill(tile);
        if (fillNumber == 1) {
            std::unique_lock lock(mutex_);
            firstStarted_ = true;
            changed_.notify_all();
            changed_.wait(lock, [&] {
                return releaseFirst_;
            });
            tile->setInfo("Producer/revision", "stale");
            return;
        }
        tile->setInfo("Producer/revision", "fresh");
    }

    [[nodiscard]] bool waitForFirstStart()
    {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(
            lock,
            std::chrono::seconds(5),
            [&] {
                return firstStarted_;
            });
    }

    void releaseFirst()
    {
        {
            std::lock_guard lock(mutex_);
            releaseFirst_ = true;
        }
        changed_.notify_all();
    }

    [[nodiscard]] size_t fillCount() const
    {
        return fillCount_;
    }

private:
    std::atomic_size_t fillCount_ = 0;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool firstStarted_ = false;
    bool releaseFirst_ = false;
};

class OutOfOrderFilterDataSource : public FilterDataSource
{
public:
    OutOfOrderFilterDataSource()
        : FilterDataSource("OutOfOrderFilterPool"),
          info_(filterDataSourceInfo("OutOfOrderFilterPool"))
    {
        info_.maxParallelJobs_ = 2;
    }

    DataSourceInfo info() override
    {
        return info_;
    }

    void fill(PartitionFeatureLayer::Ptr const& tile) override
    {
        if (tile->tileId() == firstTile()) {
            FilterDataSource::fill(tile);
            std::unique_lock lock(mutex_);
            firstStarted_ = true;
            changed_.notify_all();
            changed_.wait(lock, [&] {
                return releaseFirst_;
            });
            return;
        }
        if (tile->tileId() == secondTile()) {
            // Admission is request-ordered, but two admitted workers may enter
            // their virtual fill calls in either OS scheduling order. Anchor
            // this fixture at the first tile's start so the test measures
            // completion/result ordering rather than thread-entry jitter.
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [&] {
                return firstStarted_;
            });
            lock.unlock();
            FilterDataSource::fill(tile);
            lock.lock();
            secondCompleted_ = true;
            changed_.notify_all();
            return;
        }
        FilterDataSource::fill(tile);
    }

    bool waitForSecondCompletion(
        std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, timeout, [&] {
            return firstStarted_ && secondCompleted_;
        });
    }

    void releaseFirst()
    {
        {
            std::lock_guard lock(mutex_);
            releaseFirst_ = true;
        }
        changed_.notify_all();
    }

private:
    DataSourceInfo info_;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool firstStarted_ = false;
    bool secondCompleted_ = false;
    bool releaseFirst_ = false;
};

class CanonicalLocateDataSource : public FilterDataSource
{
public:
    CanonicalLocateDataSource()
        : FilterDataSource("CanonicalLocatePool")
    {}

    /** This provider accepts complete declared identities, not arbitrary lookup keys. */
    std::vector<LocateCandidate> locate(
        LocateRequest const& request) override
    {
        requestedTypeId_ = request.typeId_;
        requestedFeatureId_ = request.featureId_;
        ParsedFeatureId parsed;
        if (!normalizeFeatureIdParts(
                request.typeId_, request.featureId_, *info().getLayer("Road"), parsed))
            return {};
        return {LocateCandidate(
            MapPartitionKey{LayerType::Features, "FilterMap", "Road", firstTile()},
            formatFeatureIdString(request.typeId_, request.featureId_))};
    }

    std::string requestedTypeId_;
    KeyValuePairs requestedFeatureId_;
};

/** Resolve partial/provider-specific keys without pretending they are complete feature IDs. */
class PartialLocateDataSource : public FilterDataSource
{
public:
    std::vector<LocateRequest> queries;
    std::function<void()> onLocate;

    /** Give replacements distinct namespaces while retaining the same map contract. */
    explicit PartialLocateDataSource(std::string pool = "PartialLocatePool")
        : FilterDataSource(std::move(pool))
    {}

    /** Plan one canonical result; deliberately leave layer/partition filtering to the service. */
    std::vector<LocateCandidate> locate(LocateRequest const& request) override
    {
        queries.push_back(request);
        if (onLocate)
            onLocate();
        if (request.typeId_ != "Road")
            return {};
        auto roadId = request.getIntIdPart("roadId");
        if (!roadId)
            roadId = request.getIntIdPart("externalRoadId");
        if (!roadId)
            roadId = request.getIntIdPart("backendRoadId");
        if (!roadId)
            return {};
        return {LocateCandidate(
            MapPartitionKey{LayerType::Features, "FilterMap", "Road", firstTile()},
            fmt::format("Road.{}.{}", firstTile().value(), *roadId))};
    }
};

class AttachmentFilterDataSource : public FilterDataSource
{
public:
    AttachmentFilterDataSource()
        : FilterDataSource("AttachmentFilterPool")
    {}

    void fill(PartitionFeatureLayer::Ptr const& tile) override
    {
        FilterDataSource::fill(tile);
        tile->setGlbAttachmentName(
            "synthetic.glb");
    }

    std::optional<AttachmentResponse> attachment(
        AttachmentRequest const& request) override
    {
        ++attachmentCalls_;
        if (request.name_ != "synthetic.glb") {
            return {};
        }
        return AttachmentResponse{
            .name_ = request.name_,
            .mimeType_ = "model/gltf-binary",
            .bytes_ =
                std::make_shared<
                    std::vector<uint8_t> const>(
                    std::initializer_list<uint8_t>{
                        0x67,
                        0x6c,
                        0x54,
                        0x46}),
            .etag_ = "\"synthetic\"",
        };
    }

    [[nodiscard]] size_t attachmentCalls() const
    {
        return attachmentCalls_;
    }

private:
    std::atomic_size_t attachmentCalls_ = 0;
};

class PointGroupDataSource : public DataSource
{
public:
    PointGroupDataSource(
        TileId westernTile,
        TileId easternTile,
        Point westernPoint,
        Point easternPoint,
        std::optional<TileId> limitingLifetimeTile = std::nullopt)
        : info_(filterDataSourceInfo("PointGroupPool")),
          westernTile_(westernTile),
          easternTile_(easternTile),
          westernPoint_(westernPoint),
          easternPoint_(easternPoint),
          limitingLifetimeTile_(limitingLifetimeTile)
    {}

    DataSourceInfo info() override
    {
        return info_;
    }

    void fill(PartitionFeatureLayer::Ptr const& tile) override
    {
        {
            std::lock_guard lock(mutex_);
            requestedTiles_.push_back(tile->tileId());
        }
        if (limitingLifetimeTile_) {
            tile->setTimestamp(
                std::chrono::system_clock::time_point{
                    std::chrono::seconds{4'000'000'000}});
            tile->setTtl(
                tile->tileId() == *limitingLifetimeTile_
                    ? std::chrono::milliseconds{1250}
                    : std::chrono::seconds{10});
        }
        std::optional<Point> point;
        if (tile->tileId() == westernTile_) {
            point = westernPoint_;
        }
        else if (tile->tileId() == easternTile_) {
            point = easternPoint_;
        }
        if (!point) {
            return;
        }

        auto feature = tile->newFeature(
            "Road",
            {
                {
                    "tileId",
                    static_cast<int64_t>(
                        tile->tileId().value())},
                {
                    "roadId",
                    tile->tileId() == westernTile_
                        ? int64_t{1}
                        : int64_t{2}},
            });
        auto geometry =
            tile->newGeometry(GeomType::Points, 1);
        geometry->setName("merge");
        geometry->append(*point);
        feature->addGeometry(geometry);
    }

    void fill(PartitionSourceDataLayer::Ptr const&) override
    {
        throw std::runtime_error(
            "PointGroupDataSource does not provide source-data tiles");
    }

    std::vector<PartitionId> requestedTiles() const
    {
        std::lock_guard lock(mutex_);
        return requestedTiles_;
    }

private:
    DataSourceInfo info_;
    TileId westernTile_;
    TileId easternTile_;
    Point westernPoint_;
    Point easternPoint_;
    std::optional<TileId> limitingLifetimeTile_;
    mutable std::mutex mutex_;
    std::vector<PartitionId> requestedTiles_;
};

class RelationDataSource : public DataSource
{
public:
    RelationDataSource(
        TileId first,
        TileId second,
        std::optional<TileId> failingTile = std::nullopt,
        std::optional<TileId> limitingLifetimeTile = std::nullopt,
        bool reportFailure = false)
        : info_(filterDataSourceInfo("RelationServicePool")),
          first_(first),
          second_(second),
          failingTile_(failingTile),
          limitingLifetimeTile_(limitingLifetimeTile),
          reportFailure_(reportFailure)
    {}

    DataSourceInfo info() override
    {
        return info_;
    }

    void fill(PartitionFeatureLayer::Ptr const& tile) override
    {
        {
            std::lock_guard lock(mutex_);
            requestedTiles_.push_back(
                tile->tileId());
        }
        if (limitingLifetimeTile_) {
            tile->setTimestamp(
                std::chrono::system_clock::time_point{
                    std::chrono::seconds{4'000'000'000}});
            tile->setTtl(
                tile->tileId() == *limitingLifetimeTile_
                    ? std::chrono::milliseconds{900}
                    : std::chrono::seconds{10});
        }
        if (failingTile_ &&
            tile->tileId() == *failingTile_)
        {
            if (reportFailure_) {
                tile->setError("synthetic relation target failure");
                return;
            }
            throw std::runtime_error(
                "synthetic relation target failure");
        }
        if (tile->tileId() != first_ &&
            tile->tileId() != second_)
        {
            return;
        }
        auto const roadId =
            tile->tileId() == first_
            ? int64_t{1}
            : int64_t{2};
        auto const otherRoadId =
            tile->tileId() == first_
            ? int64_t{2}
            : int64_t{1};
        auto const otherTile =
            tile->tileId() == first_
            ? second_
            : first_;
        auto feature = tile->newFeature(
            "Road",
            {
                {
                    "tileId",
                    static_cast<int64_t>(
                        tile->tileId().value())},
                {"roadId", roadId},
            });
        auto geometry =
            tile->newGeometry(
                GeomType::Points,
                1);
        geometry->setName("relation");
        auto const [longitude, latitude] =
            tile->tileId().centerWgs84();
        geometry->append(
            Point{longitude, latitude, 0.0});
        feature->addGeometry(geometry);
        feature->addRelation(
            "connected",
            tile->newFeatureId(
                "Road",
                {{"tileId", static_cast<int64_t>(otherTile.value())},
                 {"externalRoadId", otherRoadId}},
                relationTargetMap_));
    }

    void fill(PartitionSourceDataLayer::Ptr const&) override
    {
        throw std::runtime_error(
            "RelationDataSource does not provide source-data tiles");
    }

    std::vector<LocateCandidate> locate(
        LocateRequest const& request) override
    {
        ++locateCalls_;
        if (onLocate_) {
            onLocate_();
        }
        return locateResponse(request);
    }

    /** Replace the registration while a delivered source tile resolves its relation. */
    std::function<void()> onLocate_;

    /** Emit an unresolved foreign reference instead of the usual same-map target. */
    std::optional<std::string> relationTargetMap_;

    size_t locateCalls() const
    {
        return locateCalls_;
    }

    std::vector<PartitionId> requestedTiles() const
    {
        std::lock_guard lock(mutex_);
        return requestedTiles_;
    }

private:
    std::vector<LocateCandidate> locateResponse(
        LocateRequest const& request)
    {
        auto tileId =
            request.getIntIdPart("tileId");
        auto externalRoadId =
            request.getIntIdPart(
                "externalRoadId");
        if (!tileId ||
            !externalRoadId ||
            request.typeId_ != "Road")
        {
            return {};
        }
        return {LocateCandidate::fromFeatureIdExpression(
            MapPartitionKey(
                LayerType::Features,
                "FilterMap",
                "Road",
                TileId::fromValue(static_cast<int32_t>(*tileId))),
            "Road",
            "$features.*{typeId == 'Road' and roadId == locateRoadId}.id",
            {
                {"locateRoadId", *externalRoadId},
            })};
    }

    DataSourceInfo info_;
    TileId first_;
    TileId second_;
    std::optional<TileId> failingTile_;
    std::optional<TileId> limitingLifetimeTile_;
    bool reportFailure_;
    mutable std::mutex mutex_;
    std::vector<PartitionId> requestedTiles_;
    std::atomic_size_t locateCalls_ = 0;
};

FeatureLayerFilterRequest filterDefinition()
{
    return FeatureLayerFilterRequest{
        .filterId_ = "style:roads",
        .generation_ = 4,
        .channels_ = {
            FeatureLayerFilterChannel{
                .channelId_ = "roads",
                .featureFilter_ = "enabled",
                .entryFilter_ = "typeId == 'Road'",
                .scope_ = FeatureLayerFilterScope::Feature,
                .featureTypes_ = {"Road"},
                .featureFields_ = {"typeId"},
                .geometryName_ = "centerline",
            },
            FeatureLayerFilterChannel{
                .channelId_ = "speed-limits",
                .featureFilter_ = "enabled",
                .entryFilter_ = "$name == 'speedLimit'",
                .scope_ = FeatureLayerFilterScope::Attribute,
                .featureTypes_ = {"Road"},
                .featureFields_ = {"typeId"},
                .entryFields_ = {"limit", "$hasValidity"},
            },
        },
        .bindings_ = {{"enabled", true}},
    };
}

} // namespace

TEST_CASE(
    "Feature-restricted inspection responses preserve binary attribute values",
    "[Service][byte-array-clone]")
{
    /** Model a road-location ID and an unselected feature in the same cached source tile. */
    class BinaryAttributeDataSource : public FilterDataSource
    {
    public:
        /** Populate the normal geometry plus a nested 16-byte road-location identifier. */
        void fill(PartitionFeatureLayer::Ptr const& tile) override
        {
            FilterDataSource::fill(tile);
            auto locationId = tile->newObject();
            locationId->addField(
                "value",
                tile->newValue(
                    simfil::ByteArray::fromHex("012b20825d4a00d50000000000000000").value()));
            locationId->addField("branchId", tile->newValue(int64_t{0}));
            auto assignment = tile->newObject();
            assignment->addField("locationId", locationId);
            auto attributeValue = tile->newObject();
            attributeValue->addField("roadLocationId", assignment);
            tile->at(0)
                ->attributeLayers()
                ->newLayer("RoadCharacteristicsLayer")
                ->newAttribute("ROAD_LOCATION_ID")
                ->addField("attributeValue", attributeValue);
            tile->newFeature(
                "Road",
                {{"tileId", int64_t{tile->tileId().value()}}, {"roadId", int64_t{43}}});
        }
    };

    Service service(std::make_shared<MemCache>(32), false);
    auto dataSource = std::make_shared<BinaryAttributeDataSource>();
    service.add(dataSource);
    auto const featureId = "Road." + std::to_string(firstTile().value()) + ".42";
    /** Exercise the same response restriction used by inspection, without modifying the cache. */
    auto requestTile = [&](bool restricted)
    {
        auto request = std::make_shared<
            LayerTilesRequest>("FilterMap", "Road", std::vector<PartitionId>{firstTile()});
        if (restricted) {
            request->featureIdsByTile_[firstTile()] = {featureId};
        }
        PartitionFeatureLayer::Ptr result;
        request->onFeatureLayer([&](PartitionFeatureLayer::Ptr tile) { result = std::move(tile); });
        REQUIRE(service.request(std::vector<LayerTilesRequest::Ptr>{request}));
        request->wait();
        REQUIRE(request->getStatus() == RequestStatus::Success);
        REQUIRE(result);
        return result;
    };

    auto full = requestTile(false);
    REQUIRE(full->size() == 2);
    auto expected = full->find(featureId)->toJson();
    CHECK(
        expected["properties"]["layer"]["RoadCharacteristicsLayer"]["ROAD_LOCATION_ID"]
                ["attributeValue"]["roadLocationId"]["locationId"]["value"]["hex"] ==
        "012b20825d4a00d50000000000000000");
    auto restricted = requestTile(true);
    REQUIRE(restricted->size() == 1);
    REQUIRE(full->sourceId() == service.sourceCatalog().sources.at(0).descriptor.sourceId);
    CHECK(restricted->sourceId() == full->sourceId());
    CHECK(restricted->at(0)->toJson() == expected);
    CHECK(requestTile(false)->toJson() == full->toJson());

    auto filtered = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap", "Road", std::vector<PartitionId>{firstTile()}, filterDefinition());
    PartitionSubsetLayer::Ptr output;
    filtered->onFilterResult([&output](auto layer) { output = std::move(layer); });
    REQUIRE(service.request(filtered));
    filtered->wait();
    REQUIRE(output);
    auto const* dependency = output->localSourceDependency();
    REQUIRE(dependency);
    CHECK(dependency->sourceId_ == restricted->sourceId());
    CHECK(dependency->sourceTileKey_ == full->id());
    CHECK(dependency->sourceFeatureCount_ == full->size());
    CHECK(dataSource->requestedTiles().size() == 1);
}

TEST_CASE(
    "Service evaluates ordered filter channels after source tiles load",
    "[feature-layer-filter][Service]")
{
    auto cache = std::make_shared<MemCache>(32);
    Service service(cache, false);
    auto dataSource = std::make_shared<FilterDataSource>();
    service.add(dataSource);

    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{firstTile(), secondTile()},
        filterDefinition());

    std::mutex callbackMutex;
    std::vector<PartitionSubsetLayer::Ptr> results;
    std::vector<nlohmann::json> statuses;
    request->onFilterResult(
        [&](PartitionSubsetLayer::Ptr layer)
        {
            std::lock_guard lock(callbackMutex);
            results.push_back(std::move(layer));
        });
    request->onStatus(
        [&](nlohmann::json const& status) {
            std::lock_guard lock(callbackMutex);
            statuses.push_back(status);
        });

    REQUIRE(service.request(request));
    request->wait();

    REQUIRE(request->getStatus() == RequestStatus::Success);
    REQUIRE(results.size() == 2);
    REQUIRE(dataSource->requestedTiles() == std::vector<PartitionId>{firstTile(), secondTile()});
    for (auto const& subset : results) {
        REQUIRE(subset->filterId() == "style:roads");
        REQUIRE(subset->generation() == 4);
        REQUIRE(subset->stringPoolId() ==
                "FilterServicePool");
        REQUIRE(subset->size() == 2);
        REQUIRE(subset->at(0)->channelId() == "roads");
        REQUIRE(subset->at(0)->scope() == Scope::Feature);
        REQUIRE(subset->at(0)->featureEntryCount() == 1);
        REQUIRE(
            subset->at(1)->channelId() ==
            "speed-limits");
        REQUIRE(subset->at(1)->scope() == Scope::Attribute);
        REQUIRE(
            subset->at(1)->attributeValidityEntryCount() ==
            1);
        REQUIRE(subset->localSourceFeatureCount() == 1);
        REQUIRE(
            subset->info()["Producer/backend"] ==
            "synthetic");
        REQUIRE_FALSE(subset->ttl());
    }
    REQUIRE_FALSE(statuses.empty());
    // Small requests need only their immediate Open and exact terminal
    // snapshots; per-tile load/evaluation/emission events are coalesced.
    REQUIRE(statuses.size() == 2);
    REQUIRE(statuses.front()["state"] == "Open");
    REQUIRE(statuses.back()["type"] == "mapget.filter.status");
    REQUIRE(statuses.back()["state"] == "Success");
    REQUIRE(statuses.back()["outputTilesRequested"] == 2);
    REQUIRE(statuses.back()["sourceTilesQueued"] == 2);
    REQUIRE(statuses.back()["sourceTilesLoaded"] == 2);
    REQUIRE(statuses.back()["sourceTilesEvaluated"] == 2);
    REQUIRE(statuses.back()["outputTilesReady"] == 2);
    REQUIRE(statuses.back()["entriesEmitted"] == 4);
    REQUIRE(statuses.back()["outputTilesEmitted"] == 2);
}

TEST_CASE(
    "Filter source requests inherit their work admission gate",
    "[feature-layer-filter][Service][backpressure]")
{
    auto service = Service(std::make_shared<MemCache>(32), false, std::chrono::milliseconds{0}, 1);
    auto dataSource = std::make_shared<FilterDataSource>();
    service.add(dataSource);
    auto admissionOpen = std::make_shared<std::atomic_bool>(false);
    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{firstTile()},
        filterDefinition());
    request->setWorkAdmissionGate(admissionOpen);

    REQUIRE(service.request(request));
    auto liveRequest = std::make_shared<
        LayerTilesRequest>("FilterMap", "Road", std::vector<PartitionId>{secondTile()});
    REQUIRE(service.request(std::vector<LayerTilesRequest::Ptr>{liveRequest}));
    liveRequest->wait();
    REQUIRE(liveRequest->getStatus() == RequestStatus::Success);
    REQUIRE(dataSource->requestedTiles() == std::vector<PartitionId>{secondTile()});

    admissionOpen->store(true);
    service.notifyWorkAvailable();
    request->wait();

    REQUIRE(request->getStatus() == RequestStatus::Success);
    REQUIRE(dataSource->requestedTiles() == std::vector<PartitionId>{secondTile(), firstTile()});
}

TEST_CASE(
    "Filter evaluation does not wait for earlier source completion",
    "[feature-layer-filter][Service][concurrency]")
{
    using namespace std::chrono_literals;

    Service service(std::make_shared<MemCache>(32), false);
    auto dataSource =
        std::make_shared<OutOfOrderFilterDataSource>();
    service.add(dataSource);

    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{firstTile(), secondTile()},
        filterDefinition());
    std::mutex resultMutex;
    std::condition_variable resultChanged;
    std::vector<PartitionId> resultOrder;
    request->onFilterResult(
        [&](PartitionSubsetLayer::Ptr layer)
        {
            {
                std::lock_guard lock(resultMutex);
                resultOrder.push_back(layer->tileId());
            }
            resultChanged.notify_all();
        });

    REQUIRE(service.request(request));
    bool secondEmittedBeforeFirstCompleted = false;
    try {
        REQUIRE(dataSource->waitForSecondCompletion(2s));
        {
            std::unique_lock lock(resultMutex);
            secondEmittedBeforeFirstCompleted =
                resultChanged.wait_for(lock, 2s, [&] { return !resultOrder.empty(); }) &&
                resultOrder.front() == secondTile();
        }
        // Sampling uses try_lock and may initially return the unsampled zero gauge.
        // Retry while the first source remains blocked, rather than require one lucky poll.
        nlohmann::json activeMemory;
        for (size_t attempt = 0; attempt < 200; ++attempt) {
            activeMemory = service.getMemoryStatistics();
            auto const& filters = activeMemory["active-filters"];
            if (filters.size() == 1 &&
                filters[0]["orchestration"]["current-bytes"].get<uint64_t>() > 0)
                break;
            std::this_thread::sleep_for(5ms);
        }
        REQUIRE(activeMemory["active-filters"].size() == 1);
        auto const& filterMemory = activeMemory["active-filters"][0];
        REQUIRE(filterMemory["filter-id"] == "style:roads");
        REQUIRE(filterMemory["orchestration"]["current-bytes"].get<uint64_t>() > 0);
        REQUIRE(filterMemory["output-subset-models"]["peak-bytes"].get<uint64_t>() > 0);
    }
    catch (...) {
        // Fatal test assertions must not leave a blocked worker for Service's destructor.
        dataSource->releaseFirst();
        request->wait();
        throw;
    }
    dataSource->releaseFirst();
    request->wait();

    REQUIRE(secondEmittedBeforeFirstCompleted);
    REQUIRE(request->getStatus() == RequestStatus::Success);
    REQUIRE(resultOrder == std::vector<PartitionId>{secondTile(), firstTile()});
    REQUIRE(dataSource->requestedTiles() == std::vector<PartitionId>{firstTile(), secondTile()});

    bool trackerReleased = false;
    for (size_t attempt = 0; attempt < 200; ++attempt) {
        if (service.getMemoryStatistics()["active-filters"].empty()) {
            trackerReleased = true;
            break;
        }
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(trackerReleased);
}

TEST_CASE(
    "Cached source tiles are evaluated before the worker advances",
    "[feature-layer-filter][Service][concurrency]")
{
    auto const tileIds = tileSequence(40);
    Service service(std::make_shared<MemCache>(128), false, std::chrono::milliseconds{0}, 1);
    auto dataSource = std::make_shared<FilterDataSource>();
    service.add(dataSource);

    auto warmup = std::make_shared<LayerTilesRequest>("FilterMap", "Road", tileIds);
    REQUIRE(service.request(std::vector<LayerTilesRequest::Ptr>{warmup}));
    warmup->wait();
    REQUIRE(warmup->getStatus() == RequestStatus::Success);

    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        tileIds,
        filterDefinition());
    std::vector<nlohmann::json> statuses;
    request->onStatus([&](nlohmann::json const& status) { statuses.push_back(status); });

    REQUIRE(service.request(request));
    request->wait();
    REQUIRE(request->getStatus() == RequestStatus::Success);

    auto intermediate = std::ranges::find_if(
        statuses,
        [](nlohmann::json const& status)
        {
            auto const state = status.value("state", "");
            return state != "Open" && state != "Success";
        });
    REQUIRE(intermediate != statuses.end());
    // A separate evaluation queue would let the cache-hit loop report many
    // loaded tiles before evaluating any of them. Tile-centric execution keeps
    // the first worker on each model until its contribution is committed.
    REQUIRE((*intermediate)["sourceTilesEvaluated"].get<size_t>() > 0);
}

TEST_CASE(
    "Filter processing releases the datasource permit",
    "[feature-layer-filter][Service][concurrency]")
{
    using namespace std::chrono_literals;

    Service service(std::make_shared<MemCache>(32), false, 0ms, 2);
    auto dataSource = std::make_shared<FilterDataSource>();
    service.add(dataSource);

    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{firstTile(), secondTile()},
        filterDefinition());
    std::mutex callbackMutex;
    std::condition_variable callbackChanged;
    bool firstCallbackStarted = false;
    bool releaseFirstCallback = false;
    request->onFilterResult(
        [&](PartitionSubsetLayer::Ptr)
        {
            std::unique_lock lock(callbackMutex);
            if (firstCallbackStarted) {
                return;
            }
            firstCallbackStarted = true;
            callbackChanged.notify_all();
            callbackChanged.wait(lock, [&] { return releaseFirstCallback; });
        });

    REQUIRE(service.request(request));
    {
        std::unique_lock lock(callbackMutex);
        REQUIRE(callbackChanged.wait_for(lock, 2s, [&] { return firstCallbackStarted; }));
    }

    bool secondBackendCallStarted = false;
    for (size_t attempt = 0; attempt < 200; ++attempt) {
        if (dataSource->requestedTiles().size() == 2) {
            secondBackendCallStarted = true;
            break;
        }
        std::this_thread::sleep_for(5ms);
    }
    {
        std::lock_guard lock(callbackMutex);
        releaseFirstCallback = true;
    }
    callbackChanged.notify_all();
    request->wait();

    REQUIRE(secondBackendCallStarted);
    REQUIRE(request->getStatus() == RequestStatus::Success);
}

TEST_CASE(
    "Filter cancellation detaches source work during inline result processing",
    "[feature-layer-filter][Service][concurrency][cancellation]")
{
    using namespace std::chrono_literals;

    Service service(std::make_shared<MemCache>(32), false, 0ms, 1);
    auto dataSource = std::make_shared<FilterDataSource>();
    service.add(dataSource);

    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{firstTile(), secondTile()},
        filterDefinition());
    std::mutex callbackMutex;
    std::condition_variable callbackChanged;
    bool callbackStarted = false;
    bool releaseCallback = false;
    request->onFilterResult(
        [&](PartitionSubsetLayer::Ptr)
        {
            std::unique_lock lock(callbackMutex);
            callbackStarted = true;
            callbackChanged.notify_all();
            callbackChanged.wait(lock, [&] { return releaseCallback; });
        });

    REQUIRE(service.request(request));
    {
        std::unique_lock lock(callbackMutex);
        REQUIRE(callbackChanged.wait_for(lock, 2s, [&] { return callbackStarted; }));
    }

    service.abort(request);
    {
        std::lock_guard lock(callbackMutex);
        releaseCallback = true;
    }
    callbackChanged.notify_all();
    request->wait();
    REQUIRE(request->getStatus() == RequestStatus::Aborted);

    for (size_t attempt = 0; attempt < 200; ++attempt) {
        if (service.getMemoryStatistics()["active-filters"].empty()) {
            return;
        }
        std::this_thread::sleep_for(5ms);
    }
    FAIL("Cancelled inline filter evaluation retained request-owned memory");
}

TEST_CASE(
    "Service prunes ordinary outputs without notifying a stale in-flight result",
    "[Service][request-pruning]")
{
    using namespace std::chrono_literals;

    Service service(std::make_shared<MemCache>(32), false);
    auto dataSource = std::make_shared<BlockingResetDataSource>();
    service.add(dataSource);

    auto request = std::make_shared<LayerTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{firstTile(), secondTile()});
    std::vector<PartitionId> results;
    request->onFeatureLayer(
        [&](PartitionFeatureLayer::Ptr layer) { results.push_back(layer->tileId()); });

    REQUIRE(service.request(std::vector<LayerTilesRequest::Ptr>{request}));
    REQUIRE(dataSource->waitForFirstStart());
    service.retainOutputs(request, {secondTile()});
    dataSource->releaseFirst();
    request->wait();

    REQUIRE(request->getStatus() == RequestStatus::Success);
    REQUIRE(results == std::vector<PartitionId>{secondTile()});
    REQUIRE(dataSource->requestedTiles() == std::vector<PartitionId>{firstTile(), secondTile()});
}

TEST_CASE(
    "Service prunes filter outputs while preserving retained source work",
    "[feature-layer-filter][Service][request-pruning]")
{
    Service service(std::make_shared<MemCache>(32), false);
    auto dataSource = std::make_shared<BlockingResetDataSource>();
    service.add(dataSource);

    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{firstTile(), secondTile()},
        filterDefinition());
    std::vector<PartitionId> results;
    request->onFilterResult(
        [&](PartitionSubsetLayer::Ptr layer) { results.push_back(layer->tileId()); });

    REQUIRE(service.request(request));
    REQUIRE(dataSource->waitForFirstStart());
    service.retainOutputs(request, {secondTile()});
    dataSource->releaseFirst();
    request->wait();

    REQUIRE(request->getStatus() == RequestStatus::Success);
    REQUIRE(results == std::vector<PartitionId>{secondTile()});
    REQUIRE(dataSource->requestedTiles() == std::vector<PartitionId>{firstTile(), secondTile()});

    for (size_t attempt = 0; attempt < 200; ++attempt) {
        if (service.getMemoryStatistics()["active-filters"].empty()) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    FAIL("Pruned filter execution retained request-owned memory");
}

TEST_CASE(
    "Add-on composition keeps the earliest finite source lifetime",
    "[Service][add-on][ttl]")
{
    auto const baseTimestamp =
        std::chrono::system_clock::time_point{
            std::chrono::seconds{4'000'000'000}};
    auto const addOnTimestamp = baseTimestamp +
        std::chrono::seconds{1};
    Service service(std::make_shared<MemCache>(32), false);
    service.add(std::make_shared<LifetimeFilterDataSource>(
        "BaseLifetimePool",
        baseTimestamp,
        std::chrono::seconds{10}));
    service.add(std::make_shared<LifetimeFilterDataSource>(
        "AddOnLifetimePool",
        addOnTimestamp,
        std::chrono::seconds{2},
        true));

    auto request = std::make_shared<
        LayerTilesRequest>("FilterMap", "Road", std::vector<PartitionId>{firstTile()});
    PartitionFeatureLayer::Ptr result;
    request->onFeatureLayer([&](PartitionFeatureLayer::Ptr layer) { result = std::move(layer); });

    REQUIRE(service.request(
        std::vector<LayerTilesRequest::Ptr>{request}));
    request->wait();

    REQUIRE(request->getStatus() == RequestStatus::Success);
    REQUIRE(result);
    REQUIRE(result->timestamp() == addOnTimestamp);
    REQUIRE(result->ttl() == std::chrono::seconds{2});
}

TEST_CASE(
    "Service scans one source union and assigns cross-tile point groups canonically",
    "[feature-layer-filter][Service][point-group]")
{
    auto const westernTile =
        TileId::fromTileXY(10, 4, 4);
    auto const easternTile =
        westernTile.eastNeighbour();
    auto const boundary =
        westernTile.northEastWgs84().first;
    auto const latitude =
        westernTile.centerWgs84().second;
    auto dataSource =
        std::make_shared<PointGroupDataSource>(
            westernTile,
            easternTile,
            Point{boundary - 0.25, latitude, 0.0},
            Point{boundary + 0.25, latitude, 0.0},
            westernTile.neighbour(-1, 0));

    Service service(
        std::make_shared<MemCache>(64),
        false);
    service.add(dataSource);

    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{westernTile, easternTile},
        FeatureLayerFilterRequest{
            .filterId_ = "merged-roads",
            .generation_ = 3,
            .channels_ =
                {
                    FeatureLayerFilterChannel{
                        .channelId_ = "merged",
                        .featureFilter_ = "typeId == 'Road'",
                        .scope_ = FeatureLayerFilterScope::Feature,
                        .featureTypes_ = {"Road"},
                        .entryFields_ = {"count($features.*)"},
                        .geometryTypes_ = uint32_t{1} << static_cast<uint8_t>(GeomType::Points),
                        .geometryName_ = "merge",
                        .group_ =
                            FeatureLayerPointGridGroup{
                                .origin_ = {boundary - 1.0, latitude - 1.0, -5.0},
                                .cellSize_ = {2.0, 2.0, 10.0},
                            },
                    },
                },
        },
        std::vector<PartitionId>{easternTile});

    // Independent output tiles may complete on different service workers.
    std::mutex resultsMutex;
    std::vector<PartitionSubsetLayer::Ptr> results;
    request->onFilterResult(
        [&](PartitionSubsetLayer::Ptr layer)
        {
            std::lock_guard lock(resultsMutex);
            results.push_back(std::move(layer));
        });
    REQUIRE(service.request(request));
    request->wait();
    REQUIRE(
        request->getStatus() ==
        RequestStatus::Success);

    auto const requestedSources =
        dataSource->requestedTiles();
    REQUIRE(requestedSources.size() == 12);
    REQUIRE(std::set<PartitionId>(requestedSources.begin(), requestedSources.end()).size() == 12);
    // The eastern priority propagates to its complete source halo. The first
    // requested output remains first, while first-needed dependency sources
    // are interleaved instead of accumulating after every output.
    REQUIRE(requestedSources[0] == westernTile);
    auto const easternSource = std::ranges::find(
        requestedSources,
        easternTile);
    REQUIRE(easternSource != requestedSources.end());
    REQUIRE(std::distance(requestedSources.begin(), easternSource) > 1);

    REQUIRE(results.size() == 2);
    PartitionSubsetLayer::Ptr westernResult;
    PartitionSubsetLayer::Ptr easternResult;
    for (auto const& result : results) {
        REQUIRE(result->dependencies().size() == 9);
        if (result->tileId() == westernTile) {
            westernResult = result;
        }
        else if (result->tileId() == easternTile) {
            easternResult = result;
        }
    }
    REQUIRE(westernResult);
    REQUIRE(easternResult);
    auto const expectedTimestamp =
        std::chrono::system_clock::time_point{
            std::chrono::seconds{4'000'000'000}};
    REQUIRE(westernResult->timestamp() == expectedTimestamp);
    REQUIRE(westernResult->ttl() == std::chrono::milliseconds{1250});
    REQUIRE(easternResult->timestamp() == expectedTimestamp);
    // A producer's shorter lifetime still bounds empty halo dependencies.
    REQUIRE(easternResult->ttl() == std::chrono::seconds{10});
    REQUIRE(
        westernResult->at(0)->groupEntryCount() ==
        0);
    REQUIRE(
        easternResult->at(0)->groupEntryCount() ==
        1);
    model_ptr<GroupEntry> group;
    REQUIRE(
        easternResult->at(0)->forEachGroupEntry(
            [&](auto const& entry) {
                group = entry;
                return true;
            }));
    REQUIRE(group);
    REQUIRE(
        group->values()->toJson() ==
        nlohmann::json::array({nlohmann::json::array({2})}));
    REQUIRE(
        group->memberFeatureIds()->size() == 2);
}

TEST_CASE("Disabled point groups do not load a halo", "[feature-layer-filter][Service][filter-activity]")
{
    auto const tile = TileId::fromTileXY(10, 4, 4);
    auto const [longitude, latitude] = tile.centerWgs84();
    nlohmann::json ordinaryEntries;
    for (bool enabled : {false, true, false}) {
        Service service(std::make_shared<MemCache>(32), false);
        auto dataSource = std::make_shared<PointGroupDataSource>(
            tile, tile.eastNeighbour(), Point{longitude, latitude, 0},
            Point{longitude + 1, latitude, 0});
        service.add(dataSource);
        FeatureLayerFilterRequest filter;
        filter.bindings_ = {{"enabled", enabled}};
        filter.channels_ = {
            FeatureLayerFilterChannel{.channelId_ = "points", .featureFields_ = {"roadId"}},
            FeatureLayerFilterChannel{
                .channelId_ = "groups", .featureFilter_ = "any(enabled)",
                .entryFields_ = {"count($features.*)"},
                .geometryTypes_ = uint32_t{1} << static_cast<uint8_t>(GeomType::Points),
                .group_ = FeatureLayerPointGridGroup{
                    .origin_ = {longitude - 0.5, latitude - 0.5, -0.5}, .cellSize_ = {1, 1, 1}},
            },
        };
        auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
            "FilterMap", "Road", std::vector<PartitionId>{tile}, filter);
        PartitionSubsetLayer::Ptr result;
        request->onFilterResult([&](auto layer) { result = std::move(layer); });
        REQUIRE(service.request(request));
        request->wait();
        REQUIRE(request->getStatus() == RequestStatus::Success);
        REQUIRE(result);
        CHECK(dataSource->requestedTiles().size() == (enabled ? 9 : 1));
        CHECK(result->dependencies().size() == (enabled ? 9 : 1));
        CHECK(result->at(1)->groupEntryCount() == (enabled ? 2 : 0));
        auto entries = result->at(0)->toJson();
        if (ordinaryEntries.is_null()) {
            ordinaryEntries = entries;
        }
        CHECK(entries == ordinaryEntries);

        // Disabling a group must not hide malformed request declarations.
        filter.channels_[1].group_->cellSize_.x = tile.wgs84Size().first * 2;
        auto invalid = std::make_shared<FeatureLayerFilterTilesRequest>(
            "FilterMap", "Road", std::vector<PartitionId>{tile}, filter);
        CHECK_FALSE(service.request(invalid));
        CHECK(invalid->getStatus() == RequestStatus::Aborted);
    }
}

TEST_CASE(
    "Service resolves sparse cross-tile relations and keeps permanent ownership request-closed",
    "[feature-layer-filter][Service][relation]")
{
    auto const westernTile =
        TileId::fromTileXY(10, 5, 4);
    auto const easternTile =
        westernTile.eastNeighbour();
    auto relationFilter =
        FeatureLayerFilterRequest{
            .filterId_ = "relations",
            .generation_ = 5,
            .channels_ = {
                FeatureLayerFilterChannel{
                    .channelId_ = "connected",
                    .featureFilter_ =
                        "typeId == 'Road'",
                    .entryFilter_ = "$twoway",
                    .scope_ =
                        FeatureLayerFilterScope::Relation,
                    .featureTypes_ = {"Road"},
                    .featureFields_ = {"typeId"},
                    .entryFields_ = {"$twoway"},
                    .geometryTypes_ =
                        uint32_t{1}
                        << static_cast<uint8_t>(
                               GeomType::Points),
                    .geometryName_ = "relation",
                    .relation_ =
                        FeatureLayerStoredRelationOptions{
                            .relationNamePattern_ =
                                "connected",
                            .recursive_ = true,
                            .mergeTwoway_ = true,
                        },
                },
            },
        };

    auto execute =
        [&](TileId outputTile,
            bool exactRoot = false) {
            Service service(
                std::make_shared<MemCache>(32),
                false);
            auto dataSource =
                std::make_shared<
                    RelationDataSource>(
                    westernTile,
                    easternTile,
                    std::nullopt,
                    easternTile);
            service.add(dataSource);
            auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
                "FilterMap",
                "Road",
                std::vector<PartitionId>{outputTile},
                relationFilter);
            if (exactRoot) {
                request->exactRoots_.push_back(
                    FeatureLayerFilterRoot{
                        outputTile,
                        "Road",
                        {
                            {
                                "tileId",
                                static_cast<int64_t>(
                                    outputTile
                                        .value())},
                            {
                                "roadId",
                                outputTile ==
                                        westernTile
                                    ? int64_t{1}
                                    : int64_t{2}},
                        },
                        0,
                    });
            }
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
                dataSource->requestedTiles() ==
                std::vector<PartitionId>{
                    outputTile,
                    outputTile == westernTile ? easternTile : westernTile});
            REQUIRE(dataSource->locateCalls() == 1);
            return results.front();
        };

    auto western = execute(westernTile);
    REQUIRE(western->dependencies().size() == 2);
    REQUIRE(
        western->timestamp() ==
        std::chrono::system_clock::time_point{
            std::chrono::seconds{4'000'000'000}});
    REQUIRE(western->ttl() == std::chrono::milliseconds{900});
    REQUIRE(
        western->at(0)->relationEntryCount() ==
        1);
    REQUIRE(
        western->at(0)->featureEntryCount() ==
        2);

    auto eastern = execute(easternTile);
    REQUIRE(eastern->dependencies().size() == 2);
    REQUIRE(
        eastern->at(0)->relationEntryCount() ==
        0);
    REQUIRE(
        eastern->at(0)->featureEntryCount() ==
        0);

    auto selectedEastern =
        execute(easternTile, true);
    REQUIRE(
        selectedEastern->at(0)
            ->relationEntryCount() == 1);
}

TEST_CASE(
    "First explicit root owns a cross-tile merged relation",
    "[feature-layer-filter][Service][relation]")
{
    auto const westernTile =
        TileId::fromTileXY(10, 5, 4);
    auto const easternTile =
        westernTile.eastNeighbour();
    Service service(
        std::make_shared<MemCache>(32),
        false);
    auto dataSource =
        std::make_shared<RelationDataSource>(
            westernTile,
            easternTile);
    service.add(dataSource);

    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{westernTile, easternTile},
        FeatureLayerFilterRequest{
            .filterId_ = "selected-relations",
            .generation_ = 1,
            .channels_ =
                {
                    FeatureLayerFilterChannel{
                        .channelId_ = "connected",
                        .featureFilter_ = "typeId == 'Road'",
                        .entryFilter_ = "$twoway",
                        .scope_ = FeatureLayerFilterScope::Relation,
                        .featureTypes_ = {"Road"},
                        .geometryName_ = "relation",
                        .relation_ =
                            FeatureLayerStoredRelationOptions{
                                .relationNamePattern_ = "connected",
                                .recursive_ = true,
                                .mergeTwoway_ = true,
                            },
                    },
                },
        });
    auto root = [](TileId tileId, int64_t roadId) {
        return FeatureLayerFilterRoot{
            tileId,
            "Road",
            {
                {
                    "tileId",
                    static_cast<int64_t>(
                        tileId.value())},
                {"roadId", roadId},
            },
            0,
        };
    };
    // Deliberately put the eastern root first. Explicit-root order, rather
    // than permanent south-west ownership or processing order, must win.
    request->exactRoots_ = {
        root(easternTile, 2),
        root(westernTile, 1),
    };

    std::mutex resultsMutex;
    std::vector<PartitionSubsetLayer::Ptr> results;
    request->onFilterResult(
        [&](PartitionSubsetLayer::Ptr layer)
        {
            std::lock_guard lock(resultsMutex);
            results.push_back(std::move(layer));
        });
    REQUIRE(service.request(request));
    request->wait();
    REQUIRE(
        request->getStatus() ==
        RequestStatus::Success);
    REQUIRE(results.size() == 2);

    size_t westernRelations = 0;
    size_t easternRelations = 0;
    for (auto const& result : results) {
        auto const count =
            result->at(0)->relationEntryCount();
        if (result->tileId() == westernTile) {
            westernRelations = count;
        }
        else if (result->tileId() == easternTile) {
            easternRelations = count;
        }
    }
    REQUIRE(westernRelations == 0);
    REQUIRE(easternRelations == 1);
}

TEST_CASE(
    "Filter success waits for relation result callbacks",
    "[feature-layer-filter][Service][relation][concurrency]")
{
    using namespace std::chrono_literals;
    std::string_view const action = GENERATE("retain", "cancel", "throw", "throw nonstandard");
    CAPTURE(action);

    auto const westernTile = TileId::fromTileXY(10, 5, 4);
    auto const easternTile = westernTile.eastNeighbour();
    auto const emptyTile = westernTile.westNeighbour();
    std::mutex doneMutex;
    std::condition_variable doneChanged;
    bool done = false;
    std::atomic_bool callbackReturned = false;
    bool callbackReturnedAtSuccess = false;
    bool callbackReturnedAfterWait = false;
    size_t resultCount = 0;
    size_t resultCountAtSuccess = 0;
    RequestStatus statusDuringCallback = RequestStatus::Aborted;
    RequestStatus finalStatus = RequestStatus::Open;
    bool accepted = false;
    bool finished = false;

    {
        // One worker finishes both source evaluations before delivering the
        // dynamically requested relation target. Source-evaluation accounting
        // therefore cannot mask premature completion in the result callback.
        Service service(std::make_shared<MemCache>(32), false, 0ms, 1);
        service.add(std::make_shared<RelationDataSource>(westernTile, easternTile));
        auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
            "FilterMap",
            "Road",
            std::vector<PartitionId>{emptyTile, westernTile},
            FeatureLayerFilterRequest{
                .filterId_ = "relation-result-completion",
                .generation_ = 1,
                .channels_ = {FeatureLayerFilterChannel{
                    .channelId_ = "connected",
                    .featureFilter_ = "typeId == 'Road'",
                    .scope_ = FeatureLayerFilterScope::Relation,
                    .featureTypes_ = {"Road"},
                    .geometryName_ = "relation",
                    .relation_ =
                        FeatureLayerStoredRelationOptions{
                            .relationNamePattern_ = "connected",
                        },
                }},
            });
        request->onFilterResult(
            [&, weakRequest = std::weak_ptr(request)](PartitionSubsetLayer::Ptr layer)
            {
                ++resultCount;
                if (layer->tileId() != westernTile) {
                    return;
                }
                auto current = weakRequest.lock();
                // Pruning the already-delivered empty output re-enters the
                // completion check deterministically, without another worker
                // or sleeps. Success must still wait for this callback.
                service.retainOutputs(current, {westernTile});
                statusDuringCallback = current->getStatus();
                if (action == "cancel") {
                    service.abort(current);
                }
                else if (action == "throw") {
                    throw std::runtime_error("synthetic result callback failure");
                }
                else if (action == "throw nonstandard") {
                    throw 42;
                }
                callbackReturned = true;
            });
        request->onDone_ = [&](RequestStatus status)
        {
            std::lock_guard lock(doneMutex);
            if (status == RequestStatus::Success) {
                callbackReturnedAtSuccess = callbackReturned;
                resultCountAtSuccess = resultCount;
            }
            done = true;
            doneChanged.notify_all();
        };

        accepted = service.request(request);
        {
            std::unique_lock lock(doneMutex);
            finished = doneChanged.wait_for(lock, 5s, [&] { return done; });
        }
        if (!finished) {
            // A missing terminal notification must fail instead of hanging
            // the test or leaving a worker referencing destroyed captures.
            service.abort(request);
        }
        request->wait();
        finalStatus = request->getStatus();
        callbackReturnedAfterWait = callbackReturned;
    }

    // Service destruction joins callbacks even for cancellation and failures,
    // whose terminal notification intentionally need not wait for delivery.
    REQUIRE(accepted);
    REQUIRE(finished);
    REQUIRE(statusDuringCallback == RequestStatus::Open);
    REQUIRE(resultCount == 2);
    if (action == "retain") {
        REQUIRE(finalStatus == RequestStatus::Success);
        REQUIRE(callbackReturnedAtSuccess);
        REQUIRE(callbackReturnedAfterWait);
        REQUIRE(resultCountAtSuccess == 2);
    }
    else {
        REQUIRE(finalStatus == RequestStatus::Aborted);
    }
}

TEST_CASE(
    "Unavailable relation target tiles produce local issues instead of aborting the filter",
    "[feature-layer-filter][Service][relation][failure]")
{
    auto const reportFailure = GENERATE(false, true);
    auto const westernTile =
        TileId::fromTileXY(10, 5, 4);
    auto const easternTile =
        westernTile.eastNeighbour();
    Service service(
        std::make_shared<MemCache>(32),
        false);
    auto dataSource = std::make_shared<
        RelationDataSource>(westernTile, easternTile, easternTile, std::nullopt, reportFailure);
    service.add(dataSource);

    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{westernTile},
        FeatureLayerFilterRequest{
            .filterId_ = "unavailable-relation-target",
            .generation_ = 1,
            .channels_ =
                {
                    FeatureLayerFilterChannel{
                        .channelId_ = "connected",
                        .featureFilter_ = "typeId == 'Road'",
                        .entryFilter_ = "$twoway",
                        .scope_ = FeatureLayerFilterScope::Relation,
                        .featureTypes_ = {"Road"},
                        .geometryName_ = "relation",
                        .relation_ =
                            FeatureLayerStoredRelationOptions{
                                .relationNamePattern_ = "connected",
                                .recursive_ = true,
                                .mergeTwoway_ = true,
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
        results.front()->at(0)
            ->relationEntryCount() == 0);
    REQUIRE(std::ranges::any_of(
        results.front()->issues(),
        [&](FilterIssue const& issue)
        {
            return issue.message_.find(
                       reportFailure ? "synthetic relation target failure" :
                                       "Could not load relation target tile") != std::string::npos;
        }));
    if (reportFailure) {
        REQUIRE(results.front()->error());
        REQUIRE(
            results.front()->error()->find("synthetic relation target failure") !=
            std::string::npos);
        REQUIRE(results.front()->ttl() == std::chrono::seconds(5));
        REQUIRE(results.front()->dependencies().size() == 2);
    }
}

TEST_CASE(
    "Foreign relation targets produce inspectable issues without aborting the filter",
    "[feature-layer-filter][Service][relation][foreign-feature-id]")
{
    auto const westernTile = TileId::fromTileXY(10, 5, 4);
    auto const easternTile = westernTile.eastNeighbour();
    Service service(std::make_shared<MemCache>(32), false);
    auto dataSource = std::make_shared<RelationDataSource>(westernTile, easternTile);
    dataSource->relationTargetMap_ = "MissingMap";
    service.add(dataSource);

    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{westernTile},
        FeatureLayerFilterRequest{
            .filterId_ = "foreign-relation-target",
            .generation_ = 1,
            .channels_ = {
                FeatureLayerFilterChannel{
                    .channelId_ = "connected",
                    .featureFilter_ = "typeId == 'Road'",
                    .scope_ = FeatureLayerFilterScope::Relation,
                    .featureTypes_ = {"Road"},
                    .geometryName_ = "relation",
                    .relation_ = FeatureLayerStoredRelationOptions{
                        .relationNamePattern_ = "connected",
                    },
                },
            },
        });
    std::vector<PartitionSubsetLayer::Ptr> results;
    request->onFilterResult(
        [&](PartitionSubsetLayer::Ptr layer) { results.push_back(std::move(layer)); });
    REQUIRE(service.request(request));
    request->wait();

    REQUIRE(request->getStatus() == RequestStatus::Success);
    REQUIRE(results.size() == 1);
    REQUIRE(results.front()->at(0)->relationEntryCount() == 0);
    REQUIRE(results.front()->issues().size() == 1);
    auto const& issue = results.front()->issues().front();
    REQUIRE(issue.channelId_ == "connected");
    REQUIRE(issue.message_.find("Cross-map relation target") != std::string::npos);
    REQUIRE(issue.message_.find("\"mapId\":\"MissingMap\"") != std::string::npos);
    REQUIRE(issue.message_.find("\"externalRoadId\":2") != std::string::npos);
    REQUIRE(dataSource->locateCalls() == 0);
    REQUIRE(dataSource->requestedTiles() == std::vector<PartitionId>{westernTile});
}

TEST_CASE(
    "Service resolves canonical locate ids through layer compositions",
    "[Service][locate]")
{
    Service service(
        std::make_shared<MemCache>(8),
        false);
    auto dataSource =
        std::make_shared<CanonicalLocateDataSource>();
    service.add(dataSource);

    auto planned = dataSource->locate(
        LocateRequest{
            "FilterMap",
            "Road",
            {
                {
                    "tileId",
                    static_cast<int64_t>(
                        firstTile()
                            .value())},
                {"roadId", int64_t{42}},
            }});
    REQUIRE(planned.size() == 1);
    REQUIRE(
        dataSource->requestedTiles()
            .empty());

    auto const canonicalId =
        fmt::format(
            "Road.{}.42",
            firstTile().value());
    LocateRequest request(
        nlohmann::json::object({
            {"mapId", "FilterMap"},
            {"featureId", canonicalId},
        }));
    auto responses = service.locate(request);

    REQUIRE(request.canonicalFeatureId_ == canonicalId);
    REQUIRE(responses.size() == 1);
    REQUIRE(dataSource->requestedTypeId_ == "Road");
    REQUIRE(
        dataSource->requestedFeatureId_ ==
        KeyValuePairs{
            {
                "tileId",
                static_cast<int64_t>(
                    firstTile().value())},
            {"roadId", int64_t{42}},
        });
    REQUIRE(
        responses.front().tileKey_ ==
        MapPartitionKey{LayerType::Features, "FilterMap", "Road", firstTile()});
    REQUIRE(dataSource->requestedTiles() == std::vector<PartitionId>{firstTile()});
}

TEST_CASE(
    "Service resolves named foreign references through the target datasource",
    "[Service][locate][foreign-feature-id]")
{
    Service service(std::make_shared<MemCache>(8), false);
    auto source = std::make_shared<CanonicalLocateDataSource>();
    service.add(source);
    auto reference = nlohmann::json{
        {"mapId", "FilterMap"},
        {"typeId", "Road"},
        {"id", {{"roadId", "42"}, {"tileId", firstTile().value()}}}};

    SECTION("Target composition orders and validates parts before datasource dispatch")
    {
        auto responses = service.locate(LocateRequest(reference));
        REQUIRE(responses.size() == 1);
        CHECK(
            source->requestedFeatureId_ ==
            KeyValuePairs{{"tileId", int64_t{firstTile().value()}}, {"roadId", int64_t{42}}});
        CHECK(
            responses.front().resolvedCanonicalFeatureId_ ==
            fmt::format("Road.{}.42", firstTile().value()));
    }
    SECTION("Unknown target map leaves the reference unresolved")
    {
        reference["mapId"] = "Missing";
        CHECK(service.locate(LocateRequest(reference)).empty());
        CHECK(source->requestedTiles().empty());
    }
    SECTION("Unknown named lookup parts are left to the datasource to reject")
    {
        reference["id"]["unknown"] = 1;
        CHECK(service.locate(LocateRequest(reference)).empty());
        CHECK(source->requestedTypeId_ == "Road");
        CHECK(source->requestedFeatureId_ == LocateRequest(reference).featureId_);
        CHECK(source->requestedTiles().empty());
    }
    SECTION("Named and canonical inputs are mutually exclusive")
    {
        reference["featureId"] = "Road.1.42";
        CHECK_THROWS(LocateRequest(reference));
    }
}

TEST_CASE(
    "Service delegates partial and provider-specific locate keys without inventing ID parts",
    "[Service][locate][partial-id]")
{
    auto const key = GENERATE("roadId", "externalRoadId", "backendRoadId");
    auto const named = GENERATE(true, false);
    Service service(std::make_shared<MemCache>(8), false);
    auto source = std::make_shared<PartialLocateDataSource>();
    service.add(source);
    auto input = nlohmann::json{{"mapId", "FilterMap"}, {"typeId", "Road"}};
    if (named)
        input["id"] = {{key, 42}};
    else
        input["featureId"] = nlohmann::json::array({key, 42});
    auto request = LocateRequest(input);
    auto results = service.locate(request);
    REQUIRE(source->queries.size() == 1);
    CHECK(source->queries.front().featureId_ == request.featureId_);
    CHECK_FALSE(source->queries.front().layerId_);
    REQUIRE(results.size() == 1);
    CHECK(results.front().featureId_ == KeyValuePairs{
        {"tileId", int64_t{firstTile().value()}}, {"roadId", int64_t{42}}});
    CHECK(source->requestedTiles() == std::vector<PartitionId>{firstTile()});
}

TEST_CASE(
    "Partial locate preserves explicit layer and partition constraints",
    "[Service][locate][partial-id]")
{
    Service service(std::make_shared<MemCache>(8), false);
    auto source = std::make_shared<PartialLocateDataSource>();
    service.add(source);
    LocateRequest request{"FilterMap", "Road", {{"roadId", int64_t{42}}}};
    request.layerId_ = "Road";
    request.partition_ = firstTile();
    auto matches = true;
    SECTION("Matching context") {}
    SECTION("Different layer") { request.layerId_ = "Other"; matches = false; }
    SECTION("Different tile") { request.partition_ = secondTile(); matches = false; }
    SECTION("Different partition kind") { request.partition_ = PartitionId::object(1); matches = false; }
    auto results = service.locate(request);
    REQUIRE(source->queries.size() == 1);
    CHECK(source->queries.front().layerId_ == request.layerId_);
    CHECK(source->queries.front().partition_ == request.partition_);
    CHECK(results.size() == (matches ? 1 : 0));
    CHECK(source->requestedTiles().size() == (matches ? 1 : 0));
}

TEST_CASE(
    "Repeated locate completion releases stack state after the final callback",
    "[Service][locate][partial-id]")
{
    Service service(std::make_shared<MemCache>(8), false);
    auto source = std::make_shared<PartialLocateDataSource>();
    service.add(source);
    LocateRequest request{"FilterMap", "Road", {{"roadId", int64_t{42}}}};
    request.layerId_ = "Road";
    request.partition_ = firstTile();
    // Exercise both the first worker delivery and warm-cache completion; each
    // synchronous locate destroys its execution state as soon as it returns.
    for (int iteration = 0; iteration < 100; ++iteration) {
        REQUIRE(service.locate(request).size() == 1);
    }
    CHECK(source->queries.size() == 100);
}

TEST_CASE(
    "Complete secondary locate IDs still use schema ordering while malformed canonical IDs fail",
    "[Service][locate][partial-id]")
{
    Service service(std::make_shared<MemCache>(8), false);
    auto source = std::make_shared<PartialLocateDataSource>();
    service.add(source);
    SECTION("Complete secondary composition")
    {
        LocateRequest request{"FilterMap", "Road", {
            {"externalRoadId", int64_t{42}}, {"tileId", int64_t{firstTile().value()}}}};
        auto results = service.locate(request);
        REQUIRE(results.size() == 1);
        REQUIRE(source->queries.size() == 1);
        CHECK(source->queries.front().featureId_ == KeyValuePairs{
            {"tileId", int64_t{firstTile().value()}}, {"externalRoadId", int64_t{42}}});
        CHECK(source->queries.front().layerId_ == "Road");
    }
    SECTION("Incomplete canonical string is not a provider-specific key")
    {
        CHECK(service.locate(LocateRequest(nlohmann::json{
            {"mapId", "FilterMap"}, {"featureId", "Road.42"}})).empty());
        CHECK(source->queries.empty());
        CHECK(source->requestedTiles().empty());
    }
}

TEST_CASE(
    "Partial locate candidates retain the original datasource registration",
    "[Service][locate][partial-id][source-lifecycle]")
{
    Service service(std::make_shared<MemCache>(8), false);
    auto source = std::make_shared<PartialLocateDataSource>();
    auto replacement = std::make_shared<PartialLocateDataSource>("ReplacementLocatePool");
    service.add(source);
    source->onLocate = [&]
    {
        service.remove(source);
        service.add(replacement);
    };
    auto results = service.locate(LocateRequest{
        "FilterMap", "Road", {{"roadId", int64_t{42}}}});
    CHECK(results.empty());
    CHECK(source->queries.size() == 1);
    CHECK(source->requestedTiles().empty());
    CHECK(replacement->queries.empty());
    CHECK(replacement->requestedTiles().empty());
}

TEST_CASE(
    "Catalog source assertions preserve unique primary map addressing",
    "[feature-layer-filter][Service][source-id]")
{
    Service service(std::make_shared<MemCache>(32), false);
    auto primary = std::make_shared<FilterDataSource>();
    service.add(primary);

    auto catalog = service.sourceCatalog();
    REQUIRE(catalog.sources.size() == 1);
    auto const sourceId =
        catalog.sources.front().descriptor.sourceId;
    REQUIRE_FALSE(sourceId.empty());
    REQUIRE(sourceId != "FilterServicePool");

    auto matching = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{firstTile()},
        filterDefinition());
    matching->sourceId_ = sourceId;
    REQUIRE(service.request(matching));
    matching->wait();
    REQUIRE(
        matching->getStatus() ==
        RequestStatus::Success);

    auto mismatching = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{secondTile()},
        filterDefinition());
    mismatching->sourceId_ = "not-this-source";
    REQUIRE_FALSE(service.request(mismatching));
    REQUIRE(
        mismatching->getStatus() ==
        RequestStatus::NoDataSource);

    REQUIRE_THROWS(
        service.add(
            std::make_shared<FilterDataSource>(
                "SecondPrimaryPool")));
    auto addOn =
        std::make_shared<FilterDataSource>(
            "AddOnPool",
            true);
    REQUIRE_NOTHROW(service.add(addOn));
    auto catalogWithAddOn = service.sourceCatalog();
    auto addOnEntry = std::ranges::find_if(
        catalogWithAddOn.sources,
        [](auto const& entry) {
            return entry.info &&
                entry.info->isAddOn_;
        });
    REQUIRE(
        addOnEntry !=
        catalogWithAddOn.sources.end());
    auto addOnOnly = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{secondTile()},
        filterDefinition());
    addOnOnly->sourceId_ =
        addOnEntry->descriptor.sourceId;
    REQUIRE_FALSE(service.request(addOnOnly));
    REQUIRE(
        addOnOnly->getStatus() ==
        RequestStatus::NoDataSource);
}

TEST_CASE(
    "Tile admission rejects an entire bundle after same-schema authorization changes",
    "[Service][authorization][source-lifecycle]")
{
    Service service(std::make_shared<MemCache>(8), false);
    auto source = std::make_shared<FilterDataSource>();
    auto addOn = std::make_shared<FilterDataSource>("GatedAdmissionAddOn", true);
    addOn->requireAuthHeaderRegexMatchOption("authorization", std::regex("allowed"));
    REQUIRE(source->info().schemaId_ == addOn->info().schemaId_);
    service.add(source);

    auto first = std::make_shared<
        LayerTilesRequest>("FilterMap", "Road", std::vector<PartitionId>{firstTile()});
    auto second = std::make_shared<
        LayerTilesRequest>("FilterMap", "Road", std::vector<PartitionId>{secondTile()});
    auto empty =
        std::make_shared<LayerTilesRequest>("FilterMap", "Road", std::vector<PartitionId>{});
    size_t emptyCompletions = 0;
    empty->onDone_ = [&](RequestStatus status)
    {
        REQUIRE(status == RequestStatus::Success);
        ++emptyCompletions;
        // Both nonempty members are authorized, but neither is admitted yet.
        service.add(addOn);
    };
    std::atomic_size_t results = 0;
    first->onFeatureLayer([&](PartitionFeatureLayer::Ptr) { ++results; });
    second->onFeatureLayer([&](PartitionFeatureLayer::Ptr) { ++results; });

    auto const accepted =
        service.request(std::vector<LayerTilesRequest::Ptr>{first, second, empty}, AuthHeaders{});
    first->wait();
    second->wait();
    CHECK_FALSE(accepted);
    CHECK(first->getStatus() == RequestStatus::Aborted);
    CHECK(second->getStatus() == RequestStatus::Aborted);
    CHECK(emptyCompletions == 1);
    CHECK(results == 0);
    CHECK(source->requestedTiles().empty());
    CHECK(addOn->requestedTiles().empty());
}

TEST_CASE(
    "Filter admission retains its generation across the initial status callback",
    "[feature-layer-filter][Service][source-lifecycle]")
{
    auto const replacePrimary = GENERATE(false, true);
    Service service(std::make_shared<MemCache>(8), false);
    auto source = std::make_shared<FilterDataSource>();
    auto replacement =
        std::make_shared<FilterDataSource>("FilterAdmissionReplacement", !replacePrimary);
    REQUIRE(source->info().schemaId_ == replacement->info().schemaId_);
    service.add(source);

    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{firstTile()},
        filterDefinition());
    bool replaced = false;
    request->onStatus(
        [&](nlohmann::json const& status)
        {
            if (status.at("state") == "Open" && !replaced) {
                replaced = true;
                if (replacePrimary) {
                    service.remove(source);
                }
                service.add(replacement);
            }
        });
    std::atomic_size_t results = 0;
    request->onFilterResult([&](PartitionSubsetLayer::Ptr) { ++results; });

    auto const accepted = service.request(request, AuthHeaders{});
    request->wait();
    CHECK(replaced);
    CHECK_FALSE(accepted);
    CHECK(request->getStatus() == RequestStatus::Aborted);
    CHECK(results == 0);
    CHECK(source->requestedTiles().empty());
    CHECK(replacement->requestedTiles().empty());
}

TEST_CASE(
    "Relation descendants cannot load from a replacement datasource generation",
    "[feature-layer-filter][Service][source-lifecycle][relations]")
{
    Service service(std::make_shared<MemCache>(8), false);
    auto source = std::make_shared<RelationDataSource>(firstTile(), secondTile());
    auto replacement = std::make_shared<FilterDataSource>("RelationAdmissionReplacement");
    service.add(source);
    source->onLocate_ = [&]
    {
        // The source job has delivered its tile and left the scheduler. Its
        // still-running filter callback must not admit a new-generation target.
        service.remove(source);
        service.add(replacement);
    };
    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{firstTile()},
        FeatureLayerFilterRequest{
            .filterId_ = "generation-pinned-relation",
            .generation_ = 1,
            .channels_ =
                {
                    FeatureLayerFilterChannel{
                        .channelId_ = "connected",
                        .scope_ = FeatureLayerFilterScope::Relation,
                        .featureTypes_ = {"Road"},
                        .geometryName_ = "relation",
                        .relation_ =
                            FeatureLayerStoredRelationOptions{
                                .relationNamePattern_ = "connected",
                            },
                    },
                },
        });
    std::vector<PartitionSubsetLayer::Ptr> results;
    request->onFilterResult(
        [&](PartitionSubsetLayer::Ptr layer) { results.push_back(std::move(layer)); });

    REQUIRE(service.request(request, AuthHeaders{}));
    request->wait();
    REQUIRE(source->locateCalls() == 1);
    CHECK(source->requestedTiles() == std::vector<PartitionId>{firstTile()});
    CHECK(replacement->requestedTiles().empty());
    REQUIRE(results.size() == 1);
    CHECK(std::ranges::any_of(
        results.front()->issues(),
        [](FilterIssue const& issue) {
            return issue.message_.find("Could not load relation target tile") != std::string::npos;
        }));
}

TEST_CASE(
    "Locate candidates cannot load from a recomposed datasource generation",
    "[Service][locate][source-lifecycle]")
{
    Service service(std::make_shared<MemCache>(8), false);
    auto source = std::make_shared<RelationDataSource>(firstTile(), secondTile());
    auto addOn = std::make_shared<FilterDataSource>("LocateAdmissionAddOn", true);
    service.add(source);
    source->onLocate_ = [&]
    {
        service.add(addOn);
    };

    auto results = service.locate(LocateRequest{
        "FilterMap",
        "Road",
        {{"tileId", static_cast<int64_t>(secondTile().value())}, {"externalRoadId", int64_t{2}}}});
    CHECK(results.empty());
    CHECK(source->locateCalls() == 1);
    CHECK(source->requestedTiles().empty());
    CHECK(addOn->requestedTiles().empty());
}

TEST_CASE(
    "Datasource replacement invalidates cached map tiles",
    "[feature-layer-filter][Service][source-lifecycle]")
{
    auto cache = std::make_shared<MemCache>(32);
    Service service(cache, false);
    auto firstSource =
        std::make_shared<VersionedFilterDataSource>(
            "ReplacementPoolA",
            "first");
    service.add(firstSource);

    auto loadRevision = [&](std::string expectedRevision)
    {
        auto request = std::make_shared<
            LayerTilesRequest>("FilterMap", "Road", std::vector<PartitionId>{firstTile()});
        std::string actualRevision;
        request->onFeatureLayer(
            [&](PartitionFeatureLayer::Ptr layer)
            { actualRevision = layer->info().at("Producer/revision").get<std::string>(); });
        REQUIRE(service.request(std::vector<LayerTilesRequest::Ptr>{request}));
        request->wait();
        REQUIRE(request->getStatus() == RequestStatus::Success);
        REQUIRE(actualRevision == expectedRevision);
    };

    loadRevision("first");
    service.remove(firstSource);
    auto secondSource =
        std::make_shared<VersionedFilterDataSource>(
            "ReplacementPoolB",
            "second");
    service.add(secondSource);
    loadRevision("second");
}

TEST_CASE(
    "Explicit map cache reset reloads only an authorized ready primary map",
    "[Service][Cache][authorization]")
{
    auto cache = std::make_shared<MemCache>(32);
    Service service(cache, false);
    auto source =
        std::make_shared<FilterDataSource>(
            "ExplicitResetPool");
    source->requireAuthHeaderRegexMatchOption(
        "X-USER-ROLE",
        std::regex("^resetter$"));
    service.add(source);

    auto load = [&]
    {
        auto request = std::make_shared<
            LayerTilesRequest>("FilterMap", "Road", std::vector<PartitionId>{firstTile()});
        REQUIRE(service.request(
            std::vector<LayerTilesRequest::Ptr>{request},
            AuthHeaders{{"X-User-Role", "resetter"}}));
        request->wait();
        REQUIRE(
            request->getStatus() ==
            RequestStatus::Success);
    };

    load();
    load();
    REQUIRE(source->requestedTiles().size() == 1);
    REQUIRE_FALSE(service.resetMapCache(
        "UnknownMap",
        AuthHeaders{{"X-User-Role", "resetter"}}));
    REQUIRE_FALSE(service.resetMapCache(
        "FilterMap",
        AuthHeaders{}));
    REQUIRE(service.resetMapCache(
        "FilterMap",
        AuthHeaders{{"x-user-role", "resetter"}}));

    load();
    REQUIRE(source->requestedTiles().size() == 2);
}

TEST_CASE(
    "Explicit map cache reset rejects stale in-flight publication",
    "[Service][Cache][concurrency]")
{
    Service service(std::make_shared<MemCache>(32), false);
    auto source =
        std::make_shared<BlockingResetDataSource>();
    service.add(source);

    auto staleRequest = std::make_shared<
        LayerTilesRequest>("FilterMap", "Road", std::vector<PartitionId>{firstTile()});
    REQUIRE(service.request(
        std::vector<LayerTilesRequest::Ptr>{
            staleRequest}));

    auto const firstStarted =
        source->waitForFirstStart();
    auto const resetSucceeded =
        firstStarted &&
        service.resetMapCache("FilterMap");
    source->releaseFirst();
    REQUIRE(firstStarted);
    REQUIRE(resetSucceeded);
    REQUIRE(
        staleRequest->getStatus() ==
        RequestStatus::Aborted);

    auto loadRevision = [&]
    {
        auto request = std::make_shared<
            LayerTilesRequest>("FilterMap", "Road", std::vector<PartitionId>{firstTile()});
        std::string revision;
        request->onFeatureLayer(
            [&](PartitionFeatureLayer::Ptr layer)
            { revision = layer->info().at("Producer/revision").get<std::string>(); });
        REQUIRE(service.request(
            std::vector<LayerTilesRequest::Ptr>{
                request}));
        request->wait();
        REQUIRE(
            request->getStatus() ==
            RequestStatus::Success);
        return revision;
    };

    REQUIRE(loadRevision() == "fresh");
    REQUIRE(source->fillCount() == 2);
    REQUIRE(loadRevision() == "fresh");
    REQUIRE(source->fillCount() == 2);
}

TEST_CASE(
    "Datasource failures terminally abort filter requests and clear in-flight work",
    "[feature-layer-filter][Service][failure]")
{
    Service service(std::make_shared<MemCache>(32), false);
    auto dataSource =
        std::make_shared<FailingFilterDataSource>();
    service.add(dataSource);

    auto run = [&]()
    {
        auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
            "FilterMap",
            "Road",
            std::vector<PartitionId>{firstTile()},
            filterDefinition());
        REQUIRE(service.request(request));
        request->wait();
        REQUIRE(
            request->getStatus() ==
            RequestStatus::Aborted);
    };

    run();
    run();
    REQUIRE(dataSource->attempts() == 2);
}

TEST_CASE(
    "Failed filter outputs expire independently and recover through the tile cache",
    "[feature-layer-filter][Service][failure][TTL]")
{
    auto cache = std::make_shared<MemCache>(32);
    Service service(cache, false);
    auto source = std::make_shared<ErrorReportingFilterDataSource>();
    service.add(source);

    auto definition = filterDefinition();
    std::optional<std::string> relationFilter;
    SECTION("Feature and attribute styles") {}
    SECTION("Relation styles")
    {
        relationFilter = "true";
    }
    SECTION("Inactive relation styles")
    {
        relationFilter = "false";
    }
    if (relationFilter) {
        // Keep the relation after the ordinary channels: a failed source must
        // preserve both channel identity and position throughout finalization.
        definition.channels_.push_back(FeatureLayerFilterChannel{
            .channelId_ = "relations",
            .entryFilter_ = *relationFilter,
            .scope_ = FeatureLayerFilterScope::Relation,
            .relation_ = FeatureLayerStoredRelationOptions{},
        });
    }

    auto requestOutputs = [&]
    {
        auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
            "FilterMap",
            "Road",
            std::vector<TileId>{firstTile(), secondTile()},
            definition);
        std::mutex mutex;
        std::map<PartitionId, TileSubsetLayer::Ptr> results;
        std::vector<std::string> requestErrors;
        request->onStatus(
            [&](nlohmann::json const& status)
            {
                if (status.contains("error")) {
                    std::lock_guard lock(mutex);
                    requestErrors.push_back(status.at("error").get<std::string>());
                }
            });
        request->onFilterResult(
            [&](TileSubsetLayer::Ptr layer)
            {
                std::lock_guard lock(mutex);
                results.emplace(layer->partitionId(), std::move(layer));
            });
        REQUIRE(service.request(request));
        request->wait();
        REQUIRE(request->getStatus() == RequestStatus::Success);
        REQUIRE(requestErrors.empty());
        REQUIRE(results.size() == 2);
        return results;
    };
    auto results = requestOutputs();
    auto bad = results.at(firstTile());
    REQUIRE(bad->error() == "synthetic recoverable tile error");
    REQUIRE(bad->errorCode() == 503);
    REQUIRE(bad->size() == definition.channels_.size());
    REQUIRE(bad->ttl() == std::chrono::seconds(5));
    REQUIRE(bad->toServiceJson()["ttl"] == 5000);
    REQUIRE(bad->toServiceJson()["error"]["message"] == *bad->error());
    REQUIRE_FALSE(results.at(secondTile())->error());
    REQUIRE(results.at(secondTile())->localSourceFeatureCount() == 1);
    REQUIRE(results.at(secondTile())->at(0)->featureEntryCount() == 1);

    // Inspection restrictions preserve the same failed value and expiry.
    auto inspection = std::make_shared<
        LayerTilesRequest>("FilterMap", "Road", std::vector<PartitionId>{firstTile()});
    inspection->featureIdsByTile_[firstTile()] = {
        "Road." + std::to_string(firstTile().value()) + ".42"};
    PartitionFeatureLayer::Ptr inspectionTile;
    inspection->onFeatureLayer(
        [&](PartitionFeatureLayer::Ptr layer) { inspectionTile = std::move(layer); });
    REQUIRE(service.request(std::vector<LayerTilesRequest::Ptr>{inspection}));
    inspection->wait();
    REQUIRE(inspectionTile);
    REQUIRE(inspectionTile->error() == bad->error());
    REQUIRE(inspectionTile->timestamp() == bad->timestamp());
    REQUIRE(inspectionTile->ttl() == bad->ttl());

    source->recover();
    REQUIRE(requestOutputs().at(firstTile())->error());  // No hammering during its TTL.
    auto cached = cache->getTileLayer(bad->id(), source->info()).tile;
    REQUIRE(cached);
    cached->setTimestamp(std::chrono::system_clock::now() - std::chrono::seconds(6));
    cache->putTileLayer(cached);
    auto recovered = requestOutputs().at(firstTile());
    REQUIRE_FALSE(recovered->error());
    REQUIRE(recovered->localSourceFeatureCount() == 1);
    REQUIRE_FALSE(recovered->ttl());
}

TEST_CASE(
    "An errored point-group output retains healthy halo contributions",
    "[feature-layer-filter][Service][point-group][failure][TTL]")
{
    auto const western = TileId::fromTileXY(10, 4, 4);
    auto const eastern = western.eastNeighbour();
    auto const boundary = western.northEastWgs84().first;
    auto const latitude = western.centerWgs84().second;
    auto source = std::make_shared<PointGroupDataSource>(
        western,
        eastern,
        Point{boundary - 0.25, latitude, 0},
        Point{boundary + 0.25, latitude, 0});
    auto cache = std::make_shared<MemCache>(64);
    Service service(cache, false);
    service.add(source);

    // The grid cell belongs to the eastern output. Its own source fails, but
    // the western halo still contributes a valid point to that same cell.
    auto info = source->info();
    auto failed = std::make_shared<PartitionFeatureLayer>(
        eastern,
        info.stringPoolId_,
        info.mapId_,
        info.getLayer("Road"),
        cache->getStringPool(info.stringPoolId_));
    failed->setError("output source unavailable");
    failed->setErrorCode(503);
    failed->setTtl(std::chrono::seconds{5});
    failed->setSourceId(service.sourceCatalog().sources.at(0).descriptor.sourceId);
    cache->putTileLayer(failed);

    FeatureLayerFilterRequest definition{
        .filterId_ = "failed-group-output",
        .channels_ =
            {
                FeatureLayerFilterChannel{
                    .channelId_ = "merged",
                    .entryFields_ = {"count($features.*)"},
                    .geometryTypes_ = uint32_t{1} << static_cast<uint8_t>(GeomType::Points),
                    .geometryName_ = "merge",
                    .group_ =
                        FeatureLayerPointGridGroup{
                            .origin_ = {boundary - 1.0, latitude - 1.0, -5.0},
                            .cellSize_ = {2.0, 2.0, 10.0},
                        },
                },
            },
    };
    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{eastern},
        definition);
    PartitionSubsetLayer::Ptr output;
    request->onFilterResult([&](PartitionSubsetLayer::Ptr layer) { output = std::move(layer); });
    REQUIRE(service.request(request));
    request->wait();

    REQUIRE(request->getStatus() == RequestStatus::Success);
    REQUIRE(output);
    CHECK(output->error() == failed->error());
    CHECK(output->errorCode() == failed->errorCode());
    CHECK(output->timestamp() == failed->timestamp());
    CHECK(output->ttl() == failed->ttl());
    REQUIRE(output->size() == 1);
    REQUIRE(output->at(0)->groupEntryCount() == 1);
    output->at(0)->forEachGroupEntry(
        [&](model_ptr<GroupEntry> const& group)
        {
            CHECK(group->memberFeatureIds()->size() == 1);
            CHECK(group->values()->toJson() == nlohmann::json::array({nlohmann::json::array({1})}));
            return true;
        });
}

TEST_CASE(
    "Service bounds error lifetimes while preserving shorter producer TTLs",
    "[feature-layer-filter][Service][failure][TTL]")
{
    auto const ttlMs = GENERATE(-1, 0, 1000, 60000);
    auto const errorTtl = std::chrono::milliseconds(GENERATE(250, 5000, 12000));
    auto const ttl = ttlMs < 0 ? std::nullopt : std::optional(std::chrono::milliseconds(ttlMs));
    auto source = std::make_shared<ErrorReportingFilterDataSource>(ttl);
    source->setTtl(std::chrono::hours(1));
    Service service(std::make_shared<MemCache>(32), false, std::chrono::hours(2), 1, errorTtl);
    service.add(source);
    auto request = std::make_shared<
        LayerTilesRequest>("FilterMap", "Road", std::vector<PartitionId>{firstTile()});
    PartitionFeatureLayer::Ptr tile;
    request->onFeatureLayer([&](PartitionFeatureLayer::Ptr layer) { tile = std::move(layer); });
    REQUIRE(service.request(std::vector<LayerTilesRequest::Ptr>{request}));
    request->wait();
    REQUIRE(tile);
    REQUIRE(tile->error());
    REQUIRE(tile->ttl() == (ttlMs > 0 ? std::min(*ttl, errorTtl) : errorTtl));
}

TEST_CASE("Service rejects negative error tile TTLs", "[Service][failure][TTL]")
{
    REQUIRE_THROWS_WITH(
        Service(
            std::make_shared<MemCache>(),
            false,
            std::chrono::milliseconds{0},
            1,
            std::chrono::milliseconds{-1}),
        "Error tile TTL must not be negative.");
}

TEST_CASE(
    "A failed point-group halo limits only its dependent output",
    "[feature-layer-filter][Service][point-group][failure][TTL]")
{
    auto const western = TileId::fromTileXY(10, 4, 4);
    auto const eastern = western.eastNeighbour();
    auto const failedHalo = western.neighbour(-1, 0);
    auto const [longitude, latitude] = western.centerWgs84();
    auto source = std::make_shared<PointGroupDataSource>(
        western,
        eastern,
        Point{longitude, latitude, 0},
        Point{longitude, latitude, 0});
    auto cache = std::make_shared<MemCache>(64);
    Service service(
        cache,
        false,
        std::chrono::milliseconds{0},
        1,
        std::chrono::seconds{5},
        std::chrono::seconds{11});
    service.add(source);
    auto info = source->info();
    auto failed = std::make_shared<PartitionFeatureLayer>(
        failedHalo,
        info.stringPoolId_,
        info.mapId_,
        info.getLayer("Road"),
        cache->getStringPool(info.stringPoolId_));
    failed->setError("halo unavailable");
    failed->setTtl(std::chrono::seconds(5));
    failed->setSourceId(service.sourceCatalog().sources.at(0).descriptor.sourceId);
    cache->putTileLayer(failed);

    auto definition = filterDefinition();
    definition.channels_.resize(1);
    definition.channels_.front().featureFields_.clear();
    definition.channels_.front().entryFilter_.reset();
    definition.channels_.front().geometryName_ = "merge";
    definition.channels_.front().group_ = FeatureLayerPointGridGroup{
        .origin_ = {longitude - 1.0, latitude - 1.0, -5.0},
        .cellSize_ = {2.0, 2.0, 10.0}};
    definition.channels_.front().geometryTypes_ = uint32_t{1}
        << static_cast<uint8_t>(GeomType::Points);
    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{western, eastern},
        definition);
    std::map<PartitionId, PartitionSubsetLayer::Ptr> results;
    std::mutex mutex;
    request->onFilterResult(
        [&](PartitionSubsetLayer::Ptr layer)
        {
            std::lock_guard lock(mutex);
            results.emplace(layer->partitionId(), std::move(layer));
        });
    REQUIRE(service.request(request));
    request->wait();
    REQUIRE(request->getStatus() == RequestStatus::Success);
    REQUIRE(results.size() == 2);
    REQUIRE(results.at(western)->error());
    REQUIRE(results.at(western)->error()->find("halo unavailable") != std::string::npos);
    REQUIRE(results.at(western)->timestamp() == failed->timestamp());
    REQUIRE(results.at(western)->ttl() == failed->ttl());
    REQUIRE_FALSE(results.at(eastern)->error());
    // Healthy output depends on empty halo tiles, not on the western error.
    REQUIRE(results.at(eastern)->ttl() == std::chrono::seconds{11});
}

TEST_CASE(
    "Interactive filter JSON preserves exact channel and generation identity",
    "[feature-layer-filter][tiles-request]")
{
    nlohmann::json envelope = {
        {"filterId", "styled-layer:17"},
        {"generation", 8},
        {"channels", {
            {
                {"channelId", "roads"},
                {"scope", "feature"},
                {"featureFilter", "enabled"},
                {"entryFilter", "typeId == 'Road'"},
                {"rewrite", false},
                {"featureTypes", {"Road"}},
                {"featureFields", {"typeId"}},
                {"entryFields", {"color"}},
                {"geometryTypes", 6},
                {"geometryName", "centerline"},
            },
            {
                {"channelId", "relations"},
                {"scope", "relation"},
                {"geometryName", "*"},
                {"relation", {
                    {"namePattern", "connected.*"},
                    {"recursive", true},
                    {"mergeTwoway", true},
                }},
            },
        }},
        {"bindings", {
            {"enabled", true},
            {"threshold", 12.5},
            {"missing", nullptr},
        }},
    };
    nlohmann::json request = {
        {"mapId", "FilterMap"},
        {"layerId", "Road"},
        {"sourceId", "optional-source-assertion"},
        {"tileIds", {
            firstTile().value(),
            secondTile().value(),
            firstTile().value(),
        }},
        {"roots", {
            {
                {"tileId", firstTile().value()},
                {"typeId", "Road"},
                {"featureId", {
                    "tileId", int64_t{1},
                    "roadId", int64_t{42},
                }},
            },
        }},
    };

    detail::inheritFilterFields(request, envelope);
    auto parsed =
        detail::parseLayerTilesRequestJson(request);

    REQUIRE(parsed.sourceId ==
            std::optional<std::string>{
                "optional-source-assertion"});
    REQUIRE(parsed.filterRequest.has_value());
    REQUIRE(parsed.exactRoots.size() == 1);
    REQUIRE(parsed.exactRoots[0].partitionId_ == firstTile());
    REQUIRE(
        parsed.exactRoots[0].typeId_ ==
        "Road");
    REQUIRE(parsed.filterRequest->filterId_ ==
            "styled-layer:17");
    REQUIRE(parsed.filterRequest->generation_ == 8);
    REQUIRE(parsed.filterRequest->channels_.size() == 2);
    auto const& feature =
        parsed.filterRequest->channels_[0];
    REQUIRE(feature.channelId_ == "roads");
    REQUIRE(feature.scope_ ==
            FeatureLayerFilterScope::Feature);
    REQUIRE(feature.geometryName_ ==
            std::optional<std::string>{"centerline"});
    auto const& relation =
        parsed.filterRequest->channels_[1];
    REQUIRE(relation.scope_ ==
            FeatureLayerFilterScope::Relation);
    REQUIRE_FALSE(relation.geometryName_.has_value());
    REQUIRE(relation.relation_.has_value());
    REQUIRE(relation.relation_->recursive_);
    REQUIRE(relation.relation_->mergeTwoway_);
    REQUIRE(
        detail::collectFilterPartitionIds(parsed) ==
        std::vector<PartitionId>{firstTile(), secondTile()});

    auto serialized =
        detail::filterRequestToJson(
            *parsed.filterRequest);
    REQUIRE(serialized["filterId"] ==
            "styled-layer:17");
    REQUIRE(serialized["generation"] == 8);
    REQUIRE_FALSE(serialized.contains("deliveryEpoch"));
    REQUIRE_FALSE(serialized.contains("deliveryEpochs"));
    REQUIRE(serialized["channels"].size() == 2);
    REQUIRE(
        serialized["channels"][1]["geometryName"] ==
        "*");
}

TEST_CASE(
    "Interactive filter JSON rejects removed delivery epoch fields",
    "[feature-layer-filter][tiles-request]")
{
    auto envelope = nlohmann::json::object({
        {"filterId", "styled-layer:17"},
        {"generation", 8},
        {"deliveryEpoch", 1},
        {"channels", nlohmann::json::array({{
            {"channelId", "roads"},
            {"scope", "feature"},
            {"entryFilter", "typeId == 'Road'"},
        }})},
    });
    nlohmann::json request = {
        {"mapId", "FilterMap"},
        {"layerId", "Road"},
        {"tileIds", {firstTile().value()}},
    };
    detail::inheritFilterFields(request, envelope);
    REQUIRE_THROWS_WITH(
        detail::parseLayerTilesRequestJson(request),
        Catch::Matchers::ContainsSubstring("deliveryEpoch"));

    envelope.erase("deliveryEpoch");
    request = {
        {"mapId", "FilterMap"},
        {"layerId", "Road"},
        {"tileIds", {firstTile().value()}},
        {"deliveryEpochs", nlohmann::json::array()},
    };
    detail::inheritFilterFields(request, envelope);
    REQUIRE_THROWS_WITH(
        detail::parseLayerTilesRequestJson(request),
        Catch::Matchers::ContainsSubstring("deliveryEpoch"));
}

TEST_CASE(
    "REST filter JSON keeps definition on its envelope",
    "[feature-layer-filter][tiles-request]")
{
    nlohmann::json envelope = {
        {"channels",
         {{
             {"channelId", "roads"},
             {"scope", "auto"},
             {"entryFilter", "Road"},
             {"rewrite", true},
         }}},
        {"bindings", {{"selected", false}}},
    };
    auto definition = detail::parseRestFilterEnvelopeJson(envelope);
    REQUIRE(definition.filterId_.empty());
    REQUIRE(definition.generation_ == 0);
    REQUIRE(definition.channels_.size() == 1);
    CHECK(definition.channels_[0].rewrite_);
    envelope["channels"][0]["rewrite"] = "true";
    CHECK_THROWS_AS(detail::parseRestFilterEnvelopeJson(envelope), std::invalid_argument);
    REQUIRE(definition.channels_[0].scope_ ==
            FeatureLayerFilterScope::Auto);

    nlohmann::json request = {
        {"mapId", "FilterMap"},
        {"layerId", "Road"},
        {"tileIds", {
            firstTile().value(),
            secondTile().value(),
        }},
    };
    auto parsed =
        detail::parseRestFilterLayerRequestJson(
            request,
            definition);
    REQUIRE(parsed.filterRequest.has_value());
    REQUIRE(
        detail::collectFilterPartitionIds(parsed) ==
        std::vector<PartitionId>{firstTile(), secondTile()});

    request["channels"] = nlohmann::json::array();
    REQUIRE_THROWS(
        detail::parseRestFilterLayerRequestJson(
            request,
            definition));

    request.erase("channels");
    request.erase("tileIds");
    request["tileIdsByNextStage"] =
        nlohmann::json::array();
    try {
        (void)detail::parseRestFilterLayerRequestJson(
            request,
            definition);
        FAIL("staged tile lists must be rejected");
    }
    catch (std::runtime_error const& error) {
        REQUIRE(
            std::string(error.what()) ==
            "tileIdsByNextStage is not supported; use tileIds");
    }
}

TEST_CASE(
    "Tile request parser preserves metadata source-data tile zero",
    "[tiles-request]")
{
    auto parsed = detail::parseLayerTilesRequestJson({
        {"mapId", "FilterMap"},
        {"layerId", "Metadata-RegistryMetadata"},
        {"tileIds", {0}},
    });
    REQUIRE(parsed.tileIds.size() == 1);
    REQUIRE(parsed.tileIds[0].value() == 0);

    // Parsing preserves tagged and numeric zero; the authorized layer supplies its meaning.
    auto sourceData =
        LayerInfo::fromJson({{"type", "SourceData"}, {"serviceMetadata", true}}, "Registry");
    auto spatial = LayerInfo::fromJson(nlohmann::json::object(), "Road");
    auto object = PartitionId::object(0);
    CHECK(sourceData->acceptsPartition(parsed.tileIds.front()));
    CHECK_FALSE(spatial->acceptsPartition(parsed.tileIds.front()));
    CHECK_FALSE(sourceData->acceptsPartition(object));
}

TEST_CASE(
    "Tile request JSON rejects out-of-domain identities and scheduling hints",
    "[feature-layer-filter][tiles-request]")
{
    auto requireError = [](auto&& parse, std::string_view expected) {
        try {
            parse();
            FAIL("request must be rejected");
        }
        catch (std::runtime_error const& error) {
            REQUIRE(std::string_view(error.what()) == expected);
        }
    };

    auto request = nlohmann::json{
        {"mapId", "FilterMap"},
        {"layerId", "Road"},
        {"tileIds", {
            firstTile().value(),
        }},
    };

    request["priorityTileIds"] = {
        secondTile().value(),
    };
    requireError(
        [&] { (void)detail::parseLayerTilesRequestJson(request); },
        "priorityPartitionIds must be contained in tileIds");

    request.erase("priorityTileIds");
    request["roots"] = {{
        {"tileId", secondTile().value()},
        {"typeId", "Road"},
        {"featureId", {
            "tileId", int64_t{1},
            "roadId", int64_t{42},
        }},
    }};
    requireError(
        [&] {
            (void)detail::parseLayerTilesRequestJson(
                request);
        },
        "roots tileId values must be contained in tileIds");

    request["roots"][0]["tileId"] =
        firstTile().value();
    request["roots"][0]["featureId"][3] =
        std::numeric_limits<uint64_t>::max();
    requireError(
        [&] {
            (void)detail::parseLayerTilesRequestJson(
                request);
        },
        "roots featureId integer values exceed the signed 64-bit model domain");

    request.erase("roots");
    request["tileIds"] = {
        std::numeric_limits<uint64_t>::max(),
    };
    requireError(
        [&] {
            (void)detail::parseLayerTilesRequestJson(
                request);
        },
        "tile IDs must be signed 32-bit integers");
}

TEST_CASE(
    "Service transfers only the attachment named by the source tile",
    "[attachment][Service]")
{
    auto source =
        std::make_shared<AttachmentFilterDataSource>();
    Service service;
    service.add(source);

    auto request = AttachmentRequest{
        .tileKey_ = MapPartitionKey(LayerType::Features, "FilterMap", "Road", firstTile()),
        .name_ = "synthetic.glb",
    };
    auto result = service.attachment(request);
    REQUIRE(result.status_ == RequestStatus::Success);
    REQUIRE(result.response_);
    REQUIRE(
        result.response_->name_ ==
        "synthetic.glb");
    REQUIRE(
        result.response_->mimeType_ ==
        "model/gltf-binary");
    REQUIRE(result.response_->bytes_);
    REQUIRE(
        *result.response_->bytes_ ==
        std::vector<uint8_t>{
            0x67,
            0x6c,
            0x54,
            0x46});
    REQUIRE(
        result.response_->etag_ ==
        std::optional<std::string>{
            "\"synthetic\""});
    REQUIRE(source->attachmentCalls() == 1);

    request.name_ = "other.glb";
    result = service.attachment(request);
    REQUIRE(result.status_ == RequestStatus::Success);
    REQUIRE_FALSE(result.response_);
    REQUIRE(source->attachmentCalls() == 1);
}

TEST_CASE("Filter outputs preserve warnings even when no features match", "[feature-layer-filter][warnings]")
{
    class WarnedSource : public FilterDataSource {
        void fill(TileFeatureLayer::Ptr const& tile) override {
            FilterDataSource::fill(tile);
            tile->addWarning("duplicate Road.42");
        }
    };
    Service service(std::make_shared<MemCache>(32), false);
    service.add(std::make_shared<WarnedSource>());
    auto filter = filterDefinition();
    for (auto& channel : filter.channels_) channel.featureFilter_ = "false";
    auto request = std::make_shared<FeatureLayerFilterTilesRequest>("FilterMap", "Road",
        std::vector<TileId>{firstTile()}, filter);
    TileSubsetLayer::Ptr output;
    request->onFilterResult([&output](auto layer) { output = std::move(layer); });
    REQUIRE(service.request(request));
    request->wait();
    REQUIRE(request->getStatus() == RequestStatus::Success);
    REQUIRE(output);
    REQUIRE_FALSE(output->error());
    for (size_t i = 0; i < output->size(); ++i)
        REQUIRE(output->at(i)->entryCount() == 0);
    REQUIRE(output->warnings() == std::vector<std::string>{"duplicate Road.42"});
    REQUIRE(output->toJson()["warnings"] == output->warnings());
}

TEST_CASE("Point-cloud channel quotas survive canonical filter JSON", "[pointcloud][filter]")
{
    for (uint32_t quota : {0U, 262144U, 1048576U, 9'000'000U, 14'000'000U, 50'000'000U,
                           std::numeric_limits<uint32_t>::max()}) {
        nlohmann::json input = {
            {"filterId", "cloud"}, {"generation", 1},
            {"channels", {{{"channelId", "points"}, {"scope", "feature"},
                           {"geometryTypes", uint32_t{1} << static_cast<uint8_t>(mapget::GeomType::Points)},
                           {"pointCloudMaxPoints", quota}}}}
        };
        auto request = mapget::detail::parseRestFilterEnvelopeJson(input);
        REQUIRE(request.channels_.at(0).pointCloudMaxPoints_ == quota);
        REQUIRE(mapget::detail::filterRequestToJson(request)["channels"][0]["pointCloudMaxPoints"] == quota);
        for (auto invalid : {nlohmann::json(-1), nlohmann::json(1.5),
                             nlohmann::json(uint64_t{1} << 32U)}) {
            input["channels"][0]["pointCloudMaxPoints"] = invalid;
            REQUIRE_THROWS(mapget::detail::parseRestFilterEnvelopeJson(input));
        }
    }
}

TEST_CASE(
    "Prepared search rejects a stale schema before requesting tiles",
    "[feature-layer-filter][Service][search-preparation]")
{
    Service service(std::make_shared<MemCache>(8), false);
    auto source = std::make_shared<FilterDataSource>();
    service.add(source);
    auto definition = filterDefinition();
    for (auto& channel : definition.channels_)
        channel.schemaId_ = "mapget-schema:stale";
    auto request = std::make_shared<FeatureLayerFilterTilesRequest>(
        "FilterMap",
        "Road",
        std::vector<PartitionId>{firstTile()},
        definition);
    CHECK_FALSE(service.request(request));
    CHECK(request->isDone());
    CHECK(source->requestedTiles().empty());
}

/** Synthetic complete single-cell coverage with observable datasource calls. */
class SpatiallyLimitedFilterDataSource : public FilterDataSource
{
public:
    SpatiallyLimitedFilterDataSource()
    {
        auto oneCell = std::make_shared<CoverageDomain>();
        oneCell->coverage_ = {{firstTile(), firstTile(), {}}};
        oneCell->coverageComplete_ = true;
        domain = std::move(oneCell);
    }
    std::shared_ptr<const CoverageDomain> domain;

    DataSourceInfo info() override
    {
        auto info = FilterDataSource::info();
        auto layer = std::make_shared<LayerInfo>(*info.layers_.at("Road"));
        layer->coverageDomain_ = domain;
        info.layers_["Road"] = std::move(layer);
        return info;
    }
};

TEST_CASE("Excluded filter roots terminate explicitly without a source load", "[Coverage][Service]")
{
    Service service(std::make_shared<MemCache>(32), false);
    auto source = std::make_shared<SpatiallyLimitedFilterDataSource>();
    service.add(source);
    CHECK(source->domain->preparedMemoryBytes() == 0);
    CHECK(service.info().front().getLayer("Road")->coverageDomain_ == source->domain);
    FeatureLayerFilterRequest filter;
    filter.limitToSpatialExtent_ = true;
    FeatureLayerFilterChannel channel;
    channel.channelId_ = "coverage";
    channel.featureFields_ = {"id"};
    filter.channels_.push_back(channel);
    auto request = std::make_shared<FeatureLayerFilterTilesRequest>("FilterMap", "Road",
        std::vector<PartitionId>{secondTile()}, filter);
    nlohmann::json status;
    request->onStatus([&](auto const& value) { status = value; });
    REQUIRE(service.request(std::vector<FeatureLayerFilterTilesRequest::Ptr>{request}));
    request->wait();
    CHECK(source->domain->preparedMemoryBytes() > 0);
    CHECK(request->getStatus() == RequestStatus::Success);
    CHECK(status["state"] == "Success");
    CHECK(status["excludedPartitions"].size() == 1);
    CHECK(source->requestedTiles().empty());
}

TEST_CASE("Coverage-limited roots still load the full point-group halo", "[Coverage][Service]")
{
    Service service(std::make_shared<MemCache>(32), false);
    auto source = std::make_shared<SpatiallyLimitedFilterDataSource>();
    service.add(source);
    FeatureLayerFilterRequest filter;
    filter.limitToSpatialExtent_ = true;
    FeatureLayerFilterChannel channel;
    channel.channelId_ = "groups";
    channel.featureFilter_ = "true";
    channel.geometryTypes_ = uint32_t{1} << static_cast<uint8_t>(GeomType::Points);
    channel.group_ = FeatureLayerPointGridGroup{.origin_ = {0,0,0}, .cellSize_ = {1,1,1}};
    filter.channels_.push_back(channel);
    auto request = std::make_shared<FeatureLayerFilterTilesRequest>("FilterMap", "Road",
        std::vector<PartitionId>{firstTile()}, filter);
    TileSubsetLayer::Ptr output;
    request->onFilterResult([&](auto layer) { output = std::move(layer); });
    REQUIRE(service.request(request));
    request->wait();
    REQUIRE(request->getStatus() == RequestStatus::Success);
    REQUIRE(output);
    CHECK(output->warnings().empty());
    CHECK_FALSE(request->spatialExtentRestricted_.load());
    CHECK(source->requestedTiles().size() > 1);
}

TEST_CASE("Extent clipping preserves exact-root selection and original validation", "[Coverage][Service][relation]")
{
    Service service(std::make_shared<MemCache>(16), false);
    auto source = std::make_shared<SpatiallyLimitedFilterDataSource>();
    service.add(source);
    FeatureLayerFilterRequest filter;
    filter.limitToSpatialExtent_ = true;
    FeatureLayerFilterChannel channel;
    channel.channelId_ = "related";
    channel.scope_ = FeatureLayerFilterScope::Relation;
    channel.relation_.emplace();
    filter.channels_.push_back(channel);
    auto request = std::make_shared<FeatureLayerFilterTilesRequest>("FilterMap", "Road",
        std::vector<PartitionId>{firstTile(), secondTile()}, filter);
    FeatureLayerFilterRoot root;
    root.partitionId_ = secondTile();
    root.canonicalFeatureId_ = "Road.1";
    SECTION("The only selected root is excluded") {
        request->exactRoots_ = {root};
        request->onFilterResult([](auto) { FAIL("No unrelated output should be scanned"); });
        REQUIRE(service.request(request));
        request->wait();
        CHECK(request->getStatus() == RequestStatus::Success);
        CHECK(request->excludedPartitionIds_ == std::vector<PartitionId>{secondTile()});
    }
    SECTION("Excluded roots cannot bypass incoming inspection validation") {
        request->filter_.channels_.front().relation_->incoming_ = true;
        request->filter_.channels_.front().relation_->recursive_ = true;
        request->exactRoots_ = {root};
        CHECK_FALSE(service.request(request));
        CHECK(request->getStatus() == RequestStatus::Aborted);
    }
    SECTION("Invalid roots are rejected before coverage clipping") {
        root.partitionId_ = TileId::fromTileXY(1,1,2);
        request->exactRoots_ = {root};
        CHECK_FALSE(service.request(request));
        CHECK(request->getStatus() == RequestStatus::Aborted);
    }
    CHECK(source->requestedTiles().empty());
}

TEST_CASE("Only POST filter envelopes accept output extent limits", "[Coverage][tiles-request]")
{
    using Json = nlohmann::json;
    auto item = Json{{"mapId", "Map"}, {"layerId", "Layer"}, {"tileIds", {firstTile().value()}}};
    auto envelope = Json::parse(R"({"filterId":"view","generation":1,"channels":[{"channelId":"a","scope":"feature"}]})");
    CHECK_FALSE(detail::parseRestFilterEnvelopeJson(envelope).limitToSpatialExtent_);
    envelope["limitToSpatialExtent"] = true;
    CHECK(detail::parseRestFilterEnvelopeJson(envelope).limitToSpatialExtent_);
    detail::inheritFilterFields(item, envelope);
    item["limitToSpatialExtent"] = true;
    CHECK_FALSE(detail::parseLayerTilesRequestJson(item).filterRequest->limitToSpatialExtent_);
    envelope["limitToSpatialExtent"] = "true";
    CHECK_THROWS(detail::parseRestFilterEnvelopeJson(envelope));
}
