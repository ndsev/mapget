#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "mapget/model/featureid.h"
#include "mapget/model/featurelayer.h"
#include "mapget/model/json-compare.h"
#include "mapget/model/mapschema.h"
#include "nlohmann/json.hpp"
#include "simfil/byte-array.h"

using namespace mapget;
using namespace std::chrono_literals;
using namespace nlohmann::literals;

namespace
{

struct SourceRefSpec
{
    uint32_t bitOffset_;
    uint32_t bitSize_;
    std::string layerId_;
    std::string qualifier_;
};

std::shared_ptr<LayerInfo> makeRoadLayerInfo()
{
    return LayerInfo::fromJson(R"json(
    {
      "layerId": "RoadLayer",
      "type": "Features",
      "featureTypes": [
        {
          "name": "Road",
          "uniqueIdCompositions": [
            [
              {"partId": "tileId", "datatype": "I64", "isSynthetic": true},
              {"partId": "regionId", "datatype": "STR"},
              {"partId": "roadId", "datatype": "U32"}
            ]
          ]
        }
      ]
    })json"_json);
}

std::shared_ptr<LayerInfo> makeGenericLayerInfo()
{
    return LayerInfo::fromJson(R"json(
    {
      "layerId": "GeoJsonAny",
      "type": "Features",
      "featureTypes": [
        {
          "name": "AnyFeature",
          "uniqueIdCompositions": [[
            {"partId": "tileId", "datatype": "I64", "isSynthetic": true},
            {"partId": "featureIndex", "datatype": "U32", "isSynthetic": true}
          ]]
        }
      ]
    })json"_json);
}

PartitionFeatureLayer::Ptr makeTile(
    int32_t tileId,
    std::shared_ptr<LayerInfo> const& layerInfo,
    std::string const& stringPoolId = "GeoJsonImportNode",
    std::string const& mapId = "GeoJsonImportMap")
{
    return std::make_shared<PartitionFeatureLayer>(
        TileId::fromValue(tileId),
        stringPoolId,
        mapId,
        layerInfo,
        std::make_shared<StringPool>(stringPoolId));
}

simfil::ModelNode::Ptr nullNode(PartitionFeatureLayer& tile)
{
    return tile.resolve<simfil::ModelNode>(
        simfil::ModelNodeAddress{simfil::Model::Null, 1},
        simfil::ScalarValueType{});
}

model_ptr<SourceDataReferenceCollection>
makeSourceDataRefs(PartitionFeatureLayer& tile, std::initializer_list<SourceRefSpec> refs)
{
    std::vector<QualifiedSourceDataReference> values;
    values.reserve(refs.size());
    for (auto const& spec : refs) {
        auto layerId = tile.strings()->emplace(spec.layerId_);
        if (!layerId) {
            throw std::runtime_error(layerId.error().message);
        }
        auto qualifier = tile.strings()->emplace(spec.qualifier_);
        if (!qualifier) {
            throw std::runtime_error(qualifier.error().message);
        }
        values.push_back(QualifiedSourceDataReference{
            SourceDataAddress::fromBitPosition(spec.bitOffset_, spec.bitSize_),
            *layerId,
            *qualifier,
        });
    }
    return tile.newSourceDataReferenceCollection(values);
}

std::filesystem::path fixturePath(std::string const& fileName)
{
    return std::filesystem::path(__FILE__).parent_path() / "data" / fileName;
}

[[nodiscard]] nlohmann::json loadJsonFixture(std::string const& fileName)
{
    auto path = fixturePath(fileName);
    std::ifstream input(path);
    if (!input) {
        throw std::runtime_error("Failed to open fixture: " + path.string());
    }
    return nlohmann::json::parse(input);
}

template<typename T>
void requireExpectedOk(tl::expected<T, simfil::Error> const& result)
{
    REQUIRE(result);
}

/** An ordinary GeoJSON occurrence, with two vertices for tests that declare dense markers. */
nlohmann::json profileDocument(nlohmann::json profile)
{
    auto doc = R"json({
      "type":"FeatureCollection", "features":[{
        "type":"Feature", "typeId":"AnyFeature", "tileId":131073, "featureIndex":0,
        "geometry":{"type":"LineString", "coordinates":[[0,0],[1,0]]}
      }]
    })json"_json;
    doc["features"][0]["properties"]["layer"]["measurements"]["profile"] = std::move(profile);
    return doc;
}

/** Inspect physical attributes, not the feature's projected property nodes. */
std::vector<model_ptr<Attribute>> storedProfiles(PartitionFeatureLayer& tile)
{
    auto feature = tile.find("AnyFeature.131073.0");
    REQUIRE(feature);
    std::vector<model_ptr<Attribute>> result;
    feature->attributeLayers()->forEachLayer(
        [&result](auto name, auto const& layer)
        {
            if (name == "measurements") {
                layer->forEachAttribute(
                    [&result](auto const& attr)
                    {
                        if (attr->name() == "profile")
                            result.push_back(attr);
                        return true;
                    });
            }
            return true;
        });
    return result;
}

