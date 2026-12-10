#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <future>
#include <map>
#include <string>

#include "gridsource/gridsource.h"
#include "mapget/model/featurelayer.h"
#include "mapget/model/mapschema.h"

using namespace mapget;
using namespace mapget::gridsource;
using namespace std::chrono_literals;

namespace
{

YAML::Node trafficConfig(std::string_view overrides = {})
{
    auto source = std::string{R"yaml(
mapId: GridTrafficTest
layers:
  - name: DevSrc-RoadLayer
    featureType: DevSrc-Road
    geometry:
      type: line
  - name: DevSrc-TrafficLayer
    featureType: DevSrc-Traffic
    kind: traffic
    traffic:
      roadLayer: DevSrc-RoadLayer
      tileLevel: 13
      updateIntervalSeconds: 5
      seed: 7
  - name: DevSrc-IntersectionLayer
    featureType: DevSrc-Intersection
    geometry:
      type: point
)yaml"};
    source.append(overrides);
    return YAML::Load(source);
}

PartitionFeatureLayer::Ptr makeTile(
    DataSourceInfo const& info,
    std::string const& layerId,
    TileId tileId = TileId::fromWgs84(11.0, 48.0, 13))
{
    return std::make_shared<PartitionFeatureLayer>(
        tileId,
        info.stringPoolId_,
        info.mapId_,
        info.getLayer(layerId),
        std::make_shared<StringPool>(info.stringPoolId_));
}

} // namespace

TEST_CASE("Grid traffic configuration validates its road affinity", "[gridsource][traffic]")
{
    REQUIRE_NOTHROW(GridDataSource(trafficConfig()));

    SECTION("defaults are applied")
    {
        auto config = YAML::Load(R"yaml(
layers:
  - name: roads
    featureType: Road
    geometry: {type: line}
  - name: traffic
    featureType: Traffic
    kind: traffic
    traffic: {roadLayer: roads}
)yaml");
        REQUIRE_NOTHROW(GridDataSource(config));
    }

    SECTION("missing road target is rejected")
    {
        auto config = trafficConfig();
        config["layers"][1]["traffic"]["roadLayer"] = "missing";
        REQUIRE_THROWS_WITH(
            GridDataSource(config),
            Catch::Matchers::ContainsSubstring("must resolve exactly once"));
    }

    SECTION("traffic object and kind must agree")
    {
        auto config = trafficConfig();
        config["layers"][1].remove("traffic");
        REQUIRE_THROWS_WITH(
            GridDataSource(config),
            Catch::Matchers::ContainsSubstring("requires a 'traffic' object"));

        config = trafficConfig();
        config["layers"][1]["kind"] = "auto";
        REQUIRE_THROWS_WITH(
            GridDataSource(config),
            Catch::Matchers::ContainsSubstring("kind 'auto'"));
    }

    SECTION("disabled road target is rejected")
    {
        auto config = trafficConfig();
        config["layers"][0]["enabled"] = false;
        REQUIRE_THROWS_WITH(
            GridDataSource(config),
            Catch::Matchers::ContainsSubstring("is disabled"));
    }

    SECTION("self and non-line road targets are rejected")
    {
        auto config = trafficConfig();
        config["layers"][1]["traffic"]["roadLayer"] = "DevSrc-TrafficLayer";
        REQUIRE_THROWS_WITH(
            GridDataSource(config),
            Catch::Matchers::ContainsSubstring("cannot reference itself"));

        config = trafficConfig();
        config["layers"][0]["geometry"]["type"] = "point";
        REQUIRE_THROWS_WITH(
            GridDataSource(config),
            Catch::Matchers::ContainsSubstring("non-traffic line layer"));
    }

    SECTION("traffic cannot redefine its fixed payload")
    {
        auto config = trafficConfig();
        config["layers"][1]["attributes"]["top"] = YAML::Load("[]");
        REQUIRE_THROWS_WITH(
            GridDataSource(config),
            Catch::Matchers::ContainsSubstring("generic attributes or relations"));
    }

    SECTION("traffic geometry is an untuned line")
    {
        auto config = trafficConfig();
        config["layers"][1]["geometry"]["density"] = 0.1;
        REQUIRE_THROWS_WITH(
            GridDataSource(config),
            Catch::Matchers::ContainsSubstring("untuned"));
    }

    SECTION("cadence and level are bounded")
    {
        auto config = trafficConfig();
        config["layers"][1]["traffic"]["updateIntervalSeconds"] = 0;
        REQUIRE_THROWS_WITH(
            GridDataSource(config),
            Catch::Matchers::ContainsSubstring("between 1 and 60"));

        config = trafficConfig();
        config["layers"][1]["traffic"]["tileLevel"] = 12;
        REQUIRE_THROWS_WITH(
            GridDataSource(config),
            Catch::Matchers::ContainsSubstring("between 13 and 15"));

        config = trafficConfig();
        config["layers"][1]["traffic"]["seed"] = uint64_t{1} << 32U;
        REQUIRE_THROWS_WITH(
            GridDataSource(config),
            Catch::Matchers::ContainsSubstring("unsigned 32-bit"));
    }

    SECTION("traffic name and type collisions are rejected without changing auto layers")
    {
        auto config = trafficConfig();
        config["layers"].push_back(config["layers"][0]);
        REQUIRE_THROWS_WITH(
            GridDataSource(config),
            Catch::Matchers::ContainsSubstring("must resolve exactly once"));

        auto legacy = YAML::Load(R"yaml(
layers:
  - {name: duplicate, featureType: Duplicate, geometry: {type: line}}
  - {name: duplicate, featureType: Duplicate, geometry: {type: line}}
)yaml");
        REQUIRE_NOTHROW(GridDataSource(legacy));
    }
}

