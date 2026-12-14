#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "mapget/model/featurelayer-filter.h"
#include "mapget/model/mapschema.h"
#include "mapget/model/shapepoint.h"
#include "mapget/model/simfilexpressioncache.h"
#include "mapget/model/simfilutil.h"
#include "mapget/model/stream.h"
#include "mapget/service/locate.h"
#include "shape-point-lane-fixture.h"
#include "simfil/model/schema-pool.h"

using namespace mapget;

namespace
{

std::shared_ptr<LayerInfo> filterLayerInfo()
{
    return LayerInfo::fromJson(R"({
        "layerId": "FilterLayer",
        "type": "Features",
        "featureTypes": [
            {
                "name": "Road",
                "uniqueIdCompositions": [[
                    {"partId": "tileId", "description": "Tile.", "datatype": "U32"},
                    {"partId": "roadId", "description": "Road.", "datatype": "U64"}
                ]]
            }
        ]
    })"_json);
}

PartitionFeatureLayer::Ptr makeFilterSource()
{
    auto strings = std::make_shared<StringPool>("FilterPool");
    auto source = std::make_shared<PartitionFeatureLayer>(
        TileId::fromTileXY(1, 0, 1),
        strings->stringPoolId_,
        "FilterMap",
        filterLayerInfo(),
        strings);
    source->setInfo("Producer/custom", 7);

    auto road = source->newFeature("Road", {{"tileId", int64_t(1)}, {"roadId", int64_t(42)}});
    auto line = source->newGeometry(GeomType::Line, 2);
    line->setName("centerline");
    line->append(Point(11.0, 48.0, 0.0));
    line->append(Point(11.1, 48.1, 0.0));
    road->addGeometry(line);
    auto speedLimit = road->attributeLayers()->newLayer("rules")->newAttribute("speedLimit");
    speedLimit->addField("limit", source->newValue(int64_t(80)));
    return source;
}

PartitionFeatureLayer::Ptr makePointGroupSource(TileId tileId, int64_t roadId, Point point)
{
    auto strings = std::make_shared<StringPool>("FilterPool");
    auto source = std::make_shared<PartitionFeatureLayer>(
        tileId,
        strings->stringPoolId_,
        "FilterMap",
        filterLayerInfo(),
        strings);
    auto road = source->newFeature(
        "Road",
        {
            {"tileId", static_cast<int64_t>(tileId.value())},
            {"roadId", roadId},
        });
    auto geometry = source->newGeometry(GeomType::Points, 1);
    geometry->setName("merge");
    geometry->append(point);
    road->addGeometry(geometry);
    return source;
}

PartitionFeatureLayer::Ptr makeTransitionFilterSource()
{
    auto strings = std::make_shared<StringPool>("FilterPool");
    auto source = std::make_shared<PartitionFeatureLayer>(
        TileId::fromTileXY(1, 0, 1),
        strings->stringPoolId_,
        "FilterMap",
        filterLayerInfo(),
        strings);
    auto newRoad = [&](int64_t id, std::vector<Point> const& points)
    {
        auto road = source->newFeature("Road", {{"tileId", int64_t{1}}, {"roadId", id}});
        auto geometry = source->newGeometry(GeomType::Line, points.size());
        for (auto const& point : points) {
            geometry->append(point);
        }
        road->addGeometry(geometry);
        return road;
    };
    auto from = newRoad(1, {{11.0, 48.0, 0.0}, {11.001, 48.0, 0.0}});
    auto to = newRoad(2, {{11.001, 48.0, 0.0}, {11.001, 48.001, 0.0}});
    auto host = source->newFeature("Road", {{"tileId", int64_t{1}}, {"roadId", int64_t{3}}});
    auto pivot = source->newGeometry(GeomType::Points, 1);
    pivot->append({11.001, 48.0, 0.0});
    host->addGeometry(pivot);
    host->attributeLayers()
        ->newLayer("rules")
        ->newAttribute("turn")
        ->validity()
        ->newFeatureTransition(from, ValidityData::End, to, ValidityData::Start, 7);
    return source;
}

PartitionFeatureLayer::Ptr makeAttrPointFilterSource()
{
    auto strings = std::make_shared<StringPool>("FilterPool");
    auto source = std::make_shared<PartitionFeatureLayer>(
        TileId::fromTileXY(1, 0, 1),
        strings->stringPoolId_,
        "FilterMap",
        filterLayerInfo(),
        strings);
    auto road = source->newFeature("Road", {{"tileId", int64_t{1}}, {"roadId", int64_t{4}}});
    auto geometry = road->geom()->newGeometry(GeomType::Line, 3, true);
    geometry->append({11.0, 48.0, 0.0});
    geometry->append({11.5, 48.0, 0.0});
    geometry->append({12.0, 48.0, 0.0});
    auto sequence = source->newAttrPointSequence(road, geometry);
    sequence->appendAttrPoint(1, {11.25, 48.0, 0.0});
    sequence->appendAttrPoint(3, {11.75, 48.0, 0.0});
    road->attributeLayers()
        ->newLayer("rules")
        ->newAttribute("access")
        ->validity()
        ->newAttrPointIndexRange(sequence, 1, 3, Validity::Positive);
    return source;
}

PartitionFeatureLayer::Ptr makeRelationSource()
{
    auto strings = std::make_shared<StringPool>("FilterPool");
    auto source = std::make_shared<PartitionFeatureLayer>(
        TileId::fromTileXY(1, 0, 1),
        strings->stringPoolId_,
        "FilterMap",
        filterLayerInfo(),
        strings);
    auto first = source->newFeature("Road", {{"tileId", int64_t{1}}, {"roadId", int64_t{1}}});
    auto second = source->newFeature("Road", {{"tileId", int64_t{1}}, {"roadId", int64_t{2}}});
    for (auto& [feature, longitude] : std::array<std::pair<model_ptr<Feature>, double>, 2>{
             std::pair{first, 11.0},
             std::pair{second, 11.1}})
    {
        auto geometry = source->newGeometry(GeomType::Points, 1);
        geometry->setName("relation");
        geometry->append(Point{longitude, 48.0, 0.0});
        feature->addGeometry(geometry);
    }
    first->addRelation("connected", second->id());
    second->addRelation("connected", first->id());
    return source;
}

}  // namespace

TEST_CASE(
    "Portable selector scans stop cooperatively when cancelled",
    "[feature-layer-filter][selector][cancellation]")
{
    auto source = makeFilterSource();
    size_t cancellationChecks = 0;
    auto selected = source->find(
        FeatureLayerSelector{
            .typeId_ = "Road",
            .featureFilter_ = "roadId == 42",
        },
        [&] { return ++cancellationChecks == 3; });

    REQUIRE(selected.has_value());
    REQUIRE(selected->empty());
    REQUIRE(cancellationChecks == 3);
}

TEST_CASE(
    "Portable selectors share tile setup and resolve computed feature IDs",
    "[feature-layer-filter][selector]")
{
    auto source = makeRelationSource();
    auto const firstId = source->at(0)->id()->toString();
    auto selectors = std::array{
        FeatureLayerSelector{.canonicalFeatureId_ = firstId},
        FeatureLayerSelector{
            .typeId_ = "Road",
            .featureFilter_ = "roadId == selectedRoadId",
            .bindings_ = {{"selectedRoadId", int64_t{2}}},
        },
        FeatureLayerSelector{
            .typeId_ = "Road",
            .featureIdExpression_ =
                "select(($features.*{typeId == selectedType}.id), selectedIndex)",
            .bindings_ =
                {
                    {"selectedType", std::string{"Road"}},
                    {"selectedIndex", int64_t{1}},
                },
        },
    };

    auto selected = source->find(selectors);

    REQUIRE(selected.has_value());
    REQUIRE(selected->size() == selectors.size());
    REQUIRE((*selected)[0].size() == 1);
    REQUIRE((*selected)[0].front()->id()->toString() == firstId);
    REQUIRE((*selected)[1].size() == 1);
    REQUIRE((*selected)[1].front()->id()->toString() == source->at(1)->id()->toString());
    REQUIRE((*selected)[2].size() == 1);
    REQUIRE((*selected)[2].front()->id()->toString() == source->at(1)->id()->toString());
}

