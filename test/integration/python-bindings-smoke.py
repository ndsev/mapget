#!/usr/bin/env python3

from __future__ import annotations

import json
import urllib.request
import urllib.parse

import mapget
from ndslive.math import PackedTileId


def _get_json(url: str):
    try:
        with urllib.request.urlopen(url, timeout=10) as response:
            return json.loads(response.read().decode("utf-8"))
    except urllib.error.HTTPError as error:
        raise AssertionError(error.read().decode("utf-8")) from error


def _post_json(url: str, body: dict):
    request = urllib.request.Request(
        url,
        data=json.dumps(body).encode("utf-8"),
        headers={"content-type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(request, timeout=10) as response:
        payload = response.read().decode("utf-8")
        return json.loads(payload) if payload else None


def main() -> int:
    assert hasattr(mapget, "FeatureInspectionView")
    assert hasattr(mapget.Client, "incoming_relations")
    incoming = mapget.IncomingRelationCollection.from_json(json.dumps({
        "type": "mapget.incoming.relations", "version": 2,
        "target": "Features:Map:WayLayer:65536", "featureId": "Way.1",
        "complete": True, "status": "complete", "scope": ["Features:Map:WayLayer:65536"],
        "issues": [], "snapshots": ["Features:Map:WayLayer:65536"], "relations": []
    }))
    assert incoming.complete and incoming.feature_id == "Way.1"
    assert incoming.status == mapget.IncomingRelationStatus.COMPLETE
    assert [str(key) for key in incoming.scope] == ["Features:Map:WayLayer:65536"]
    assert incoming.to_dict()["relations"] == []
    assert hasattr(mapget, "FilterRequest")
    assert hasattr(mapget, "FilterChannel")
    assert hasattr(mapget, "TileSubsetLayer")
    assert mapget.TileId is PackedTileId
    assert mapget.PackedTileId is PackedTileId
    for keyword, label in (("error_tile_ttl_ms", "Error"), ("empty_tile_ttl_ms", "Empty")):
        for invalid_ttl in (-1,):
            try:
                mapget.Service(worker_count=1, **{keyword: invalid_ttl})
            except RuntimeError as error:
                assert f"{label} tile TTL must not be negative" in str(error)
            else:
                raise AssertionError(f"Service accepted a negative {keyword}")
    no_retry_service = mapget.Service(worker_count=1, error_tile_ttl_ms=0, empty_tile_ttl_ms=0)
    del no_retry_service
    parsed_key = mapget.MapTileKey("Features:Map:WayLayer:65536")
    assert isinstance(parsed_key.tile_id, PackedTileId)
    assert parsed_key.tile_id.value == 65536

    object_id = 2**64 - 1
    partition = mapget.PartitionId.object(object_id)
    assert partition.kind == mapget.PartitionKind.OBJECT
    assert partition.object_id == object_id
    assert mapget.PartitionId.from_json(partition.to_json()) == partition
    assert json.loads(partition.to_json())["id"] == str(object_id)
    assert mapget.PartitionFeatureLayer is mapget.TileFeatureLayer
    object_key = mapget.MapPartitionKey(mapget.LayerType.FEATURES, "Map", "ObjectRoad", partition)
    assert object_key.partition_id == partition
    mapget.Request("Map", "ObjectRoad", [partition])

    point = mapget.Point
    cache_expired_calls: list[tuple[str, int]] = []
    requested_tiles: list[int] = []
    retained_incoming_rows: list[dict] = []

    def fill_feature_tile(tile: mapget.TileFeatureLayer) -> None:
        assert tile.warnings() == []
        tile.add_warning("nonfatal duplicate fixture")
        tile.add_warning("nonfatal duplicate fixture")
        assert tile.warnings() == ["nonfatal duplicate fixture"]
        assert json.loads(tile.to_service_json())["warnings"] == tile.warnings()
        tile.set_warnings([])
        assert tile.warnings() == []
        tile.add_warning("nonfatal duplicate fixture")
        tile.set_error("temporary outage")
        tile.set_error("permanent conversion error")
        tile.set_error(None)
        assert tile.legal_info() is None
        tile.set_legal_info("Source copyright and terms")
        assert tile.legal_info() == "Source copyright and terms"
        tile.set_legal_info("")
        assert tile.legal_info() == ""
        tile.set_legal_info(None)
        assert tile.legal_info() is None
        if tile.partition_id().kind == mapget.PartitionKind.OBJECT:
            assert tile.partition_id().object_id == object_id
            tile.set_geometry_anchor(point(11, 48, 0))
            tile.new_feature("Road", [("tileId", -1), ("localId", 1)]).add_point(point(11, 48, 0))
            return
        assert isinstance(tile.tile_id(), PackedTileId)
        assert tile.tile_id().value == 65536
        requested_tiles.append(tile.tile_id().value)
        feature = tile.new_feature("Way", [("wayId", 1)])
        try:
            tile.new_feature("Way", [("wayId", 1)])
        except RuntimeError as error:
            assert "Duplicate feature ID" in str(error)
        else:
            raise AssertionError("new_feature accepted a duplicate ID")

        geometry = feature.geom().new_geometry(mapget.GeomType.LINE)
        geometry.append(point(1.0, 2.0))
        geometry.append(point(2.0, 3.0))
        geometry.set_name("centerline")
        assert geometry.name() == "centerline"

        point_source_refs = tile.new_source_data_references(
            [("RawLayer", "attribute-point", mapget.SourceDataAddress(30, 6))]
        )
        sequence_source_refs = tile.new_source_data_references(
            [("RawLayer", "attribute-point-sequence", mapget.SourceDataAddress(36, 8))]
        )
        attr_point_sequence = tile.new_attr_point_sequence(feature, geometry)
        attr_point = attr_point_sequence.append_attr_point(
            1,
            point(1.5, 2.5),
            point_source_refs,
        )
        attr_point_sequence.set_source_data_references(sequence_source_refs)
        assert isinstance(attr_point, mapget.AttrPoint)
        assert attr_point.index() == 1
        assert attr_point.point() == point(1.5, 2.5)
        assert attr_point.source_data_references().to_list()[0]["qualifier"] == "attribute-point"
        plain_attr_point = attr_point_sequence.append_attr_point(2, point(1.75, 2.75))
        assert plain_attr_point.source_data_references() is None
        assert len(attr_point_sequence.attr_points()) == 2
        assert attr_point_sequence.attr_points()[0].index() == 1
        assert (
            attr_point_sequence.source_data_references().to_list()[0]["qualifier"]
            == "attribute-point-sequence"
        )
        assert attr_point_sequence.feature_id().to_string() == "Way.1"
        assert attr_point_sequence.geometry_index() == 0
        assert attr_point_sequence.attr_point_count() == 2
        assert attr_point_sequence.position_count() == 4
        assert attr_point_sequence.points(0, 3) == [
            point(1.0, 2.0),
            point(1.5, 2.5),
            point(1.75, 2.75),
            point(2.0, 3.0),
        ]
        assert attr_point_sequence.is_attr_point(1)

        rules_layer = feature.attribute_layers().new_layer("rules")
        attr = rules_layer.new_attribute("speed")
        attr.validity().new_offset_range(
            mapget.ValidityGeometryOffsetType.RELATIVE_LENGTH,
            0.1,
            0.5,
            direction=mapget.Direction.POSITIVE,
        )
        attr.add_field("value", 42)

        indexed_attr = rules_layer.new_attribute("indexed")
        indexed_attr.validity().new_attr_point_index_range(
            attr_point_sequence,
            0,
            2,
            direction=mapget.Direction.POSITIVE,
        )
        indexed_attr.add_field("value", True)

        target = tile.new_feature_id("Way", [("wayId", 2)])
        foreign = tile.new_feature_id("ForeignRoad", [("key", 9223372036854775807),
                                                      ("text", "001")], "OtherMap")
        assert foreign.type_id() == "ForeignRoad"
        assert foreign.map_id() == "OtherMap"
        assert foreign.to_dict() == {"mapId": "OtherMap", "typeId": "ForeignRoad",
                                     "id": {"key": 9223372036854775807, "text": "001"}}
        assert dict(foreign.key_value_pairs()) == {"key": 9223372036854775807, "text": "001"}
        try:
            foreign.to_string()
        except RuntimeError:
            pass
        else:
            raise AssertionError("Foreign references must not invent a canonical string")
        relation = feature.add_relation("next", target)
        relation.source_validity().new_complete()

        tile.new_feature("Way", [("wayId", 2)])
        key = "Features:Map:WayLayer:65536"
        collection = mapget.IncomingRelationCollection.from_json(json.dumps({
            "type": "mapget.incoming.relations", "version": 2,
            "target": key, "featureId": "Way.2", "complete": True, "issues": [],
            "status": "complete", "scope": [key],
            "snapshots": [key], "relations": [{"source": key, "featureId": "Way.1",
                "relationIndex": 0, "name": "next", "targetFeatureId": "Way.2"}]
        }))
        view = mapget.FeatureInspectionView(collection, [tile])
        assert view.collection().complete
        retained_incoming_rows.extend(view.incoming())

        source_refs = tile.new_source_data_references(
            [("RawLayer", "primary", mapget.SourceDataAddress(10, 20))]
        )
        feature.set_source_data_references(source_refs)

        coerced_refs = tile.new_source_data_references([
            {"layer_id": 7, "qualifier": 1, "address": 10},
            {"layerId": 8, "qualifier": 2, "address": 20},
            (9, 3, 30),
        ])
        assert coerced_refs.to_list() == [
            {"layer_id": "7", "qualifier": "1", "address": 10},
            {"layer_id": "8", "qualifier": "2", "address": 20},
            {"layer_id": "9", "qualifier": "3", "address": 30},
        ]

    def fill_source_data_tile(tile: mapget.TileSourceDataLayer) -> None:
        tile.add_warning("partial source diagnostics")
        compound = tile.new_compound(2)
        compound.set_schema_name("example.Type")
        compound.set_source_data_address(mapget.SourceDataAddress(1, 8))
        compound.add_field("answer", 42)
        tile.add_root(compound)
        assert len(tile.find_source_data(mapget.SourceDataAddress(1, 8))) == 1
        assert tile.find_source_data(mapget.SourceDataAddress(2, 1)) == []

    def locate(request: mapget.LocateRequest) -> list[mapget.LocateCandidate]:
        tile_key = mapget.MapTileKey(
            mapget.LayerType.FEATURES,
            request.map_id,
            "WayLayer",
            PackedTileId.from_tile_xy(0, 0, 0),
        )
        computed = mapget.LocateCandidate.from_feature_id_expression(
            tile_key,
            "Way",
            "select(($features.*.id), locateWayIndex)",
            {"locateWayIndex": 0},
        )
        assert computed.to_dict()["selector"] == {
            "typeId": "Way",
            "featureIdExpression": "select(($features.*.id), locateWayIndex)",
            "bindings": {"locateWayIndex": 0},
        }
        return [
            mapget.LocateCandidate(
                tile_key,
                "Way",
                "wayId == locateWayId",
                {"locateWayId": request.get_int_id_part("wayId")},
            )
        ]

    def on_cache_expired(tile_key: mapget.MapTileKey, expired_at_us: int) -> None:
        cache_expired_calls.append((tile_key.to_string(), expired_at_us))

    datasource = mapget.DataSourceServer(
        {
            "stringPoolId": "python-bindings-smoke",
            "mapId": "Map",
            "mapLabel": "Readable map",
            "layers": {
                "WayLayer": {
                    "layerLabel": "Readable roads",
                    "featureTypes": [
                        {
                            "name": "Way",
                            "uniqueIdCompositions": [[{"partId": "wayId", "datatype": "I64"}]],
                        }
                    ]
                },
                "RawLayer": {"type": "SourceData"},
                "ObjectRoad": {"partitionKind": "object", "tileAssociationLevel": 13,
                    "featureTypes": [{"name": "Road", "uniqueIdCompositions": [[
                        {"partId": "tileId", "datatype": "U64"}, {"partId": "localId", "datatype": "U32"}]]}]},
            },
        }
    )
    assert datasource.info()["mapId"] == "Map"
    assert datasource.info()["mapLabel"] == "Readable map"
    assert datasource.info()["layers"]["WayLayer"]["layerLabel"] == "Readable roads"
    datasource.on_tile_feature_request(fill_feature_tile)
    datasource.on_tile_sourcedata_request(fill_source_data_tile)
    def discover(request):
        assert request.layer_id == "ObjectRoad"
        result = mapget.ObjectDiscoveryResult()
        result.objects = [mapget.ObjectReference(object_id, [11, 48, 12, 49])]
        result.ttl_ms = 5000
        return result

    datasource.on_object_discovery_request(discover)
    datasource.on_locate_request(locate)
    datasource.on_cache_expired(on_cache_expired)

    datasource.go("127.0.0.1")
    try:
        base_url = f"http://127.0.0.1:{datasource.port()}"

        feature_tile = _get_json(f"{base_url}/tile?layer=WayLayer&tileId=65536&responseType=json")
        assert feature_tile["schemaId"] == datasource.map_schema.schema_id
        assert feature_tile["warnings"] == ["nonfatal duplicate fixture"]
        assert "error" not in feature_tile
        assert requested_tiles == [65536]
        feature = feature_tile["features"][0]
        assert feature["geometry"]["geometryName"] == "centerline"
        assert feature["relations"][0]["name"] == "next"
        assert feature["relations"][0]["sourceValidity"]["direction"] == "COMPLETE"
        assert feature["properties"]["layer"]["rules"]["speed"]["validity"]["offsetType"] == "RelativeLengthOffset"
        assert feature["properties"]["layer"]["rules"]["indexed"]["validity"] == {
            "direction": "POSITIVE",
            "attrPointIndexRange": {
                "sequence": {"$mapgetAttrPointSequence": 0},
                "start": 0,
                "end": 2,
            },
        }
        attr_point_json = feature_tile["attrPointSequences"][0]["attrPoints"][0]
        assert attr_point_json["index"] == 1
        assert attr_point_json["point"] == [1.5, 2.5, 0.0]
        assert attr_point_json["_sourceData"][0]["qualifier"] == "attribute-point"
        assert (
            feature_tile["attrPointSequences"][0]["_sourceData"][0]["qualifier"]
            == "attribute-point-sequence"
        )
        assert feature["_sourceData"][0]["qualifier"] == "primary"
        assert len(retained_incoming_rows) == 1
        assert retained_incoming_rows[0]["ordinal"] == 0
        assert retained_incoming_rows[0]["relation"].name() == "next"
        assert retained_incoming_rows[0]["source"].id().to_string() == "Way.1"

        discovery = _post_json(f"{base_url}/objects/discover", {
            "layerId": "ObjectRoad", "tileId": PackedTileId.from_tile_xy(0, 0, 13).value})
        assert discovery["objects"][0]["id"] == str(object_id)
        assert discovery["ttlMs"] == 5000
        encoded_partition = urllib.parse.quote(partition.to_json())
        object_tile = _get_json(f"{base_url}/tile?layer=ObjectRoad&partition={encoded_partition}&responseType=json")
        assert object_tile["schemaId"] == datasource.map_schema.schema_id
        assert object_tile["partition"] == {"kind": "object", "id": str(object_id)}
        assert object_tile["features"][0]["id"] == f"Road.{object_id}.1"

        source_tile = _get_json(f"{base_url}/tile?layer=RawLayer&tileId=65536&responseType=json")
        assert source_tile.pop("timestamp") > 0
        assert source_tile == {
            "type": "SourceData", "mapId": "Map", "mapgetLayerId": "RawLayer",
            "schemaId": datasource.map_schema.schema_id,
            "partition": {"kind": "tile", "id": 65536},
            "data": [{"answer": 42}], "warnings": ["partial source diagnostics"],
        }, source_tile

        locate_response = _post_json(
            f"{base_url}/locate",
            {"mapId": "Map", "typeId": "Way", "featureId": ["wayId", 1]},
        )
        assert locate_response[0]["partitionKey"] == "Features:Map:WayLayer:65536"
        assert locate_response[0]["selector"] == {
            "typeId": "Way",
            "featureFilter": "wayId == locateWayId",
            "bindings": {"locateWayId": 1},
        }

        _post_json(
            f"{base_url}/cache-expired",
            {"tileKey": "Features:Map:WayLayer:65536", "expiredAt": 123456},
        )
        assert cache_expired_calls == [("Features:Map:WayLayer:65536", 123456)]
    finally:
        datasource.stop()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