TEST_CASE("Grid building geometry follows the configured surface type", "[gridsource]")
{
    auto config = YAML::Load(R"yaml(
mapId: GridBuildingTest
layers:
  - name: buildings
    featureType: Building
    geometry:
      type: polygon
      density: 0.03
      sizeRange: [15, 50]
      aspectRatio: [1.2, 3.0]
)yaml");
    GridDataSource source(config);
    auto tile = makeTile(source.info(), "buildings");

    source.fill(tile);

    REQUIRE(tile->numRoots() > 0);
    auto const features = tile->toJson()["features"];
    REQUIRE_FALSE(features.empty());
    REQUIRE(features.front()["geometry"]["type"] == "Polygon");
}

TEST_CASE("Grid traffic is logically reproducible across sources and signed tile ids", "[gridsource][traffic]")
{
    const auto now = std::chrono::system_clock::time_point{500s};
    auto config = trafficConfig();
    config["layers"][1]["traffic"]["tileLevel"] = 15;
    GridDataSource firstSource(config, [&] { return now; });
    GridDataSource restartedSource(config, [&] { return now; });
    const auto tileId = TileId::fromWgs84(179.9, -80.0, 15);
    auto first = makeTile(firstSource.info(), "DevSrc-TrafficLayer", tileId);
    auto restarted = makeTile(restartedSource.info(), "DevSrc-TrafficLayer", tileId);

    firstSource.fill(first);
    restartedSource.fill(restarted);

    REQUIRE(first->toJson()["features"] == restarted->toJson()["features"]);
    REQUIRE(first->numRoots() > 0);
    REQUIRE(tileId.value() < 0);
}