TEST_CASE(
    "Portable selector compilation distinguishes typed bindings",
    "[feature-layer-filter][selector][expression-cache]")
{
    auto source = makeRelationSource();
    auto selectors = std::array{
        FeatureLayerSelector{
            .typeId_ = "Road",
            .featureFilter_ = "roadId == selectedRoadId",
            .bindings_ = {{"selectedRoadId", int64_t{1}}},
        },
        FeatureLayerSelector{
            .typeId_ = "Road",
            .featureFilter_ = "roadId == selectedRoadId",
            .bindings_ = {{"selectedRoadId", int64_t{2}}},
        },
    };
    SimfilExpressionCache cache;

    auto selected = source->find(selectors, {}, &cache);

    REQUIRE(selected);
    REQUIRE((*selected)[0].size() == 1);
    REQUIRE((*selected)[1].size() == 1);
    CHECK((*selected)[0].front()->id()->toString().ends_with(".1"));
    CHECK((*selected)[1].front()->id()->toString().ends_with(".2"));
    auto const statistics = cache.statistics();
    CHECK(statistics.entries == 2);
    CHECK(statistics.compiles == 2);
}

TEST_CASE(
    "SIMFIL expression cache retains deterministic compilation failures",
    "[feature-layer-filter][expression-cache]")
{
    auto strings = std::make_shared<StringPool>("FilterPool");
    auto environment = makeEnvironment(strings);
    SimfilExpressionCache cache;
    size_t compileCalls = 0;
    auto compile = [&]() -> tl::expected<simfil::ASTPtr, simfil::Error>
    {
        ++compileCalls;
        return simfil::compile(*environment, "(", false);
    };

    simfil::CompileOptions options{.any = false};
    auto first = cache.getOrCompile("(", options, nullptr, {}, compile);
    auto second = cache.getOrCompile("(", options, nullptr, {}, compile);

    REQUIRE_FALSE(first);
    REQUIRE_FALSE(second);
    CHECK(first.error() == second.error());
    CHECK(compileCalls == 1);
    auto const statistics = cache.statistics();
    CHECK(statistics.entries == 1);
    CHECK(statistics.hits == 1);
    CHECK(statistics.misses == 1);
    CHECK(statistics.compiles == 1);
    CHECK(statistics.failedCompiles == 1);
}

TEST_CASE(
    "SIMFIL expression cache distinguishes canonical roots without a layer identity",
    "[feature-layer-filter][expression-cache][schema2]")
{
    for (std::string_view kind : {"anonymous", "named", "mapget"}) {
        CAPTURE(kind);
        bool verified = kind == "mapget";
        std::array<std::shared_ptr<simfil::SchemaPool>, 2> owners;
        std::array<simfil::SchemaType, 2> roots;
        for (size_t i = 0; i < owners.size(); ++i) {
            if (verified)
                owners[i] = std::make_shared<MapSchema>();
            else
                owners[i] = std::make_shared<simfil::SchemaPool>();
            auto root = owners[i]->newObjectType();
            auto symbol = owners[i]->newEnumType();
            symbol.addSymbol("MATCH");
            root.addField(i == 0 ? "first" : "second", symbol);
            if (verified)
                std::static_pointer_cast<MapSchema>(owners[i])->finalize();
            else if (kind == "named")
                owners[i]->finalize(i == 0 ? "cache-first" : "cache-second");
            else
                owners[i]->finalize();
            roots[i] = root;
        }
        REQUIRE(roots[0].id() == roots[1].id());
        CHECK(roots[0].pool() != roots[1].pool());

        auto strings = std::make_shared<StringPool>("RootOnlyExpressionCache");
        auto environment = makeEnvironment(strings);
        SimfilExpressionCache cache;
        size_t compileCalls = 0;
        std::array<simfil::SharedAST, 2> first;
        for (int pass = 0; pass < 2; ++pass) {
            for (size_t i = 0; i < roots.size(); ++i) {
                auto options = simfil::CompileOptions{
                    .any = false,
                    .rewriteMode = simfil::RewriteMode::Schema,
                    .rootSchema = roots[i]};
                environment->setSchema(roots[i]);
                auto result = cache.getOrCompile(
                    "MATCH",
                    options,
                    nullptr,
                    {},
                    [&]
                    {
                        ++compileCalls;
                        return simfil::compile(*environment, "MATCH", options);
                    });
                REQUIRE(result);
                CHECK(
                    (*result)->expr().toString().find(i == 0 ? "first" : "second") !=
                    std::string::npos);
                if (pass == 0)
                    first[i] = *result;
                else if (verified)
                    CHECK(*result == first[i]);
                else
                    CHECK(*result != first[i]);
            }
        }
        CHECK(first[0] != first[1]);
        CHECK(compileCalls == (verified ? 2 : 4));
        CHECK(cache.statistics().entries == (verified ? 2 : 0));
        CHECK(cache.statistics().hits == (verified ? 2 : 0));
    }
}

TEST_CASE("Filter activity uses bound constant predicates conservatively", "[feature-layer-filter][filter-activity]")
{
    FeatureLayerFilterRequest request;
    request.bindings_ = {{"enabled", false}};
    for (auto const& expression : {"any(enabled)", "not enabled", "roadId == 42", "(", "trace(false, -1, 'gate')"}) {
        FeatureLayerFilterChannel channel;
        channel.channelId_ = std::to_string(request.channels_.size());
        channel.featureFilter_ = expression;
        channel.rewrite_ = false;
        request.channels_.push_back(std::move(channel));
    }
    CHECK(request.activeChannels() == std::vector<bool>{false, true, true, true, true});
    request.bindings_["enabled"] = true;
    CHECK(request.activeChannels() == std::vector<bool>{true, false, true, true, true});

    FeatureLayerFilterChannel relation;
    relation.scope_ = FeatureLayerFilterScope::Relation;
    relation.rewrite_ = false;
    relation.entryFilter_ = "not enabled";
    request.channels_ = {relation};
    CHECK(request.activeChannels() == std::vector<bool>{false});
    request.channels_.front().featureFilter_ = "trace(roadId == 42, -1, 'host')";
    CHECK(request.activeChannels() == std::vector<bool>{true});
}

TEST_CASE("Inactive filter channels retain identity and empty output", "[feature-layer-filter][filter-activity]")
{
    FeatureLayerFilterRequest request;
    request.bindings_ = {{"enabled", false}};
    request.channels_ = {
        FeatureLayerFilterChannel{.channelId_ = "off", .featureFilter_ = "any(enabled)",
            .scope_ = FeatureLayerFilterScope::Feature, .rewrite_ = false},
        FeatureLayerFilterChannel{.channelId_ = "on", .scope_ = FeatureLayerFilterScope::Feature,
            .rewrite_ = false, .featureFields_ = {"roadId"}},
    };
    auto source = makeFilterSource();
    auto result = request.filter(*source);
    REQUIRE(result);
    REQUIRE((*result)->size() == 2);
    CHECK((*result)->at(0)->featureEntryCount() == 0);
    CHECK((*result)->at(1)->featureEntryCount() == 1);
    request.bindings_["enabled"] = true;
    auto enabled = request.filter(*source);
    REQUIRE(enabled);
    CHECK((*enabled)->at(0)->featureEntryCount() == 1);
    CHECK((*enabled)->at(1)->toJson() == (*result)->at(1)->toJson());
}

TEST_CASE("Inactive filter gates preserve predicate and relation-pattern errors", "[feature-layer-filter][filter-activity]")
{
    auto source = makeRelationSource();
    FeatureLayerFilterRequest request;
    request.channels_ = {
        FeatureLayerFilterChannel{.channelId_ = "empty-predicate", .featureFilter_ = "",
            .entryFilter_ = "false", .scope_ = FeatureLayerFilterScope::Feature, .rewrite_ = false},
    };
    CHECK(request.activeChannels() == std::vector<bool>{true});
    auto result = request.filterSource(*source, true);
    REQUIRE(result);
    CHECK_FALSE(result->issues_.empty());

    request.channels_ = {
        FeatureLayerFilterChannel{.channelId_ = "bad-pattern", .featureFilter_ = "false",
            .scope_ = FeatureLayerFilterScope::Relation, .rewrite_ = false,
            .relation_ = FeatureLayerStoredRelationOptions{.relationNamePattern_ = "["}},
    };
    CHECK(request.activeChannels() == std::vector<bool>{false});
    auto relationResult = request.filterSource(*source, true);
    REQUIRE(relationResult);
    CHECK(relationResult->relationDescriptors_.empty());
    CHECK(relationResult->issues_.size() == 1);
}