/** Use the same input shape with either a record-derived or a persisted position axis. */
std::shared_ptr<LayerInfo> profileSchema(PointSeries::Position::Kind axis)
{
    auto map = std::make_shared<MapSchema>();
    auto layer = map->newLayer("GeoJsonAny", LayerType::Features);
    (void)layer->newFeature(
        {"AnyFeature",
         {{{"tileId", {}, IdPartDataType::I64}, {"featureIndex", {}, IdPartDataType::U32}}}});
    auto type = map->newAttribute("Measurement");
    auto number = map->primitive(simfil::SchemaType::Kind::Int);
    type.addField("records", map->schemaType(map->arrayOf(number)));
    layer->bindAttribute(type, "AnyFeature", "measurements", "profile");
    PointSeries series;
    series.featureType_ = "AnyFeature";
    series.attributeLayer_ = "measurements";
    series.attribute_ = "profile";
    series.records_ = {"records"};
    series.position_.kind_ = axis;
    series.markerTag_ = "sample";
    series.fields_ = {{"reading", {}, {}, {}}};
    series.omittedValidityCovers_ = true;
    layer->addPointSeries(std::move(series));
    map->finalize();
    auto info = std::make_shared<LayerInfo>();
    info->layerId_ = "GeoJsonAny";
    DataSourceInfo source;
    source.layers_.try_emplace(info->layerId_, info);
    source.setMapSchema(map);
    return source.getLayer(info->layerId_);
}

}  // namespace

TEST_CASE("Feature ID strings roundtrip escaped string parts", "[FeatureId][GeoJsonImport]")
{
    auto layerInfo = makeRoadLayerInfo();

    ParsedFeatureId parsed;
    std::string error;
    REQUIRE(parseFeatureIdString("Road.77.DE%2EBY%25%3A%2F%2C%7E.7", *layerInfo, parsed, &error));
    REQUIRE(parsed.typeId_ == "Road");
    REQUIRE(parsed.keyValuePairs_.size() == 3);
    REQUIRE(parsed.keyValuePairs_[0].first == "tileId");
    REQUIRE(std::get<int64_t>(parsed.keyValuePairs_[0].second) == 77);
    REQUIRE(parsed.keyValuePairs_[1].first == "regionId");
    REQUIRE(std::get<std::string>(parsed.keyValuePairs_[1].second) == "DE.BY%:/,~");
    REQUIRE(parsed.keyValuePairs_[2].first == "roadId");
    REQUIRE(std::get<int64_t>(parsed.keyValuePairs_[2].second) == 7);

    auto tile = makeTile(131073, layerInfo, "FeatureIdNode");
    tile->setIdPrefix({{"tileId", static_cast<int64_t>(77)}, {"regionId", "DE.BY%:/,~"}});
    auto feature = tile->newFeature("Road", {{"roadId", 7}});
    REQUIRE(feature->id()->toString() == "Road.77.DE%2EBY%25%3A%2F%2C%7E.7");
    REQUIRE(tile->find("Road.77.DE%2EBY%25%3A%2F%2C%7E.7"));
}