TEST_CASE("Grid traffic metadata and locate expose the traffic layer", "[gridsource][traffic]")
{
    GridDataSource source(trafficConfig());
    const auto info = source.info();
    const auto layer = info.getLayer("DevSrc-TrafficLayer");
    REQUIRE(layer != nullptr);
    REQUIRE(layer->zoomLevels_ == std::vector<int>{13});
    REQUIRE(layer->layerSchema());
    REQUIRE(info.mapSchema_ == source.info().mapSchema_);
    REQUIRE(layer->schemaOwner() == info.getLayer("DevSrc-RoadLayer")->schemaOwner());
    REQUIRE(layer->layerSchema()->featureTypes() == std::vector<std::string>{"DevSrc-Traffic"});
    REQUIRE_FALSE(layer->layerSchema()->producesFeatureType("DevSrc-Road"));
    REQUIRE(layer->getTypeInfo("DevSrc-Road", false));
    REQUIRE_FALSE(layer->toJson().contains("featureTypes"));
    REQUIRE_FALSE(layer->toJson().contains("featureModelSchema"));

    const auto trafficType = info.mapSchema_->getTypeInfo("DevSrc-Traffic");
    REQUIRE(trafficType);
    REQUIRE(trafficType.compositions().front().parts().back().name() == "DevSrc-TrafficId");

    const auto tileId = TileId::fromWgs84(11.0, 48.0, 13).value();
    auto tile = makeTile(info, "DevSrc-TrafficLayer");
    REQUIRE_NOTHROW(tile->newFeatureId(
        "DevSrc-Road",
        {{"tileId", int64_t{tileId}}, {"DevSrc-RoadId", int64_t{1}}}));
    REQUIRE_THROWS(tile->newFeature(
        "DevSrc-Road",
        {{"tileId", int64_t{tileId}}, {"DevSrc-RoadId", int64_t{1}}}));
    CHECK(tile->numRoots() == 0);
    auto candidates = source.locate(LocateRequest{
        "GridTrafficTest",
        "DevSrc-Traffic",
        {{"tileId", int64_t{tileId}}, {"DevSrc-TrafficId", int64_t{1000}}}});
    REQUIRE(candidates.size() == 1);
    REQUIRE(candidates.front().tileKey_.layerId_ == "DevSrc-TrafficLayer");
    REQUIRE(candidates.front().tileKey_.partitionId_.value() == tileId);
}

TEST_CASE("Grid traffic snapshots are stable within an epoch", "[gridsource][traffic]")
{
    auto now = std::chrono::system_clock::time_point{100s};
    GridDataSource source(trafficConfig(), [&] { return now; });
    const auto info = source.info();

    auto first = makeTile(info, "DevSrc-TrafficLayer");
    auto second = makeTile(info, "DevSrc-TrafficLayer", first->tileId());
    source.fill(first);
    source.fill(second);

    REQUIRE_FALSE(first->error());
    REQUIRE(first->numRoots() > 0);
    REQUIRE(first->toJson()["features"] == second->toJson()["features"]);
    REQUIRE(first->timestamp() == std::chrono::system_clock::time_point{100s});
    REQUIRE(first->ttl() == 5s);
    REQUIRE_NOTHROW(first->validateSchema());

    const auto firstJson = first->toJson();
    const auto& feature = firstJson["features"].front();
    REQUIRE(feature["properties"]["trafficEpoch"] == 20);
    REQUIRE(feature["properties"]["relativeSpeedPercent"].get<int>() >= 0);
    REQUIRE(feature["properties"]["relativeSpeedPercent"].get<int>() <= 100);
    REQUIRE(feature["relations"].size() == 1);
    for (const auto& current : firstJson["features"]) {
        const auto average = current["properties"]["estimatedAverageSpeedKph"].get<int>();
        const auto freeFlow = current["properties"]["freeFlowSpeedKph"].get<int>();
        const auto relative = current["properties"]["relativeSpeedPercent"].get<int>();
        REQUIRE(average >= 0);
        REQUIRE(freeFlow > 0);
        REQUIRE(average <= freeFlow);
        REQUIRE(relative >= 0);
        REQUIRE(relative <= 100);
    }

    now = std::chrono::system_clock::time_point{105s};
    auto next = makeTile(info, "DevSrc-TrafficLayer", first->tileId());
    source.fill(next);
    REQUIRE(next->numRoots() == first->numRoots());
    REQUIRE(next->timestamp() == std::chrono::system_clock::time_point{105s});
    REQUIRE(next->toJson()["features"].front()["properties"]["trafficEpoch"] == 21);
    REQUIRE(next->toJson()["features"].front()["id"] == feature["id"]);
    REQUIRE(next->toJson()["features"].front()["geometry"] == feature["geometry"]);
}