TEST_CASE(
    "Error subsets retain channel definitions without evaluating partial source features",
    "[feature-layer-filter][failure]")
{
    auto source = makeRelationSource();
    source->setError("Datasource conversion failed after creating partial features");
    source->setErrorCode(503);
    source->setTtl(std::chrono::seconds{5});
    source->setLegalInfo("Datasource attribution");
    source->addWarning("Datasource warning");
    source->setGlbAttachmentName("partial-conversion.glb");

    FeatureLayerFilterRequest request{
        .filterId_ = "failed-source",
        .generation_ = 7,
        .channels_ =
            {
                FeatureLayerFilterChannel{
                    .channelId_ = "features",
                    .featureFields_ = {"typeId"},
                    .geometryName_ = "centerline",
                },
                FeatureLayerFilterChannel{
                    .channelId_ = "attributes",
                    .scope_ = FeatureLayerFilterScope::Attribute,
                    .entryFields_ = {"$name"},
                },
                FeatureLayerFilterChannel{
                    .channelId_ = "relations",
                    .scope_ = FeatureLayerFilterScope::Relation,
                    .entryFields_ = {"$target.typeId"},
                    .relation_ = FeatureLayerStoredRelationOptions{},
                },
                FeatureLayerFilterChannel{
                    .channelId_ = "groups",
                    .entryFields_ = {"count($features.*)"},
                    .geometryTypes_ = uint32_t{1} << static_cast<uint8_t>(GeomType::Points),
                    .group_ =
                        FeatureLayerPointGridGroup{
                            .origin_ = {0, 0, 0},
                            .cellSize_ = {1, 1, 1},
                        },
                },
            },
    };

    auto result = request.filterSource(*source, true);
    REQUIRE(result);
    REQUIRE(result->layer_);
    auto const& output = *result->layer_;
    CHECK(output.error() == source->error());
    CHECK(output.errorCode() == source->errorCode());
    CHECK(output.timestamp() == source->timestamp());
    CHECK(output.ttl() == source->ttl());
    CHECK(output.legalInfo() == source->legalInfo());
    CHECK(output.warnings() == source->warnings());
    CHECK_FALSE(output.glbAttachmentName());
    CHECK(output.localSourceFeatureCount() == source->size());
    CHECK(result->relationDescriptors_.empty());
    CHECK(result->pointGroupMembers_.empty());
    REQUIRE(output.size() == request.channels_.size());
    auto const scopes = std::array{Scope::Feature, Scope::Attribute, Scope::Relation, Scope::Group};
    for (size_t index = 0; index < request.channels_.size(); ++index) {
        auto channel = output.at(index);
        auto const& definition = request.channels_[index];
        CHECK(channel->channelId() == definition.channelId_);
        CHECK(channel->scope() == scopes[index]);
        CHECK(channel->featureFields() == definition.featureFields_);
        CHECK(channel->entryFields() == definition.entryFields_);
        CHECK(channel->geometryTypes() == definition.geometryTypes_);
        CHECK(channel->geometryName() == definition.geometryName_);
        CHECK(channel->entryCount() == 0);
    }

    // A failed halo contributes diagnostics and lifetime, but never partially
    // converted features or relation targets to another output's finalization.
    auto halo = request.filterSource(*source, false);
    REQUIRE(halo);
    CHECK_FALSE(halo->layer_);
    CHECK(halo->relationDescriptors_.empty());
    CHECK(halo->pointGroupMembers_.empty());
}

TEST_CASE(
    "SIMFIL expression cache compiles a concurrent first use once",
    "[feature-layer-filter][expression-cache]")
{
    auto strings = std::make_shared<StringPool>("FilterPool");
    auto environment = makeEnvironment(strings);
    SimfilExpressionCache cache;
    std::atomic_size_t compileCalls = 0;
    std::promise<void> start;
    auto ready = start.get_future().share();
    auto compile = [&]() -> tl::expected<simfil::ASTPtr, simfil::Error>
    {
        ++compileCalls;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return simfil::compile(*environment, "true", false);
    };

    std::array<std::future<tl::expected<simfil::SharedAST, simfil::Error>>, 8> workers;
    for (auto& worker : workers) {
        worker = std::async(
            std::launch::async,
            [&]
            {
                ready.wait();
                return cache.getOrCompile(
                    "true",
                    simfil::CompileOptions{.any = false},
                    nullptr,
                    {},
                    compile);
            });
    }
    start.set_value();

    simfil::SharedAST shared;
    for (auto& worker : workers) {
        auto result = worker.get();
        REQUIRE(result);
        if (!shared) {
            shared = *result;
        }
        else {
            CHECK(result->get() == shared.get());
        }
    }
    CHECK(compileCalls == 1);
    auto const statistics = cache.statistics();
    CHECK(statistics.entries == 1);
    CHECK(statistics.compiles == 1);
    CHECK(statistics.hits == workers.size() - 1);
}

TEST_CASE(
    "Feature-ID expression locate candidates roundtrip and resolve",
    "[feature-layer-filter][selector][locate]")
{
    auto source = makeRelationSource();
    auto candidate = LocateCandidate::fromFeatureIdExpression(
        source->id(),
        "Road",
        "select(($features.*{typeId == selectedType}.id), selectedIndex)",
        {
            {"selectedType", std::string{"Road"}},
            {"selectedIndex", int64_t{1}},
        });

    auto serialized = candidate.serialize();
    LocateCandidate roundtripped(serialized);
    auto selected = resolveLocateCandidate(roundtripped, *source);

    REQUIRE(
        serialized.at("selector").at("featureIdExpression") ==
        "select(($features.*{typeId == selectedType}.id), selectedIndex)");
    REQUIRE_FALSE(serialized.at("selector").contains("featureFilter"));
    REQUIRE(roundtripped.serialize() == serialized);
    REQUIRE(selected.has_value());
    REQUIRE(selected->size() == 1);
    REQUIRE(selected->front()->id()->toString() == source->at(1)->id()->toString());
}

TEST_CASE(
    "Lane curvature point projections round-trip with their provider, ordinals and a missing slope",
    "[feature-layer-filter][shapepoint][point-wire-golden]")
{
    auto lane = test::shapePointLane();
    auto request = test::shapePointLaneRequest();
    auto filtered = request.filter(*lane);
    REQUIRE(filtered);
    auto subset = *filtered;
    auto channel = subset->at(0);
    INFO(channel->toJson().dump());
    INFO(subset->toJson()["issues"].dump());
    REQUIRE(channel->entryCount() == 1);
    auto row = channel->shapePointEntryAt(0);
    CHECK(row->featureId()->toString() == "Lane.545555028.2");
    CHECK(row->geometryOrdinal() == 1);
    CHECK(row->pointIndex() == 1);
    CHECK(row->hostValues()->toJson() == R"([[2]])"_json);
    CHECK(row->values()->toJson() == R"([[-0.15296],[null]])"_json);
    CHECK(row->valueErrors().empty());
    REQUIRE(subset->localSourceDependency());
    CHECK(subset->localSourceDependency()->sourceId_ == lane->sourceId());
    CHECK(subset->localSourceDependency()->sourceTileKey_ == lane->id());
    CHECK(subset->localSourceFeatureCount() == lane->size());

    auto sourcePoint = lane->at(0)->shapePoints(row->geometryOrdinal()).at(row->pointIndex());
    REQUIRE(sourcePoint);
    CHECK(row->position() == sourcePoint->position());
    std::stringstream bytes;
    REQUIRE(subset->write(bytes));
    auto data = bytes.str();
    auto decoded = std::make_shared<PartitionSubsetLayer>(
        std::vector<uint8_t>(data.begin(), data.end()),
        [&](auto const&, auto const&) { return lane->layerInfo(); },
        [&](auto const&) { return lane->strings(); });
    REQUIRE(decoded->at(0)->shapePointEntryCount() == 1);
    CHECK(decoded->at(0)->shapePointEntryAt(0)->toJson() == row->toJson());
    CHECK(decoded->dependencies() == subset->dependencies());
}

TEST_CASE(
    "Adding unprojected source attributes does not grow the shape-point subset payload",
    "[feature-layer-filter][shapepoint][point-wire-golden]")
{
    FeatureLayerFilterRequest request{
        .channels_ = {{
            .channelId_ = "vertices",
            .scope_ = FeatureLayerFilterScope::ShapePoint,
            .entryFields_ = {"$pointIndex"},
        }},
    };
    auto serialize = [&](PartitionFeatureLayer const& source)
    {
        auto result = request.filter(source);
        REQUIRE(result);
        REQUIRE((*result)->at(0)->shapePointEntryCount() == 2);
        std::ostringstream bytes;
        REQUIRE((*result)->write(bytes));
        return bytes.str().size();
    };
    auto simple = makeFilterSource();
    auto detailed = makeFilterSource();
    auto layer = detailed->at(0)->attributeLayers()->newLayer("other");
    for (unsigned i = 0; i < 256; ++i) {
        auto occurrence = layer->newAttribute("additional-" + std::to_string(i));
        occurrence->addField("details", detailed->newValue(std::string(256, 'x')));
    }
    CHECK(serialize(*detailed) == serialize(*simple));
}