TEST_CASE("PartitionFeatureLayer strict GeoJSON import roundtrips mapget JSON", "[GeoJsonImport]")
{
    auto layerInfo = makeRoadLayerInfo();
    auto tile = makeTile(131073, layerInfo, "StrictImportNode", "StrictImportMap");

    tile->setIdPrefix({{"tileId", static_cast<int64_t>(77)}, {"regionId", "DE.BY%"}});
    tile->setGeometryAnchor({11.3, 48.0, 5.0});
    tile->setTimestamp(std::chrono::system_clock::time_point{1714348800s} + 123456us);
    tile->setTtl(2500ms);
    tile->setError(std::optional<std::string>{"partially degraded"});
    tile->setErrorCode(std::optional<int>{206});

    auto roadA = tile->newFeature("Road", {{"roadId", 7}});
    auto roadALine = roadA->geom()->newGeometry(GeomType::Line, 3, true);
    roadALine->append({11.3, 48.0, 0.0});
    roadALine->append({11.31, 48.01, 0.0});
    roadALine->append({11.32, 48.015, 0.0});
    roadALine->setName("ADAS");
    roadALine->setSourceDataReferences(makeSourceDataRefs(
        *tile,
        {{10, 20, "road-src", "centerline"}}));

    auto attrPointSequence = tile->newAttrPointSequence(roadA, roadALine);
    attrPointSequence->appendAttrPoint(
        1,
        {11.305, 48.005, 0.0},
        makeSourceDataRefs(*tile, {{22, 7, "road-src", "attribute-point"}}));
    attrPointSequence->setSourceDataReferences(makeSourceDataRefs(
        *tile,
        {{20, 30, "road-src", "attribute-point-list"}}));

    auto roadAMesh = roadA->geom()->newGeometry(GeomType::Mesh, 3, true);
    roadAMesh->append({11.3, 48.0, 0.0});
    roadAMesh->append({11.3, 48.002, 0.0});
    roadAMesh->append({11.302, 48.001, 0.0});
    roadAMesh->setName("ADAS");

    roadA->setSourceDataReferences(makeSourceDataRefs(
        *tile,
        {{30, 40, "road-src", "feature"}}));
    requireExpectedOk(roadA->attributes()->addField("speedLimit", int64_t{80}));
    requireExpectedOk(roadA->attributes()->addField("optionalNote", nullNode(*tile)));

    auto restrictions = roadA->attributeLayers()->newLayer("restrictions");
    auto turn = restrictions->newAttribute("turn");
    auto turnMeta = tile->newObject(3, true);
    requireExpectedOk(turnMeta->addField("tag", "left"));
    requireExpectedOk(turnMeta->addField("tag", "through"));
    requireExpectedOk(turnMeta->addField("blob", tile->newValue(simfil::ByteArray{"AB"})));
    requireExpectedOk(turn->addField("meta", turnMeta));
    turn->setSourceDataReferences(makeSourceDataRefs(
        *tile,
        {{50, 12, "rules-src", "attribute"}}));

    auto roadB = tile->newFeature("Road", {{"roadId", 9}});
    auto roadBLine = roadB->geom()->newGeometry(GeomType::Line, 2, true);
    roadBLine->append({11.32, 48.015, 0.0});
    roadBLine->append({11.33, 48.02, 0.0});

    turn->validity()->newFeatureTransition(
        roadA,
        Validity::End,
        roadB,
        Validity::Start,
        3,
        Validity::Positive);

    auto externalRoadReference = tile->newFeatureId(
        "Road",
        {
            {"tileId", static_cast<int64_t>(77)},
            {"regionId", "DE.BY%"},
            {"roadId", 11},
        },
        "ValidationMap");
    auto clearance = restrictions->newAttribute("clearance");
    requireExpectedOk(clearance->addField("value", double{3.5}));
    clearance->validity()->newFeatureId(externalRoadReference, Validity::Negative);

    auto speed = restrictions->newAttribute("speed");
    requireExpectedOk(speed->addField("value", int64_t{30}));
    speed->validity()->newAttrPointIndexRange(
        attrPointSequence,
        1,
        2,
        Validity::Positive);

    auto relation = tile->newRelation(
        "connectedTo",
        tile->newFeatureId(
            "Road",
            {
                {"tileId", static_cast<int64_t>(77)},
                {"regionId", "DE.BY%"},
                {"roadId", 9},
            },
            "ValidationMap"));
    relation->setSourceDataReferences(makeSourceDataRefs(
        *tile,
        {{70, 8, "rules-src", "relation"}}));
    relation->sourceValidity()->newRange(
        Validity::RelativeLengthOffset,
        0.25,
        0.75,
        "ADAS",
        Validity::Positive);
    relation->targetValidity()->newPoint(
        Point{11.32, 48.015, 0.0},
        std::nullopt,
        Validity::Negative);
    roadA->addRelation(relation);
    REQUIRE(tile->resolve<Relation>(relation->addr())->featureRelationIndex() == uint16_t{0});

    auto relationRefEnvelope = tile->newObject(1, true);
    requireExpectedOk(relationRefEnvelope->addField("primary", tile->newRelationReference(relation)));
    requireExpectedOk(roadA->attributes()->addField("relationRefs", relationRefEnvelope));

    auto roadC = tile->newFeature("Road", {{"roadId", 11}});
    auto roadCAabb = roadC->geom()->newGeometry(GeomType::AABB, 2, true);
    roadCAabb->setAabb({11.4, 48.1, 1.0}, {0.01, 0.02, 0.5});

    auto originalJson = tile->toJson();
    REQUIRE(originalJson["features"][0]["id"] == "Road.77.DE%2EBY%25.7");
    REQUIRE(originalJson["features"][0]["geometry"]["type"] == "GeometryCollection");
    REQUIRE(
        originalJson["features"][0]["relations"][0]["target"] ==
        nlohmann::json{
            {"typeId", "Road"},
            {"id", {{"tileId", 77}, {"regionId", "DE.BY%"}, {"roadId", 9}}},
            {"mapId", "ValidationMap"},
        });
    REQUIRE(
        originalJson["features"][0]["properties"]["relationRefs"]["primary"] ==
        nlohmann::json{{"$mapgetRelation", 0}});
    REQUIRE(
        originalJson["features"][0]["properties"]["layer"]["restrictions"]["clearance"]["validity"]
                    ["featureId"] ==
        nlohmann::json{
            {"typeId", "Road"},
            {"id", {{"tileId", 77}, {"regionId", "DE.BY%"}, {"roadId", 11}}},
            {"mapId", "ValidationMap"},
        });

    auto imported = makeTile(131073, layerInfo, "StrictImportNode", "StrictImportMap");
    REQUIRE_NOTHROW(imported->fromJson(originalJson));
    REQUIRE(imported->toJson() == originalJson);
    REQUIRE(imported->find("Road.77.DE%2EBY%25.7"));
    REQUIRE(imported->find("Road.77.DE%2EBY%25.9"));
}

TEST_CASE(
    "PartitionFeatureLayer best-effort GeoJSON import shares the same pipeline",
    "[GeoJsonImport]")
{
    auto layerInfo = makeGenericLayerInfo();
    auto tile = makeTile(131073, layerInfo, "BestEffortNode");

    auto input = R"json(
    {
      "type": "FeatureCollection",
      "features": [
        {
          "type": "Feature",
          "geometry": {
            "type": "MultiLineString",
            "coordinates": [
              [[11.3, 48.0, 0.0], [11.31, 48.01, 1.0]],
              [[11.31, 48.01, 1.0], [11.32, 48.02, 2.0]]
            ]
          },
          "properties": {
            "name": "Main",
            "restrictions": {
              "turn": {
                "value": "left",
                "validity": {
                  "direction": "POSITIVE"
                }
              }
            }
          }
        }
      ]
    })json"_json;

    REQUIRE_NOTHROW(tile->fromJson(
        input,
        GeoJsonImportOptions{
            .strict_ = false,
            .fallbackFeatureType_ = "AnyFeature",
            .objectPropertiesAsAttributeLayers_ = true,
        }));

    auto output = tile->toJson();
    REQUIRE(output["features"].size() == 1);
    REQUIRE(output["features"][0]["id"] == "AnyFeature.131073.0");
    REQUIRE(output["features"][0]["geometry"]["type"] == "GeometryCollection");
    REQUIRE(output["features"][0]["properties"]["name"] == "Main");
    REQUIRE(output["features"][0]["properties"]["layer"]["restrictions"]["turn"]["value"] == "left");
    REQUIRE(
        output["features"][0]["properties"]["layer"]["restrictions"]["turn"]["validity"]["direction"] ==
        "POSITIVE");
}