TEST_CASE("Grid traffic generation is thread-safe and bounded below its minimum cadence", "[gridsource][traffic]")
{
    const auto now = std::chrono::system_clock::time_point{100s};
    GridDataSource source(trafficConfig(), [&] { return now; });
    const auto info = source.info();
    const auto tileId = TileId::fromWgs84(11.0, 48.0, 13);
    auto road = makeTile(info, "DevSrc-RoadLayer", tileId);
    auto traffic = makeTile(info, "DevSrc-TrafficLayer", tileId);
    const auto started = std::chrono::steady_clock::now();
    auto roadFill = std::async(std::launch::async, [&] { source.fill(road); });
    auto trafficFill = std::async(std::launch::async, [&] { source.fill(traffic); });
    roadFill.get();
    trafficFill.get();
    const auto elapsed = std::chrono::steady_clock::now() - started;

    REQUIRE_FALSE(road->error());
    REQUIRE_FALSE(traffic->error());
    REQUIRE(road->numRoots() == traffic->numRoots());
    REQUIRE(elapsed < 1s);

    std::vector<std::future<PartitionFeatureLayer::Ptr>> fanout;
    for (size_t index = 0; index < 8; ++index) {
        fanout.push_back(std::async(std::launch::async, [&source, &info, tileId] {
            auto tile = makeTile(info, "DevSrc-TrafficLayer", tileId);
            source.fill(tile);
            return tile;
        }));
    }
    for (auto& future : fanout) {
        auto tile = future.get();
        REQUIRE_FALSE(tile->error());
        REQUIRE(tile->timestamp() == std::chrono::system_clock::time_point{100s});
        REQUIRE(tile->numRoots() == traffic->numRoots());
    }
}

TEST_CASE("Grid traffic corrects a bucket crossed during sampling", "[gridsource][traffic]")
{
    size_t clockCall = 0;
    GridDataSource source(trafficConfig(), [&] {
        return clockCall++ == 0
            ? std::chrono::system_clock::time_point{104999ms}
            : std::chrono::system_clock::time_point{105000ms};
    });
    const auto info = source.info();
    auto tile = makeTile(info, "DevSrc-TrafficLayer");
    source.fill(tile);

    REQUIRE(tile->timestamp() == std::chrono::system_clock::time_point{105s});
    // Keep the JSON owner alive while iterating its feature array.
    const auto json = tile->toJson();
    for (const auto& feature : json["features"]) {
        REQUIRE(feature["properties"]["trafficEpoch"] == 21);
    }
}

TEST_CASE("Grid traffic rejects unsupported request levels without renewal", "[gridsource][traffic]")
{
    GridDataSource source(trafficConfig());
    const auto info = source.info();
    auto tile = makeTile(
        info,
        "DevSrc-TrafficLayer",
        TileId::fromWgs84(11.0, 48.0, 12));
    source.fill(tile);

    REQUIRE(tile->error());
    REQUIRE(tile->numRoots() == 0);
    REQUIRE(tile->ttl() == 0ms);
}

TEST_CASE("Grid advertises exactly the levels it can fill", "[gridsource][grid-bounds]")
{
    auto config = trafficConfig();
    for (auto shape : {"polygon", "mesh"})
        config["layers"].push_back(YAML::Load(
            std::string("{name: ") + shape + ", featureType: Building, geometry: {type: " + shape +
            "}}"));
    GridDataSource source(config);
    auto const info = source.info();
    auto const initialBytes = source.estimatedRetainedMemoryBytes();
    for (auto const& [name, layer] : info.layers_) {
        CAPTURE(name);
        const auto traffic = name == "DevSrc-TrafficLayer";
        const auto levels = traffic ? std::vector<int>{13} : std::vector<int>{13, 14, 15};
        REQUIRE(layer->zoomLevelsKnown_);
        REQUIRE(layer->zoomLevels_ == levels);
        REQUIRE(layer->toJson().at("zoomLevels").get<std::vector<int>>() == levels);
        // The adjacent level is a bounded regression input even on a broken implementation.
        auto tile = makeTile(info, name, TileId::fromWgs84(11.0, 48.0, 12));
        source.fill(tile);
        REQUIRE(tile->error().has_value());
        CHECK(tile->numRoots() == 0);
        CHECK(tile->ttl() == 0ms);
        CHECK(source.estimatedRetainedMemoryBytes() == initialBytes);
    }
    for (auto const& [name, layer] : info.layers_) {
        for (auto level : layer->zoomLevels_) {
            CAPTURE(name, level);
            auto tile = makeTile(info, name, TileId::fromWgs84(11.0, 48.0, level));
            source.fill(tile);
            REQUIRE_FALSE(tile->error());
            REQUIRE(tile->numRoots() > 0);
        }
    }
    for (int level = 0; level <= 15; ++level) {
        auto tile = TileId::fromWgs84(11.0, 48.0, level);
        LocateRequest req{
            info.mapId_,
            "DevSrc-Road",
            {{"tileId", int64_t{tile.value()}}, {"DevSrc-RoadId", int64_t{1000}}}};
        CHECK(source.locate(req).empty() == (level < 13));
    }
}