TEST_CASE(
    "Shape-point filtering retains original geometry and visible vertex ordinals",
    "[feature-layer-filter][shapepoint]")
{
    auto source = makeFilterSource();
    auto road = source->at(0);
    auto base = source->newGeometry(GeomType::Line, 4);
    base->append({11.0, 48.0, 20.});
    base->append({11.1, 48.1, 30.});
    // Coincident visible vertices must retain separate source indices.
    base->append({11.2, 48.2, 40.});
    base->append({11.2, 48.2, 40.});
    auto adas = source->newGeometryView(GeomType::Line, 2, 2, base);
    adas->setName("ADAS");
    road->addGeometry(adas);

    FeatureLayerFilterChannel definition{
        .channelId_ = "markers",
        .featureFilter_ = "roadId == expectedRoad",
        .entryFilter_ = "$pointIndex == keep",
        .scope_ = FeatureLayerFilterScope::ShapePoint,
        .featureTypes_ = {"Road"},
        .featureFields_ = {"roadId"},
        .entryFields_ = {"$pointIndex", "$feature.typeId", "unregisteredPointFunction()"},
        .geometryTypes_ = 1U << static_cast<unsigned>(GeomType::Line),
        .geometryName_ = "ADAS",
    };
    FeatureLayerFilterRequest request{
        .channels_ = {definition},
        .bindings_ = {{"keep", int64_t{1}}, {"expectedRoad", int64_t{42}}},
    };
    auto filtered = request.filter(*source);
    REQUIRE(filtered);
    auto output = (*filtered)->at(0);
    REQUIRE(output->scope() == Scope::ShapePoint);
    REQUIRE(output->entryCount() == 1);
    auto first = output->shapePointEntryAt(0);
    REQUIRE(first);
    CHECK(first->geometryOrdinal() == 1);
    CHECK(first->pointIndex() == 1);
    CHECK(first->position() == adas->pointAt(1));
    auto json = first->toJson();
    CHECK(json["hostValues"] == nlohmann::json::array({{42}}));
    CHECK(json["values"] == nlohmann::json::array({{1}, {"Road"}, nlohmann::json::array()}));
    REQUIRE(first->valueErrors().size() == 1);
    CHECK(first->valueErrors()[0].expressionIndex_ == 2);
    CHECK(first->valueErrors()[0].stage_ == "compilation");

    request.channels_[0].entryFilter_.reset();
    request.channels_[0].geometryName_.reset();
    request.channels_[0].entryFields_.clear();
    auto wildcard = request.filter(*source);
    REQUIRE(wildcard);
    auto all = (*wildcard)->at(0);
    REQUIRE(all->entryCount() == 4);
    CHECK(all->shapePointEntryAt(1)->geometryOrdinal() == 0);
    CHECK(all->shapePointEntryAt(2)->geometryOrdinal() == 1);
    CHECK(all->shapePointEntryAt(2)->pointIndex() == 0);
    CHECK(all->shapePointEntryAt(2)->position() == all->shapePointEntryAt(3)->position());
    CHECK(
        all->shapePointEntryAt(1)->hostValues()->addr() ==
        all->shapePointEntryAt(3)->hostValues()->addr());
}

TEST_CASE(
    "A shape-point predicate that fails compilation reports once per root schema",
    "[feature-layer-filter][shapepoint]")
{
    auto source = makeFilterSource();
    auto other = source->newFeature("Road", {{"tileId", int64_t{1}}, {"roadId", int64_t{43}}});
    auto geometry = other->geom()->newGeometry(GeomType::Points, 1, true);
    geometry->append({11., 48., 0.});
    FeatureLayerFilterRequest request{
        .channels_ =
            {{.channelId_ = "broken",
              .entryFilter_ = "unknownPointFunction()",
              .scope_ = FeatureLayerFilterScope::ShapePoint},
             {.channelId_ = "vertices", .scope_ = FeatureLayerFilterScope::ShapePoint}},
    };
    auto result = request.filter(*source);
    REQUIRE(result);
    CHECK((*result)->at(0)->shapePointEntryCount() == 0);
    CHECK((*result)->at(1)->shapePointEntryCount() == 3);
    auto const& issues = (*result)->issues();
    REQUIRE(issues.size() == 1);
    CHECK(issues.front().scope_ == Scope::ShapePoint);
    CHECK(issues.front().occurrenceCount_ == 1);
}

TEST_CASE(
    "Shape-point wildcard skips bounds and visits polygon buffers without synthesizing closure",
    "[feature-layer-filter][shapepoint]")
{
    auto source = makeFilterSource();
    auto geometry = source->at(0)->geom();
    auto bounds = geometry->newGeometry(GeomType::AABB, 2);
    bounds->setAabb({11., 48., 0.}, {0.1, 0.1, 20.});
    auto gltf = geometry->newGeometry(GeomType::GltfNodeIndex, 1);
    gltf->setGltfNodeIndex(7);
    auto polygon = geometry->newGeometry(GeomType::Polygon, 3);
    polygon->append({11., 48., 0.});
    polygon->append({11.1, 48., 0.});
    polygon->append({11., 48.1, 0.});

    FeatureLayerFilterRequest request{
        .channels_ = {{.channelId_ = "vertices", .scope_ = FeatureLayerFilterScope::ShapePoint}},
    };
    auto result = request.filter(*source);
    REQUIRE(result);
    auto channel = (*result)->at(0);
    REQUIRE(channel->shapePointEntryCount() == 5);
    for (uint32_t i = 0; i < 3; ++i) {
        auto row = channel->shapePointEntryAt(2 + i);
        CHECK(row->sourceGeometryType() == GeomType::Polygon);
        CHECK(row->geometryOrdinal() == 3);
        CHECK(row->pointIndex() == i);
        CHECK(row->position() == polygon->pointAt(i));
    }
}

TEST_CASE(
    "Shape-point cancellation can stop inside one large source geometry",
    "[feature-layer-filter][shapepoint][cancellation]")
{
    auto source = makeFilterSource();
    auto line = source->at(0)->geom()->newGeometry(GeomType::Line, 4096, true);
    line->setName("dense");
    for (uint32_t i = 0; i < 4096; ++i)
        line->append({11.0 + i * 0.000001, 48., 0.});
    FeatureLayerFilterRequest request{
        .channels_ = {{
            .channelId_ = "vertices",
            .scope_ = FeatureLayerFilterScope::ShapePoint,
            .geometryName_ = "dense",
        }},
    };
    size_t polls = 0;
    auto result = request.filterSource(*source, true, {}, [&polls] { return ++polls >= 2; });
    REQUIRE(result);
    auto count = result->layer_->at(0)->shapePointEntryCount();
    CHECK(polls >= 2);
    CHECK(count > 0);
    CHECK(count < line->numPoints());
}

TEST_CASE(
    "Attribute filtering links each appended marker to its actual measurement record",
    "[feature-layer-filter][shapepoint][point-marker]")
{
    auto source = test::shapePointLane(false, "adas-measurement-point");
    FeatureLayerFilterRequest request{
        .channels_ = {{
            .channelId_ = "anchors",
            .entryFilter_ = "$name == 'CURVATURE' and $validityIndex == 1",
            .scope_ = FeatureLayerFilterScope::Attribute,
            .entryFields_ =
                {"$samples.curvature.*.value",
                 "$samples.curvature.*.contributors.*.recordIndex",
                 "$samples.curvature.*.contributors.*.raw",
                 "$validityCount",
                 "($validityIndex)",
                 "$name"},
        }}};
    auto result = request.filter(*source);
    REQUIRE(result);
    auto channel = (*result)->at(0);
    INFO(channel->toJson().dump());
    REQUIRE(channel->attributeValidityEntryCount() == 1);
    channel->forEachAttributeValidityEntry(
        [&](auto const& entry)
        {
            CHECK(entry->validityIndex() == 1);
            CHECK(entry->validityCount() == 2);
            CHECK(entry->valueErrors().empty());
            CHECK(
                entry->values()->toJson() == R"([[-0.15296],[0],[7],[2],[1],["CURVATURE"]])"_json);
            REQUIRE(entry->geometry()->numGeometries() == 1);
            entry->geometry()->forEachGeometry(
                [&](auto const& geometry)
                {
                    CHECK(geometry->geomType() == GeomType::Points);
                    CHECK(geometry->pointAt(0) == source->at(0)->shapePoints(1).at(1)->position());
                    return true;
                });
            return true;
        });
}