TEST_CASE(
    "PartitionFeatureLayer GeoJSON import infers the sole produced feature type",
    "[GeoJsonImport]")
{
    auto layerInfo = LayerInfo::fromJson(R"json(
    {
      "layerId": "RoadLayer",
      "type": "Features",
      "featureTypes": [
        {
          "name": "Road",
          "uniqueIdCompositions": [[
            {"partId": "roadId", "datatype": "U32", "isSynthetic": true}
          ]]
        },
        {
          "name": "Target",
          "uniqueIdCompositions": [[{"partId": "targetId", "datatype": "U32"}]]
        }
      ],
      "featureModelSchema": {
        "type": "object",
        "x-mapget": {"metaType": "Feature", "featureType": "Road"}
      }
    })json"_json);
    REQUIRE(layerInfo->schemaOwner()->featureIdentities().size() == 2);
    REQUIRE(layerInfo->layerSchema()->featureTypes() == std::vector<std::string>{"Road"});
    REQUIRE_FALSE(layerInfo->layerSchema()->producesFeatureType("Target"));

    auto tile = makeTile(131073, layerInfo, "ProducedTypeImportNode");
    auto input = R"json(
    {
      "type": "FeatureCollection",
      "features": [{
        "type": "Feature",
        "geometry": null,
        "relations": [
          {"name": "target", "target": "Target.7"},
          {"name": "foreign", "target": {"mapId": "Remote", "typeId": "Target", "id": "Target.8"}}
        ]
      }]
    })json"_json;
    REQUIRE_NOTHROW(tile->fromJson(input, GeoJsonImportOptions{.strict_ = false}));

    auto output = tile->toJson();
    REQUIRE(output["features"].size() == 1);
    REQUIRE(output["features"][0]["typeId"] == "Road");
    REQUIRE(output["features"][0]["id"] == "Road.0");
    REQUIRE(output["features"][0]["relations"][0]["target"] == "Target.7");
    CHECK(output["features"][0]["relations"][1]["target"] ==
          R"json({"mapId":"Remote","typeId":"Target","id":{"targetId":8}})json"_json);
}

TEST_CASE("Foreign GeoJSON string IDs require a matching declared identity", "[GeoJsonImport]")
{
    auto tile = makeTile(131073, makeRoadLayerInfo());
    auto input = R"json({"type":"FeatureCollection","features":[{
        "type":"Feature","typeId":"Road","id":"Road.77.X.1","tileId":77,"regionId":"X","roadId":1,"geometry":null,
        "relations":[{"name":"link","target":{"mapId":"Remote","typeId":"Road","id":"Road.88.DE%2EBY.7"}}]
    }]})json"_json;
    auto& target = input["features"][0]["relations"][0]["target"];
    SECTION("Percent-encoded parts are decoded and exported by name") {
        REQUIRE_NOTHROW(tile->fromJson(input));
        CHECK(tile->toJson()["features"][0]["relations"][0]["target"] ==
              R"json({"mapId":"Remote","typeId":"Road","id":{"tileId":88,"regionId":"DE.BY","roadId":7}})json"_json);
    }
    SECTION("The type must be declared") {
        target["typeId"] = "Undeclared";
        target["id"] = "Undeclared.7";
        REQUIRE_THROWS_WITH(tile->fromJson(input),
            Catch::Matchers::ContainsSubstring("matching declared ID composition"));
    }
    SECTION("The declared type agrees with the canonical ID") {
        target["typeId"] = "Other";
        REQUIRE_THROWS_WITH(tile->fromJson(input),
            Catch::Matchers::ContainsSubstring("does not match the canonical string ID"));
    }
}