TEST_CASE(
    "Grid roads keep endpoint positions, IDs and ordered backlinks",
    "[gridsource][grid-bounds]")
{
    GridDataSource source(trafficConfig());
    auto const info = source.info();
    auto key = TileId::fromWgs84(11.0, 48.0, 15);
    auto roads = makeTile(info, "DevSrc-RoadLayer", key);
    auto points = makeTile(info, "DevSrc-IntersectionLayer", key);
    source.fill(roads);
    source.fill(points);
    REQUIRE(roads->numRoots() > 0);
    std::map<std::string, Point> positions;
    std::map<std::string, std::vector<std::string>> backlinks, expected;
    for (size_t i = 0; i < points->numRoots(); ++i) {
        auto point = points->at(i);
        auto id = point->id()->toString();
        REQUIRE(id.ends_with("." + std::to_string(100 + i)));
        positions[id] = point->firstGeometry().points_.at(0);
        point->forEachRelation(
            [&](auto const& link)
            {
                CHECK(link->name() == "connectedRoad");
                backlinks[id].push_back(link->target()->toString());
                return true;
            });
    }
    for (size_t i = 0; i < roads->numRoots(); ++i) {
        auto road = roads->at(i);
        auto id = road->id()->toString();
        REQUIRE(id.ends_with("." + std::to_string(1000 + i)));
        auto line = road->firstGeometry();
        REQUIRE(line.points_.size() == 2);
        REQUIRE(road->numRelations() == 2);
        for (uint32_t j = 0; j < 2; ++j) {
            auto endpoint = road->getRelation(j);
            CHECK(endpoint->name() == (j == 0 ? "startIntersection" : "endIntersection"));
            auto target = endpoint->target()->toString();
            REQUIRE(positions.contains(target));
            CHECK(std::abs(line.points_[j].x - positions.at(target).x) < 1e-8);
            CHECK(std::abs(line.points_[j].y - positions.at(target).y) < 1e-8);
            expected[target].push_back(id);
        }
    }
    CHECK(backlinks == expected);
}

TEST_CASE("Cancelled Grid output leaves the shared topology reusable", "[gridsource][grid-bounds]")
{
    auto config = trafficConfig();
    config["layers"][1]["traffic"]["tileLevel"] = 15;
    config["layers"].push_back(
        YAML::Load("{name: buildings, featureType: Building, geometry: {type: polygon}}"));
    const auto clock = []
    {
        return std::chrono::system_clock::time_point{100s};
    };
    GridDataSource source(config, clock), reference(config, clock);
    auto const info = source.info();
    auto key = TileId::fromWgs84(11.0, 48.0, 15);
    for (auto const& [name, layer] : info.layers_) {
        CAPTURE(name);
        auto partial = makeTile(info, name, key);
        REQUIRE_THROWS_AS(
            source.fill(partial, [&] { return partial->numRoots() >= 2; }),
            TileLoadCancelled);
        auto retry = makeTile(info, name, key);
        auto complete = makeTile(reference.info(), name, key);
        source.fill(retry);
        reference.fill(complete);
        REQUIRE(partial->numRoots() < complete->numRoots());
        REQUIRE(retry->toJson().at("features") == complete->toJson().at("features"));
    }
}