TEST_CASE(
    "An ambiguous marker geometry remains a local attribute issue",
    "[feature-layer-filter][shapepoint][point-marker]")
{
    auto source = test::shapePointLane(false, "adas-measurement-point", "ADAS");
    FeatureLayerFilterRequest request{
        .channels_ =
            {{.channelId_ = "anchors", .scope_ = FeatureLayerFilterScope::Attribute},
             {.channelId_ = "vertices", .scope_ = FeatureLayerFilterScope::ShapePoint}},
    };
    auto result = request.filter(*source);
    REQUIRE(result);
    CHECK((*result)->at(0)->attributeValidityEntryCount() == 0);
    CHECK((*result)->at(1)->shapePointEntryCount() == 4);
    auto const& issues = (*result)->issues();
    REQUIRE(issues.size() == 1);
    CHECK(issues.front().scope_ == Scope::Attribute);
    CHECK(issues.front().message_.find("CURVATURE") != std::string::npos);

    // A target selector can encounter the same virtual validity through the
    // public feature. Both its predicate and its ID expression report that
    // model error while the selector is still responsible for the result.
    std::string expression = "properties.layer.LaneAdasLayerWithGeo.CURVATURE.validity";
    for (auto const& selector :
         {FeatureLayerSelector{.typeId_ = "Lane", .featureFilter_ = expression},
          FeatureLayerSelector{.typeId_ = "Lane", .featureIdExpression_ = expression}})
    {
        auto selected = source->find(selector);
        REQUIRE_FALSE(selected);
        CHECK(selected.error().message.find("multiple geometries") != std::string::npos);
    }
}

TEST_CASE(
    "Named projections and structural occurrence copies preserve equal physical measurements",
    "[feature-layer-filter][shapepoint][point-samples][projection]")
{
    auto source = test::shapePointLane(true);
    auto request = test::shapePointLaneRequest();
    auto& fields = request.channels_.front().entryFields_;
    fields.emplace_back("$attributes.LaneAdasLayerWithGeo.CURVATURE.*");
    fields.emplace_back("$pointIndex");
    auto result = request.filter(*source);
    REQUIRE(result);
    auto row = (*result)->at(0)->shapePointEntryAt(0);
    REQUIRE(row);
    INFO(row->toJson().dump());
    REQUIRE(row->valueErrors().empty());
    auto slots = row->values()->toJson();
    REQUIRE(slots.at(0).size() == 2);
    CHECK(slots.at(0).at(0).get<double>() == Catch::Approx(-0.15296));
    CHECK(slots.at(0).at(1) == slots.at(0).at(0));
    CHECK(slots.at(1) == R"([null])"_json);
    CHECK(slots.at(2).at(0).at("curvature") == slots.at(0));
    CHECK(slots.at(3) == R"([1])"_json);
}

TEST_CASE(
    "Shape-point expansion has an explicit scope and disallows conflicting operators",
    "[feature-layer-filter][shapepoint]")
{
    FeatureLayerFilterChannel channel{
        .channelId_ = "markers",
        .scope_ = FeatureLayerFilterScope::ShapePoint};
    REQUIRE(channel.validateScopeOptions());
    SECTION("Search normalization")
    {
        channel.rewrite_ = true;
    }
    SECTION("Point grid")
    {
        channel.group_.emplace();
    }
    SECTION("Relations")
    {
        channel.relation_.emplace();
    }
    SECTION("Point cloud sampling, even exact")
    {
        channel.pointCloudMaxPoints_ = 0;
    }
    CHECK_FALSE(channel.validateScopeOptions());
}

TEST_CASE(
    "Feature-layer filter emits ordered feature and attribute channels",
    "[feature-layer-filter]")
{
    auto source = makeFilterSource();
    auto const sourceStringHighWatermark = source->strings()->highest();
    auto request = FeatureLayerFilterRequest{
        .filterId_ = "style:roads",
        .generation_ = 9,
        .channels_ =
            {
                FeatureLayerFilterChannel{
                    .channelId_ = "roads",
                    .featureFilter_ = "enabled",
                    .entryFilter_ = "0",
                    .scope_ = FeatureLayerFilterScope::Feature,
                    .featureTypes_ = {"Road"},
                    .featureFields_ = {"typeId", "''"},
                    .geometryTypes_ = uint32_t{1} << static_cast<uint8_t>(GeomType::Line),
                    .geometryName_ = "centerline",
                },
                FeatureLayerFilterChannel{
                    .channelId_ = "speed-limits",
                    .featureFilter_ = "enabled",
                    .entryFilter_ = "$hasValidity == false and limit > threshold",
                    .scope_ = FeatureLayerFilterScope::Attribute,
                    .featureTypes_ = {"Road"},
                    .featureFields_ = {"typeId"},
                    .entryFields_ =
                        {
                            "limit",
                            "$hasValidity",
                            "$validityIndex",
                            "$validityCount",
                        },
                },
            },
        .bindings_ =
            {
                {"enabled", true},
                {"threshold", int64_t(40)},
            },
    };
    auto result = request.filter(*source);

    REQUIRE(result.has_value());
    REQUIRE(*result);
    auto const& subset = *result;
    REQUIRE(subset->filterId() == "style:roads");
    REQUIRE(subset->generation() == 9);
    REQUIRE(subset->size() == 2);
    REQUIRE(subset->dependencies().size() == 1);
    REQUIRE(subset->localSourceFeatureCount() == 1);
    REQUIRE(subset->info()["Producer/custom"] == 7);
    REQUIRE(subset->strings() == source->strings());
    REQUIRE(source->strings()->highest() == sourceStringHighWatermark);

    auto featureChannel = subset->at(0);
    REQUIRE(featureChannel->channelId() == "roads");
    REQUIRE(featureChannel->scope() == Scope::Feature);
    REQUIRE(featureChannel->featureFields() == std::vector<std::string>{"typeId", "''"});
    REQUIRE(featureChannel->featureEntryCount() == 1);
    auto featureEntry = model_ptr<FeatureEntry>{};
    REQUIRE(featureChannel->forEachFeatureEntry(
        [&](auto const& entry)
        {
            featureEntry = entry;
            return true;
        }));
    REQUIRE(featureEntry);
    REQUIRE(featureEntry->featureId()->toString() == "Road.1.42");
    REQUIRE(featureEntry->values()->toJson() == R"([["Road"],[""]])"_json);
    REQUIRE(featureEntry->geometry()->numGeometries() == 1);
    std::optional<std::string_view> copiedGeometryName;
    featureEntry->geometry()->forEachGeometry(
        [&](auto const& geometry)
        {
            copiedGeometryName = geometry->name();
            return false;
        });
    REQUIRE(copiedGeometryName == std::optional<std::string_view>{"centerline"});

    auto attributeChannel = subset->at(1);
    REQUIRE(attributeChannel->channelId() == "speed-limits");
    REQUIRE(attributeChannel->scope() == Scope::Attribute);
    REQUIRE(attributeChannel->attributeValidityEntryCount() == 1);
    auto attributeEntry = model_ptr<AttributeValidityEntry>{};
    REQUIRE(attributeChannel->forEachAttributeValidityEntry(
        [&](auto const& entry)
        {
            attributeEntry = entry;
            return true;
        }));
    REQUIRE(attributeEntry);
    REQUIRE(attributeEntry->featureId()->addr().value_ == featureEntry->featureId()->addr().value_);
    REQUIRE_FALSE(attributeEntry->hasValidity());
    REQUIRE(attributeEntry->validityIndex() == 0);
    REQUIRE(attributeEntry->validityCount() == 1);
    REQUIRE(attributeEntry->hostValues()->toJson() == R"([["Road"]])"_json);
    REQUIRE(attributeEntry->values()->toJson() == R"([[80],[false],[0],[1]])"_json);
    REQUIRE(subset->issues().empty());
}

TEST_CASE(
    "Filtered subsets preserve the datasource string-pool namespace",
    "[feature-layer-filter][stream]")
{
    auto strings = std::make_shared<StringPool>("FilterPool");
    auto info = filterLayerInfo();
    auto emptySource = std::make_shared<PartitionFeatureLayer>(
        TileId::fromTileXY(0, 0, 1),
        strings->stringPoolId_,
        "FilterMap",
        info,
        strings);
    FeatureLayerFilterRequest request{
        .filterId_ = "string-pool-regression",
        .generation_ = 1,
        .channels_ =
            {
                FeatureLayerFilterChannel{
                    .channelId_ = "roads",
                    .featureFilter_ = "enabled",
                    .scope_ = FeatureLayerFilterScope::Feature,
                    .featureTypes_ = {"Road"},
                },
            },
        .bindings_ = {{"enabled", true}},
    };

    auto emptyResult = request.filter(*emptySource);
    REQUIRE(emptyResult.has_value());
    REQUIRE(*emptyResult);

    std::string framedBytes;
    TileLayerStream::StringPoolOffsetMap offsets;
    TileLayerStream::Writer
        writer([&](std::string bytes, auto) { framedBytes.append(bytes); }, offsets);
    writer.write(*emptyResult);

    auto populatedSource = std::make_shared<PartitionFeatureLayer>(
        TileId::fromTileXY(1, 0, 1),
        strings->stringPoolId_,
        "FilterMap",
        info,
        strings);
    populatedSource->newFeature("Road", {{"tileId", int64_t{1}}, {"roadId", int64_t{42}}});
    auto populatedResult = request.filter(*populatedSource);
    REQUIRE(populatedResult.has_value());
    REQUIRE(*populatedResult);
    writer.write(*populatedResult);

    std::vector<PartitionSubsetLayer::Ptr> streamed;
    TileLayerStream::Reader reader(
        [&](auto const&, auto const&) { return info; },
        [&](PartitionLayer::Ptr layer)
        { streamed.push_back(std::dynamic_pointer_cast<PartitionSubsetLayer>(std::move(layer))); });
    reader.read(framedBytes);

    REQUIRE(streamed.size() == 2);
    REQUIRE(streamed[0]);
    REQUIRE(streamed[1]);
    auto populatedChannel = streamed[1]->at(0);
    REQUIRE(populatedChannel->featureEntryCount() == 1);
    model_ptr<FeatureEntry> populatedEntry;
    REQUIRE(populatedChannel->forEachFeatureEntry(
        [&](auto const& entry)
        {
            populatedEntry = entry;
            return true;
        }));
    REQUIRE(populatedEntry);
    REQUIRE(populatedEntry->featureId()->typeId() == "Road");
    REQUIRE(populatedEntry->featureId()->toString() == "Road.1.42");
}