TEST_CASE("Best-effort GeoJSON import preserves valid relations and property references", "[GeoJsonImport]")
{
    auto tile = makeTile(131073, makeRoadLayerInfo());
    auto input = R"json({"type":"FeatureCollection","features":[{
        "type":"Feature","typeId":"Road","id":"Road.77.X.1","tileId":77,"regionId":"X","roadId":1,
        "geometry":{"type":"LineString","coordinates":[[11,48],[12,48]]},
        "relations":[
            {"name":"before","target":"Road.77.X.2"},
            {"name":"unknown","target":{"mapId":"Remote","typeId":"Undeclared","id":"Undeclared.3"}},
            {"name":"after","target":{"mapId":"Remote","typeId":"Road","id":"Road.77.X.3"}},
            {"name":4,"target":"Road.77.X.2"}
        ],
        "properties":{
            "name":"Surviving road",
            "links":[{"$mapgetRelation":0},{"$mapgetRelation":1},{"nested":{"$mapgetRelation":2}}],
            "layer":{"routing":{"other":{"target":{"$mapgetRelation":2}}}}
        }
    },{
        "type":"Feature","typeId":"Road","id":"Road.77.X.2","tileId":77,"regionId":"X","roadId":2,"geometry":null
    }]})json"_json;

    SECTION("Strict mode still rejects the invalid foreign target") {
        REQUIRE_THROWS_WITH(tile->fromJson(input),
            Catch::Matchers::ContainsSubstring("matching declared ID composition"));
    }
    SECTION("Strict mode propagates the original JSON type error") {
        input["features"][0]["relations"] = {{{"name", 4}, {"target", "Road.77.X.2"}}};
        REQUIRE_THROWS_AS(tile->fromJson(input), nlohmann::json::type_error);
        CHECK(tile->warnings().empty());
    }
    SECTION("Best-effort mode skips bad relations and retains both features") {
        REQUIRE_NOTHROW(tile->fromJson(input, {.strict_ = false}));
        REQUIRE(tile->warnings().size() == 2);
        CHECK_THAT(tile->warnings()[0], Catch::Matchers::ContainsSubstring(
            "Skipped relation 1 'unknown' on feature 'Road.77.X.1'"));
        CHECK_THAT(tile->warnings()[1], Catch::Matchers::ContainsSubstring(
            "Skipped relation 3 '' on feature 'Road.77.X.1'"));
        auto output = tile->toJson();
        REQUIRE(output["features"].size() == 2);
        auto const& feature = output["features"][0];
        REQUIRE(feature["geometry"]["type"] == "LineString");
        REQUIRE(feature["relations"].size() == 2);
        CHECK(feature["relations"][0]["target"] == "Road.77.X.2");
        CHECK(feature["relations"][1]["target"] ==
            R"json({"mapId":"Remote","typeId":"Road","id":{"tileId":77,"regionId":"X","roadId":3}})json"_json);
        CHECK(feature["properties"]["name"] == "Surviving road");
        CHECK(feature["properties"]["links"] ==
            R"json([{"$mapgetRelation":0},null,{"nested":{"$mapgetRelation":1}}])json"_json);
        CHECK(feature["properties"]["layer"]["routing"]["other"]["target"] ==
            R"json({"$mapgetRelation":1})json"_json);
    }
}

TEST_CASE(
    "PartitionFeatureLayer GeoJSON import accepts attributes as properties alias",
    "[GeoJsonImport]")
{
    auto layerInfo = makeGenericLayerInfo();
    auto tile = makeTile(131073, layerInfo, "AttributesAliasNode");

    auto input = R"json(
    {
      "type": "FeatureCollection",
      "features": [
        {
          "type": "Feature",
          "id": "AnyFeature.131073.0",
          "typeId": "AnyFeature",
          "tileId": 131073,
          "featureIndex": 0,
          "geometry": null,
          "attributes": {
            "name": "Alias Road"
          }
        }
      ]
    })json"_json;

    REQUIRE_NOTHROW(tile->fromJson(input));

    auto output = tile->toJson();
    REQUIRE(output["features"][0].contains("properties"));
    REQUIRE_FALSE(output["features"][0].contains("attributes"));
    REQUIRE(output["features"][0]["properties"]["name"] == "Alias Road");
}

TEST_CASE(
    "PartitionFeatureLayer GeoJSON import preserves polygon holes",
    "[GeoJsonImport][Polygon]")
{
    auto layerInfo = makeGenericLayerInfo();
    auto tile = makeTile(131073, layerInfo, "PolygonHoleNode");

    auto input = R"json(
    {
      "type": "FeatureCollection",
      "geometryAnchor": [0.0, 0.0, 0.0],
      "features": [
        {
          "type": "Feature",
          "id": "AnyFeature.131073.0",
          "typeId": "AnyFeature",
          "tileId": 131073,
          "featureIndex": 0,
          "geometry": {
            "type": "Polygon",
            "coordinates": [
              [[0.0, 0.0, 0.0], [4.0, 0.0, 0.0], [4.0, 4.0, 0.0], [0.0, 4.0, 0.0], [0.0, 0.0, 0.0]],
              [[1.0, 1.0, 0.0], [1.0, 3.0, 0.0], [3.0, 3.0, 0.0], [3.0, 1.0, 0.0], [1.0, 1.0, 0.0]]
            ]
          },
          "properties": {}
        }
      ]
    })json"_json;

    REQUIRE_NOTHROW(tile->fromJson(
        input,
        GeoJsonImportOptions{
            .strict_ = true,
            .fallbackFeatureType_ = "AnyFeature",
            .objectPropertiesAsAttributeLayers_ = true,
        }));

    auto feature = tile->find("AnyFeature.131073.0");
    REQUIRE(feature);
    model_ptr<Geometry> geometry;
    feature->geomOrNull()->forEachGeometry([&](model_ptr<Geometry> const& candidate) {
        if (candidate->geomType() != GeomType::Polygon)
            return true;
        geometry = candidate;
        return false;
    });
    REQUIRE(geometry);
    REQUIRE(geometry->numPolygonRings() == 2);
    REQUIRE(geometry->polygonRingStart(0) == 0);
    REQUIRE(geometry->polygonRingStart(1) == 5);

    auto output = tile->toJson();
    auto const& coordinates = output["features"][0]["geometry"]["coordinates"];
    REQUIRE(coordinates.size() == 2);
    REQUIRE(coordinates[0].size() == 5);
    REQUIRE(coordinates[1].size() == 5);
    REQUIRE(coordinates == input["features"][0]["geometry"]["coordinates"]);

    std::stringstream tileBytes;
    tile->write(tileBytes);
    auto const serializedTile = tileBytes.str();
    auto roundtrippedTile = std::make_shared<PartitionFeatureLayer>(
        std::vector<uint8_t>(serializedTile.begin(), serializedTile.end()),
        [&](auto&& mapId, auto&& layerId)
        {
            REQUIRE(mapId == "GeoJsonImportMap");
            REQUIRE(layerId == "GeoJsonAny");
            return layerInfo;
        },
        [&](auto&& stringPoolId)
        {
            REQUIRE(stringPoolId == "PolygonHoleNode");
            return tile->strings();
        });

    auto roundtrippedFeature = roundtrippedTile->find("AnyFeature.131073.0");
    REQUIRE(roundtrippedFeature);
    model_ptr<Geometry> roundtrippedGeometry;
    roundtrippedFeature->geomOrNull()->forEachGeometry([&](model_ptr<Geometry> const& candidate) {
        if (candidate->geomType() != GeomType::Polygon)
            return true;
        roundtrippedGeometry = candidate;
        return false;
    });
    REQUIRE(roundtrippedGeometry);
    REQUIRE(roundtrippedGeometry->numPolygonRings() == 2);
    REQUIRE(roundtrippedGeometry->polygonRingStart(0) == 0);
    REQUIRE(roundtrippedGeometry->polygonRingStart(1) == 5);
    REQUIRE(roundtrippedTile->toJson()["features"][0]["geometry"]["coordinates"] == coordinates);
}