TEST_CASE(
    "Feature-layer filter preserves semantic transition metadata",
    "[feature-layer-filter][transition]")
{
    auto request = FeatureLayerFilterRequest{
        .filterId_ = "transition",
        .generation_ = 1,
        .channels_ =
            {
                FeatureLayerFilterChannel{
                    .channelId_ = "transition-rule",
                    .entryFilter_ = "true",
                    .scope_ = FeatureLayerFilterScope::Attribute,
                    .featureTypes_ = {"Road"},
                    .geometryTypes_ = uint32_t{1} << static_cast<uint8_t>(GeomType::Line),
                },
            },
    };
    auto result = request.filter(*makeTransitionFilterSource());
    REQUIRE(result);
    REQUIRE(*result);
    auto channel = (*result)->at(0);
    REQUIRE(channel->attributeValidityEntryCount() == 1);
    model_ptr<AttributeValidityEntry> entry;
    REQUIRE(channel->forEachAttributeValidityEntry(
        [&](auto const& value)
        {
            entry = value;
            return true;
        }));
    REQUIRE(entry);
    REQUIRE(entry->isFeatureTransition());
    REQUIRE(entry->transitionFromFeatureId()->toString() == "Road.1.1");
    REQUIRE(entry->transitionToFeatureId()->toString() == "Road.1.2");
    REQUIRE(entry->transitionFromConnectedEnd() == ValidityData::End);
    REQUIRE(entry->transitionToConnectedEnd() == ValidityData::Start);
    REQUIRE(entry->transitionPivotIndex().has_value());
    model_ptr<Geometry> line;
    entry->geometry()->forEachGeometry(
        [&](auto const& value)
        {
            line = value;
            return false;
        });
    REQUIRE(line);
    REQUIRE(line->numPoints() >= 5);
    REQUIRE(*entry->transitionPivotIndex() < line->numPoints());
}

TEST_CASE(
    "Feature-layer filter materializes AttrPoint validity geometry",
    "[feature-layer-filter][attr-point]")
{
    auto request = FeatureLayerFilterRequest{
        .filterId_ = "attribute-points",
        .generation_ = 1,
        .channels_ =
            {
                FeatureLayerFilterChannel{
                    .channelId_ = "access",
                    .entryFilter_ = "true",
                    .scope_ = FeatureLayerFilterScope::Attribute,
                    .featureTypes_ = {"Road"},
                    .geometryTypes_ = uint32_t{1} << static_cast<uint8_t>(GeomType::Line),
                },
            },
    };
    auto result = request.filter(*makeAttrPointFilterSource());
    REQUIRE(result);
    REQUIRE(*result);
    auto channel = (*result)->at(0);
    REQUIRE(channel->attributeValidityEntryCount() == 1);
    model_ptr<AttributeValidityEntry> entry;
    REQUIRE(channel->forEachAttributeValidityEntry(
        [&](auto const& value)
        {
            entry = value;
            return true;
        }));
    REQUIRE(entry);
    REQUIRE(entry->geometryDescriptionType() == ValidityData::AttrPointIndexRangeValidity);
    model_ptr<Geometry> line;
    entry->geometry()->forEachGeometry(
        [&](auto const& value)
        {
            line = value;
            return false;
        });
    REQUIRE(line);
    REQUIRE(line->geomType() == GeomType::Line);
    REQUIRE(
        line->toSelfContained().points_ ==
        std::vector<Point>{
            {11.25, 48.0, 0.0},
            {11.5, 48.0, 0.0},
            {11.75, 48.0, 0.0},
        });
    REQUIRE((*result)->issues().empty());
}

TEST_CASE(
    "Filter compilation failure is channel-local and structured values retain native shape",
    "[feature-layer-filter]")
{
    auto source = makeFilterSource();
    auto request = FeatureLayerFilterRequest{
        .filterId_ = "fault-isolation",
        .channels_ =
            {
                FeatureLayerFilterChannel{
                    .channelId_ = "broken-filter",
                    .entryFilter_ = "1 +",
                    .scope_ = FeatureLayerFilterScope::Feature,
                    .featureFields_ = {"typeId"},
                },
                FeatureLayerFilterChannel{
                    .channelId_ = "surviving-channel",
                    .entryFilter_ = "''",
                    .scope_ = FeatureLayerFilterScope::Feature,
                    .featureFields_ = {"geometry", "typeId"},
                },
            },
    };
    auto result = request.filter(*source);

    REQUIRE(result.has_value());
    REQUIRE((*result)->at(0)->featureEntryCount() == 0);
    REQUIRE((*result)->at(1)->featureEntryCount() == 1);
    auto json = (*result)->at(1)->toJson();
    auto const& values = json["featureEntries"][0]["values"];
    REQUIRE(values.size() == 2);
    REQUIRE(values[0].size() == 1);
    REQUIRE(values[0][0].is_object());
    REQUIRE(values[0][0]["type"] == "LineString");
    REQUIRE(values[0][0]["coordinates"].size() == 2);
    REQUIRE(values[1] == R"(["Road"])"_json);
    REQUIRE((*result)->issues().size() == 1);
    REQUIRE((*result)->issues()[0].occurrenceCount_ == 1);
}

TEST_CASE("Projection sequences preserve cardinality and row-local failures", "[feature-layer-filter][projection]")
{
    auto source = makeFilterSource();
    auto fields = source->at(0)->attributes();
    auto list = source->newArray(2, true);
    list->append(int64_t{1});
    list->append(int64_t{2});
    fields->addField("list", list);
    fields->addField("unknown", source->newUndefined());
    fields->addField("zero", source->newValue(int64_t{0}));
    fields->addField("big", source->newValue(int64_t{200000}));
    auto object = source->newObject();
    object->addField("_undefined", source->newSmallValue(true));
    fields->addField("marker", object);
    const auto dictionarySize = source->strings()->size();

    FeatureLayerFilterRequest request{
        .filterId_ = "sequences",
        .channels_ = {FeatureLayerFilterChannel{
            .channelId_ = "values",
            .scope_ = FeatureLayerFilterScope::Feature,
            .featureFields_ = {"properties.list[99]", "null", "properties.unknown",
                "properties.list.*", "properties.list", "properties.marker", "1 +",
                "1 / properties.zero", "range(0, properties.big)..."},
        }},
    };
    auto filtered = request.filter(*source);
    REQUIRE(filtered);
    auto subset = *filtered;
    model_ptr<FeatureEntry> entry;
    subset->at(0)->forEachFeatureEntry([&](auto const& value) { entry = value; return false; });
    REQUIRE(entry);
    auto values = entry->values();
    REQUIRE(values->size() == 9);
    // Missing paths yield one Null in SIMFIL; they are not an empty result stream.
    REQUIRE(values->at(0)->size() == 1);
    CHECK(values->at(0)->at(0)->type() == simfil::ValueType::Null);
    CHECK(values->at(1)->at(0)->type() == simfil::ValueType::Null);
    CHECK(values->at(2)->at(0)->type() == simfil::ValueType::Undef);
    CHECK(values->at(3)->toJson() == R"([1,2])"_json);
    CHECK(values->at(4)->toJson() == R"([[1,2]])"_json);
    CHECK(values->at(5)->at(0)->type() == simfil::ValueType::Object);
    CHECK(values->at(5)->toJson() == R"([{"_undefined":true}])"_json);
    for (auto index : {6, 7, 8}) CHECK(values->at(index)->size() == 0);
    auto errors = entry->valueErrors();
    REQUIRE(errors.size() == 3);
    CHECK(errors[0].expressionIndex_ == 6);
    CHECK(errors[0].stage_ == "compilation");
    CHECK(errors[1].expressionIndex_ == 7);
    CHECK(errors[1].stage_ == "evaluation");
    CHECK(errors[2].expressionIndex_ == 8);
    CHECK(errors[2].stage_ == "evaluation");
    CHECK(subset->issues().size() == 3);
    CHECK(source->strings()->size() == dictionarySize);
    auto expected = subset->toJson();
    std::weak_ptr<PartitionFeatureLayer> sourceLifetime = source;
    fields = {};
    list = {};
    object = {};
    source.reset();
    CHECK(sourceLifetime.expired());
    CHECK(subset->toJson() == expected);

    std::stringstream stream;
    REQUIRE(subset->write(stream));
    auto bytes = stream.str();
    auto decoded = std::make_shared<PartitionSubsetLayer>(std::vector<uint8_t>(bytes.begin(), bytes.end()),
        [&](auto const&, auto const&) { return subset->layerInfo(); },
        [&](auto const&) { return subset->strings(); });
    CHECK(decoded->toJson() == subset->toJson());
    model_ptr<FeatureEntry> decodedEntry;
    decoded->at(0)->forEachFeatureEntry([&](auto const& value) { decodedEntry = value; return false; });
    REQUIRE(decodedEntry);
    CHECK(decodedEntry->valueErrors() == errors);
    CHECK(decodedEntry->values()->at(2)->at(0)->type() == simfil::ValueType::Undef);
}