TEST_CASE("Large sanitized GeoJSON fixture roundtrips", "[GeoJsonImport][Fixture]")
{
    auto layerInfoJson = loadJsonFixture("large-geojson-featureset.layer-info.json");
    auto featureCollectionJson = loadJsonFixture("large-geojson-featureset.feature-collection.json");
    auto layerInfo = LayerInfo::fromJson(layerInfoJson);

    REQUIRE(featureCollectionJson.at("mapgetLayerId").get<std::string>() == layerInfo->layerId_);
    REQUIRE(featureCollectionJson.at("features").size() >= 64);

    auto tile = makeTile(
        featureCollectionJson.at("mapgetTileId").get<int32_t>(),
        layerInfo,
        "FixtureImportNode",
        featureCollectionJson.at("mapId").get<std::string>());

    REQUIRE_NOTHROW(tile->fromJson(featureCollectionJson));

    auto roundTrip = tile->toJson();
    std::vector<std::string> errors;
    auto const matches = compareJsonWithTolerance(
        featureCollectionJson,
        roundTrip,
        1e-5,
        &errors);
    INFO(nlohmann::json::diff(featureCollectionJson, roundTrip).dump());
    INFO(formatJsonComparisonErrors(errors));
    REQUIRE(matches);

    REQUIRE(tile->find("Entry.131073.group%2E00%25.0"));
    REQUIRE(tile->find("Entry.131073.group%2E00%25.71"));
}

TEST_CASE("Strict feature JSON preserves and validates diagnostics", "[GeoJsonImport][warnings]")
{
    auto info = makeRoadLayerInfo();
    auto original = makeTile(131073, info);
    original->addWarning("duplicate Road.7");
    original->setError("temporary outage");
    auto json = original->toJson();
    auto imported = makeTile(131073, info);
    imported->fromJson(json);
    REQUIRE(imported->warnings() == original->warnings());
    REQUIRE(imported->error() == original->error());
    for (auto invalid : {nlohmann::json("bad"), nlohmann::json::array({1})}) {
        auto broken = json;
        broken["warnings"] = invalid;
        REQUIRE_THROWS(makeTile(131073, info)->fromJson(broken));
    }
}

TEST_CASE("Nested GeoJSON references bind to stored slots of each occurrence", "[GeoJsonImport]")
{
    auto info = makeGenericLayerInfo();
    auto first = R"json({
      "_multimap":true,
      "aBefore":[{"_multimap":true,
                  "links":[{"$mapgetValidity":0},[{"$mapgetValidity":0}]],
                  "relation":[{"$mapgetRelation":0}], "sequence":[{"$mapgetAttrPointSequence":0}],
                  "blob":[{"_bytes":true,"hex":"41","number":65}]}, 7],
      "validity":[{"tag":"inserted","attrPointIndex":{"sequence":{"$mapgetAttrPointSequence":0},"index":1}}],
      "zAfter":[[{"$mapgetValidity":0}]]
    })json"_json;
    auto second = first;
    second["validity"][0] = R"({"tag":"end","offsetType":"BufferOffset","point":1})"_json;
    auto input = profileDocument(nlohmann::json::array({first, second}));
    input["attrPointSequences"] = R"([{"id":0,"featureId":"AnyFeature.131073.0","geometryIndex":0,
                                      "attrPoints":[{"index":1,"point":[0.5,0]}]}])"_json;
    input["features"][0]["relations"] = R"([{"name":"self","target":"AnyFeature.131073.0"}])"_json;

    auto tile = makeTile(131073, info);
    tile->fromJson(input);
    auto profiles = storedProfiles(*tile);
    REQUIRE(profiles.size() == 2);
    for (size_t i = 0; i < profiles.size(); ++i) {
        auto const& attribute = profiles[i];
        auto list = attribute->validityOrNull();
        REQUIRE(list);
        REQUIRE(list->size() == 1);
        auto mixed = attribute->get(tile->strings()->get("aBefore"));
        auto sequence = tile->resolve<AttrPointSequenceReference>(
            *mixed->get(tile->strings()->get("sequence")));
        REQUIRE(sequence->sequence()->addr() == tile->attrPointSequenceAt(0)->addr());
        auto relation =
            tile->resolve<RelationReference>(*mixed->get(tile->strings()->get("relation")));
        REQUIRE(relation->relation()->featureRelationIndex() == 0);
        for (auto node :
             {mixed->get(tile->strings()->get("links")),
              attribute->get(tile->strings()->get("zAfter"))->at(0)})
        {
            auto ref = tile->resolve<ValidityReference>(*node);
            REQUIRE(ref->index() == 0);
            REQUIRE(ref->validity()->addr() == list->at(0)->addr());
            REQUIRE(ref->validity()->tag() == (i == 0 ? "inserted" : "end"));
            REQUIRE(ref->validity()->direction() == Validity::Empty);
        }
    }
    auto const json = tile->toJson();
    REQUIRE(
        json.at("features").at(0).at("properties").at("layer").at("measurements").at("profile") ==
        nlohmann::json::array({first, second}));
}

TEST_CASE(
    "GeoJSON validity tokens reject invalid numbers, owners and missing slots",
    "[GeoJsonImport]")
{
    auto info = makeGenericLayerInfo();
    auto profile = R"({"a":[{"link":{"$mapgetValidity":0}}],"validity":{"direction":"NONE"}})"_json;
    for (nlohmann::json bad : std::vector<nlohmann::json>{
             -1,
             0.0,
             0.5,
             true,
             nullptr,
             "0",
             1,
             uint64_t{1} << 32,
             std::numeric_limits<uint64_t>::max()})
    {
        CAPTURE(bad);
        auto broken = profile;
        broken["a"][0]["link"]["$mapgetValidity"] = bad;
        REQUIRE_THROWS(makeTile(131073, info)->fromJson(profileDocument(broken)));
    }
    for (auto absent : {nlohmann::json::object(), R"({"validity":[]})"_json}) {
        absent["a"] = profile.at("a");
        REQUIRE_THROWS(makeTile(131073, info)
                           ->fromJson(profileDocument(nlohmann::json::array({profile, absent}))));
    }
    for (auto const& options :
         {GeoJsonImportOptions{},
          GeoJsonImportOptions{.strict_ = false, .objectPropertiesAsAttributeLayers_ = true}})
    {
        auto broken = profileDocument(profile);
        broken["features"][0]["properties"]["link"] = R"({"$mapgetValidity":0})"_json;
        REQUIRE_THROWS(makeTile(131073, info)->fromJson(broken, options));
    }
    auto outside = profileDocument(profile);
    outside["features"][0]["relations"] = R"([{"name":"self","target":"AnyFeature.131073.0",
                                              "sourceValidity":{"$mapgetValidity":0}}])"_json;
    REQUIRE_THROWS(makeTile(131073, info)->fromJson(outside));
    for (auto tag : std::vector<nlohmann::json>{true, 12, nullptr, ""}) {
        auto broken = profile;
        broken["validity"]["tag"] = tag;
        REQUIRE_THROWS(makeTile(131073, info)->fromJson(profileDocument(broken)));
    }
    auto ordinary = profileDocument(profile);
    auto& properties = ordinary["features"][0]["properties"];
    properties["link"] = R"({"$mapgetValidity":99,"label":"ordinary object"})"_json;
    auto tile = makeTile(131073, info);
    tile->fromJson(ordinary);
    REQUIRE(tile->toJson()["features"][0]["properties"]["link"] == properties["link"]);
}

TEST_CASE("GeoJSON reimport strips only regenerated markers", "[GeoJsonImport]")
{
    auto info = profileSchema(PointSeries::Position::Kind::Dense);
    auto profile = R"({"records":[10,20]})"_json;
    size_t storedCount = 0;
    SECTION("Marker-only export means omitted assignment")
    {
        REQUIRE_FALSE(profile.contains("validity"));
    }
    SECTION("Explicit empty assignment is exported as NONE before the markers")
    {
        profile["validity"] = nlohmann::json::array();
        storedCount = 1;
    }
    SECTION("Same-tag stored points stay addressable before the derived suffix")
    {
        profile["aRef"] = R"({"$mapgetValidity":0})"_json;
        profile["validity"] = R"({"tag":"sample","offsetType":"BufferOffset","point":1})"_json;
        storedCount = 1;
    }

    auto original = makeTile(131073, info);
    original->fromJson(profileDocument(profile));
    auto exported = original->toJson();
    auto& payload = exported["features"][0]["properties"]["layer"]["measurements"]["profile"];
    auto const& entries = payload.at("validity");
    REQUIRE(entries.size() == storedCount + 2);
    REQUIRE(entries.at(storedCount).at("tag") == "sample");
    REQUIRE_FALSE(entries.at(storedCount).contains("direction"));

    auto imported = makeTile(131073, info);
    imported->fromJson(exported);
    auto attributes = storedProfiles(*imported);
    REQUIRE(attributes.size() == 1);
    auto stored = attributes.front()->validityOrNull();
    if (!storedCount) {
        REQUIRE_FALSE(stored);
    }
    else {
        REQUIRE(stored);
        REQUIRE(stored->size() == storedCount);
        if (profile.contains("aRef")) {
            auto ref = imported->resolve<ValidityReference>(
                *attributes.front()->get(imported->strings()->get("aRef")));
            REQUIRE(ref->validity()->tag() == "sample");
            REQUIRE(ref->validity()->addr() == stored->at(0)->addr());
        }
        else {
            REQUIRE(imported->resolve<Validity>(*stored->at(0))->direction() == Validity::None);
        }
    }
    REQUIRE(imported->toJson() == exported);

    // Without this use-site declaration the JSON positions are real stored annotations.
    auto plain = makeTile(131073, makeGenericLayerInfo());
    plain->fromJson(exported);
    auto plainProfiles = storedProfiles(*plain);
    REQUIRE(plainProfiles.size() == 1);
    auto retained = plainProfiles.front()->validityOrNull();
    REQUIRE(retained);
    REQUIRE(retained->size() == entries.size());
    REQUIRE(plain->resolve<Validity>(*retained->at(storedCount))->tag() == "sample");

    payload["bad"] = {{"$mapgetValidity", storedCount}};
    REQUIRE_THROWS(makeTile(131073, info)->fromJson(exported));
}