TEST_CASE(
    "Single-channel filters preserve search-query SIMFIL diagnostics",
    "[feature-layer-filter][diagnostics]")
{
    auto source = makeFilterSource();
    auto request = FeatureLayerFilterRequest{
        .filterId_ = "query-diagnostics",
        .channels_ =
            {
                FeatureLayerFilterChannel{
                    .channelId_ = "search-style:0",
                    .entryFilter_ = "typeId == 42",
                    .scope_ = FeatureLayerFilterScope::Feature,
                },
            },
    };
    auto result = request.filter(*source);

    REQUIRE(result.has_value());
    REQUIRE(*result);
    auto messages = simfil::diagnostics((*result)->diagnostics());
    REQUIRE(messages.has_value());
    REQUIRE_FALSE(messages->empty());
}

TEST_CASE(
    "Feature-layer source traversal honors cancellation at feature boundaries",
    "[feature-layer-filter][cancellation]")
{
    auto source = makeFilterSource();
    size_t cancellationChecks = 0;
    auto request = FeatureLayerFilterRequest{
        .filterId_ = "cancelled-filter",
        .channels_ =
            {
                FeatureLayerFilterChannel{
                    .channelId_ = "roads",
                    .scope_ = FeatureLayerFilterScope::Feature,
                },
            },
    };
    auto result = request.filterSource(
        *source,
        true,
        {},
        [&]
        {
            ++cancellationChecks;
            return true;
        });

    REQUIRE(result.has_value());
    REQUIRE(result->layer_);
    REQUIRE(cancellationChecks == 1);
    REQUIRE(result->layer_->at(0)->featureEntryCount() == 0);
}

TEST_CASE(
    "Point groups evaluate completed cross-source feature arrays",
    "[feature-layer-filter][point-group]")
{
    auto first = makePointGroupSource(TileId::fromTileXY(1, 0, 1), 41, Point{11.1, 48.1, 0.0});
    auto second = makePointGroupSource(TileId::fromTileXY(2, 0, 1), 42, Point{11.2, 48.2, 0.0});
    FeatureLayerFilterRequest request{
        .filterId_ = "point-groups",
        .generation_ = 2,
        .channels_ =
            {
                FeatureLayerFilterChannel{
                    .channelId_ = "merged-roads",
                    .featureFilter_ = "typeId == 'Road'",
                    .scope_ = FeatureLayerFilterScope::Feature,
                    .featureTypes_ = {"Road"},
                    .entryFields_ =
                        {
                            "count($features.*)",
                            "typeId",
                        },
                    .geometryTypes_ = uint32_t{1} << static_cast<uint8_t>(GeomType::Points),
                    .geometryName_ = "merge",
                    .group_ =
                        FeatureLayerPointGridGroup{
                            .origin_ = {0.0, 0.0, 0.0},
                            .cellSize_ = {1.0, 1.0, 1.0},
                        },
                },
            },
    };

    auto firstResult = request.filterSource(*first, true);
    auto secondResult = request.filterSource(*second, false);
    REQUIRE(firstResult.has_value());
    REQUIRE(secondResult.has_value());
    REQUIRE(firstResult->layer_);
    REQUIRE_FALSE(secondResult->layer_);
    REQUIRE(firstResult->pointGroupMembers_.size() == 1);
    REQUIRE(secondResult->pointGroupMembers_.size() == 1);

    auto members = firstResult->pointGroupMembers_;
    members.insert(
        members.end(),
        secondResult->pointGroupMembers_.begin(),
        secondResult->pointGroupMembers_.end());
    auto completion = request.completePointGroups(*firstResult->layer_, members);
    REQUIRE(completion.has_value());
    REQUIRE(completion->entriesAdded_ == 1);
    REQUIRE(completion->issues_.empty());

    auto channel = firstResult->layer_->at(0);
    REQUIRE(channel->scope() == Scope::Group);
    REQUIRE(channel->groupEntryCount() == 1);
    model_ptr<GroupEntry> group;
    REQUIRE(channel->forEachGroupEntry(
        [&](auto const& entry)
        {
            group = entry;
            return true;
        }));
    REQUIRE(group);
    REQUIRE(group->values()->toJson() == R"([[2],["Road"]])"_json);
    REQUIRE(group->memberFeatureIds()->size() == 2);
    REQUIRE(
        firstResult->layer_->resolve<FeatureId>(*group->memberFeatureIds()->at(0))->addr() ==
        group->representativeFeatureId()->addr());
    REQUIRE(firstResult->layer_->resolve<FeatureId>(*group->memberFeatureIds()->at(0))
                ->toString()
                .ends_with(".41"));
    REQUIRE(firstResult->layer_->resolve<FeatureId>(*group->memberFeatureIds()->at(1))
                ->toString()
                .ends_with(".42"));
}

TEST_CASE(
    "Filter source tiles share request-level SIMFIL compilation",
    "[feature-layer-filter][expression-cache]")
{
    auto first = makePointGroupSource(TileId::fromTileXY(1, 0, 1), 41, Point{11.1, 48.1, 0.0});
    auto second = makePointGroupSource(TileId::fromTileXY(2, 0, 1), 42, Point{11.2, 48.2, 0.0});
    FeatureLayerFilterRequest request{
        .filterId_ = "shared-compilation",
        .channels_ =
            {
                FeatureLayerFilterChannel{
                    .channelId_ = "roads",
                    .featureFilter_ = "typeId == 'Road'",
                    .scope_ = FeatureLayerFilterScope::Feature,
                },
            },
    };
    SimfilExpressionCache cache;

    auto firstResult = request.filterSource(*first, true, {}, {}, &cache);
    auto secondResult = request.filterSource(*second, true, {}, {}, &cache);

    REQUIRE(firstResult);
    REQUIRE(secondResult);
    CHECK(firstResult->layer_->at(0)->featureEntryCount() == 1);
    CHECK(secondResult->layer_->at(0)->featureEntryCount() == 1);
    auto const statistics = cache.statistics();
    CHECK(statistics.entries == 1);
    CHECK(statistics.compiles == 1);
    CHECK(statistics.hits >= 1);
}

TEST_CASE(
    "Stored relations resolve local recursion and merge deterministic reverse pairs",
    "[feature-layer-filter][relation]")
{
    auto source = makeRelationSource();
    FeatureLayerFilterRequest request{
        .filterId_ = "relations",
        .generation_ = 4,
        .channels_ =
            {
                FeatureLayerFilterChannel{
                    .channelId_ = "connected",
                    .featureFilter_ = "typeId == 'Road'",
                    .entryFilter_ = "$twoway",
                    .scope_ = FeatureLayerFilterScope::Relation,
                    .featureTypes_ = {"Road"},
                    .featureFields_ = {"typeId"},
                    .entryFields_ =
                        {
                            "$source.typeId",
                            "$target.typeId",
                            "$twoway",
                        },
                    .geometryTypes_ = uint32_t{1} << static_cast<uint8_t>(GeomType::Points),
                    .geometryName_ = "relation",
                    .relation_ =
                        FeatureLayerStoredRelationOptions{
                            .relationNamePattern_ = "connected",
                            .recursive_ = true,
                            .mergeTwoway_ = true,
                        },
                },
            },
    };

    auto sourceResult = request.filterSource(*source, true);
    REQUIRE(sourceResult.has_value());
    REQUIRE(sourceResult->layer_);
    REQUIRE(sourceResult->relationDescriptors_.size() == 2);
    auto completion = request.completeRelations(
        *sourceResult->layer_,
        sourceResult->relationDescriptors_,
        std::array<MapPartitionKey, 1>{MapPartitionKey(*source)});
    REQUIRE(completion.has_value());
    REQUIRE(completion->issues_.empty());
    REQUIRE(completion->entriesAdded_ == 1);
    REQUIRE(completion->relationsSkippedOwnerOutsideCoverage_ == 0);

    auto channel = sourceResult->layer_->at(0);
    REQUIRE(channel->scope() == Scope::Relation);
    REQUIRE(channel->featureEntryCount() == 2);
    REQUIRE(channel->relationEntryCount() == 1);
    model_ptr<RelationEntry> relation;
    REQUIRE(channel->forEachRelationEntry(
        [&](auto const& entry)
        {
            relation = entry;
            return true;
        }));
    REQUIRE(relation);
    REQUIRE(relation->twoway());
    REQUIRE(relation->values()->toJson() == R"([["Road"],["Road"],[true]])"_json);
    REQUIRE(relation->sourceGeometry()->numGeometries() == 1);
    REQUIRE(relation->targetGeometry()->numGeometries() == 1);
}