TEST_CASE(
    "Skipping a relation preserves occurrence-local validity links and regenerated markers",
    "[GeoJsonImport]")
{
    auto info = profileSchema(PointSeries::Position::Kind::Dense);
    auto original = makeTile(131073, info);
    original->fromJson(profileDocument(R"({
        "records":[10,20],
        "slot":{"$mapgetValidity":0},
        "validity":{"tag":"sample","offsetType":"BufferOffset","point":1}
    })"_json));
    auto document = original->toJson();
    auto& feature = document.at("features").at(0);
    feature["relations"] = R"([
        {"name":"invalid","target":{"mapId":"Remote","typeId":"Unknown","id":"Unknown.3"}},
        {"name":"self","target":"AnyFeature.131073.0"}
    ])"_json;
    auto& profile = feature.at("properties").at("layer").at("measurements").at("profile");
    profile["links"] = R"([{"$mapgetRelation":0},{"$mapgetRelation":1}])"_json;
    REQUIRE_THROWS(makeTile(131073, info)->fromJson(document));

    auto imported = makeTile(131073, info);
    imported->fromJson(document, {.strict_ = false});
    REQUIRE(imported->warnings().size() == 1);
    auto profiles = storedProfiles(*imported);
    REQUIRE(profiles.size() == 1);
    auto const& occurrence = profiles.front();
    auto stored = occurrence->validityOrNull();
    REQUIRE(stored);
    REQUIRE(stored->size() == 1);
    auto slot =
        imported->resolve<ValidityReference>(*occurrence->get(imported->strings()->get("slot")));
    CHECK(slot->validity()->addr() == stored->at(0)->addr());
    auto exported = imported->toJson().at("features").at(0);
    REQUIRE(exported.at("relations").size() == 1);
    CHECK(exported.at("relations").at(0).at("name") == "self");
    auto const& copy = exported.at("properties").at("layer").at("measurements").at("profile");
    CHECK(copy.at("links") == R"([null,{"$mapgetRelation":0}])"_json);
    CHECK(copy.at("slot") == profile.at("slot"));
    REQUIRE(copy.at("validity").size() == 3);
    CHECK(copy.at("validity") == profile.at("validity"));
}

TEST_CASE("TaggedValidity GeoJSON positions are inputs, not disposable markers", "[GeoJsonImport]")
{
    auto info = profileSchema(PointSeries::Position::Kind::TaggedValidity);
    auto tile = makeTile(131073, info);
    auto profile = R"({
      "records":[10,20], "link":{"$mapgetValidity":1},
      "validity":[{"tag":"sample","offsetType":"BufferOffset","point":0},
                  {"tag":"sample","offsetType":"BufferOffset","point":1}]
    })"_json;
    tile->fromJson(profileDocument(profile));
    auto attributes = storedProfiles(*tile);
    REQUIRE(attributes.size() == 1);
    auto attr = attributes.front();
    REQUIRE(attr->validityOrNull());
    REQUIRE(attr->validityOrNull()->size() == 2);
    auto ref = tile->resolve<ValidityReference>(*attr->get(tile->strings()->get("link")));
    REQUIRE(ref->index() == 1);
    REQUIRE(ref->validity()->tag() == "sample");
    REQUIRE(ref->validity()->offsetPoint()->x == 1.);
}

TEST_CASE(
    "GeoJSON retains absent and explicitly empty validity without a marker suffix",
    "[GeoJsonImport]")
{
    auto info = profileSchema(PointSeries::Position::Kind::Dense);
    auto profiles =
        R"([{},{"validity":[]},{"validity":{"tag":"sample","offsetType":"BufferOffset","point":0}}])"_json;
    auto tile = makeTile(131073, info);
    tile->fromJson(profileDocument(profiles));
    auto attrs = storedProfiles(*tile);
    REQUIRE(attrs.size() == 3);
    REQUIRE_FALSE(attrs[0]->validityOrNull());
    REQUIRE(attrs[1]->validityOrNull());
    REQUIRE(attrs[1]->validityOrNull()->size() == 0);
    REQUIRE(attrs[2]->validityOrNull());
    REQUIRE(attrs[2]->validityOrNull()->size() == 1);
    REQUIRE(
        tile->toJson()["features"][0]["properties"]["layer"]["measurements"]["profile"] ==
        profiles);
}