TEST_CASE(
    "Parallel relations and self loops consume each selected reverse ordinal once",
    "[feature-layer-filter][relation]")
{
    auto source = makeRelationSource();  // The initial pair has ordinal zero in both directions.
    auto first = source->at(0);
    auto second = source->at(1);
    first->addRelation("next", second->id());
    first->addRelation("next", second->id());
    for (int ordinal = 1; ordinal <= 10; ++ordinal)
        second->addRelation(ordinal == 2 || ordinal == 10 ? "previous" : "ignored", first->id());
    for (int i = 0; i < 3; ++i)
        first->addRelation("next", first->id());

    FeatureLayerFilterChannel channel;
    channel.channelId_ = "topology";
    channel.scope_ = FeatureLayerFilterScope::Relation;
    channel.relation_ = FeatureLayerStoredRelationOptions{
        .relationNamePattern_ = "connected|next|previous",
        .mergeTwoway_ = true,
    };
    channel.entryFields_ = {"$relationIndex", "$twoway"};
    FeatureLayerFilterRequest request;
    request.channels_.push_back(channel);
    auto result = request.filterSource(*source, true);
    REQUIRE(result);
    auto& descriptors = result->relationDescriptors_;
    REQUIRE(descriptors.size() == 9);
    // Allow repeated discovery of an edge and arbitrary order across tile contributions.
    descriptors.push_back(descriptors.front());
    std::ranges::reverse(descriptors);
    auto completed = request.completeRelations(
        *result->layer_, descriptors, std::array{MapPartitionKey(*source)});
    REQUIRE(completed);
    REQUIRE(completed->issues_.empty());

    auto output = result->layer_->at(0);
    REQUIRE(output->featureEntryCount() == 2);
    std::vector<std::string> ids;
    auto projections = nlohmann::json::array();
    REQUIRE(output->forEachRelationEntry(
        [&](auto const& entry)
        {
            ids.push_back(entry->relationId());
            projections.push_back(entry->values()->toJson());
            return true;
        }));
    auto const prefix = source->id().toString() + ":";
    auto const a = prefix + first->id()->toString() + "#";
    auto const b = prefix + second->id()->toString() + "#";
    // IDs sort lexically: reverse ordinal 10 precedes 2. A loop cannot pair with itself.
    CHECK(ids == std::vector<std::string>{
        a + "0<->" + b + "0",
        a + "1<->" + b + "10",
        a + "2<->" + b + "2",
        a + "3<->" + a + "4",
        a + "5",
    });
    CHECK(projections == R"([[[0],[true]],[[1],[true]],[[2],[true]],[[3],[true]],[[5],[false]]])"_json);
}

TEST_CASE(
    "Disabled relation channels do not plan relation targets",
    "[feature-layer-filter][relation]")
{
    auto source = makeRelationSource();
    FeatureLayerFilterRequest request{
        .filterId_ = "disabled-relations",
        .generation_ = 5,
        .channels_ =
            {
                FeatureLayerFilterChannel{
                    .channelId_ = "connected",
                    .entryFilter_ = "showTopology",
                    .scope_ = FeatureLayerFilterScope::Relation,
                    .featureTypes_ = {"Road"},
                    .relation_ =
                        FeatureLayerStoredRelationOptions{
                            .relationNamePattern_ = "connected",
                        },
                },
            },
        .bindings_ = {{"showTopology", false}},
    };

    auto sourceResult = request.filterSource(*source, true);
    REQUIRE(sourceResult.has_value());
    REQUIRE(sourceResult->layer_);
    REQUIRE(sourceResult->relationDescriptors_.empty());
}

TEST_CASE("Explicit point-cloud filtering shares an object quota and preserves exact input", "[pointcloud][filter]")
{
    auto source = makePointGroupSource(TileId::fromTileXY(1, 0, 1), 42, Point{11, 48, 0});
    auto feature = source->at(0);
    for (int cluster = 0; cluster < 2; ++cluster) {
        auto geometry = source->newGeometry(GeomType::Points, 100, true);
        geometry->setName("merge");
        for (int i = 0; i < 100; ++i) geometry->append({11, 48, double(cluster * 100 + i)});
        feature->addGeometry(geometry);
    }
    auto const original = source->toJson();
    FeatureLayerFilterRequest request;
    request.filterId_ = "point-cloud-test";
    FeatureLayerFilterChannel channel;
    channel.channelId_ = "cloud";
    channel.scope_ = FeatureLayerFilterScope::Feature;
    channel.geometryTypes_ = 1U << static_cast<uint8_t>(GeomType::Points);
    channel.pointCloudMaxPoints_ = 8;
    request.channels_.push_back(channel);
    auto result = request.filter(*source);
    REQUIRE(result);
    REQUIRE(*result);
    size_t delivered = 0;
    (*result)->at(0)->forEachFeatureEntry([&](auto const& entry) {
        entry->geometry()->forEachGeometry([&](auto const& geometry) {
            REQUIRE(geometry->name() == "merge");
            delivered += geometry->numPoints();
            return true;
        });
        return true;
    });
    REQUIRE(delivered == 8);
    REQUIRE((*result)->info()["PointCloud/SourceRecords"] == 201);
    REQUIRE((*result)->info()["PointCloud/DeliveredRecords"] == delivered);
    REQUIRE(source->toJson() == original);
    request.channels_[0].pointCloudMaxPoints_ = 0;
    result = request.filter(*source);
    REQUIRE(result);
    delivered = 0;
    (*result)->at(0)->forEachFeatureEntry([&](auto const& entry) {
        entry->geometry()->forEachGeometry([&](auto const& geometry) {
            delivered += geometry->numPoints(); return true;
        });
        return true;
    });
    REQUIRE(delivered == 201);
    // A requested detail count is not a safety ceiling or a reservation size.
    request.channels_[0].pointCloudMaxPoints_ = 50'000'000;
    result = request.filter(*source);
    REQUIRE(result);
    REQUIRE((*result)->info()["PointCloud/DeliveredRecords"] == 201);
}

TEST_CASE("Point-cloud quotas belong to each object and each channel", "[pointcloud][filter]")
{
    auto source = makePointGroupSource(TileId::fromTileXY(1, 0, 1), 42, Point{11, 48, 0});
    auto second = source->newFeature("Road", {{"tileId", int64_t{source->tileId().value()}}, {"roadId", int64_t{43}}});
    auto geometry = source->newGeometry(GeomType::Points, 6, true);
    geometry->setName("merge");
    for (int i = 0; i < 6; ++i) geometry->append({11, 48, double(i)});
    source->at(0)->addGeometry(geometry);
    second->addGeometry(geometry);
    auto const original = source->toJson();
    FeatureLayerFilterRequest request;
    request.filterId_ = "per-object-cloud-test";
    FeatureLayerFilterChannel channel;
    channel.channelId_ = "first";
    channel.scope_ = FeatureLayerFilterScope::Feature;
    channel.geometryTypes_ = 1U << static_cast<uint8_t>(GeomType::Points);
    channel.pointCloudMaxPoints_ = 8;
    request.channels_.push_back(channel);
    channel.channelId_ = "second";
    request.channels_.push_back(channel);
    auto result = request.filter(*source);
    REQUIRE(result);
    REQUIRE(*result);
    REQUIRE((*result)->info()["PointCloud/SourceRecords"] == 26);
    REQUIRE((*result)->info()["PointCloud/DeliveredRecords"] == 26);
    REQUIRE((*result)->info()["PointCloud/Representation"] == "visualization/proportional-v1");
    REQUIRE(source->toJson() == original);
}
