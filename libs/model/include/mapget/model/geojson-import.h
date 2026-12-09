#pragma once

#include <optional>
#include <string>

#include <nlohmann/json_fwd.hpp>

namespace mapget
{

class PartitionFeatureLayer;

/**
 * Controls whether GeoJSON import behaves like a strict mapget roundtrip
 * reader or as a permissive adapter for generic external GeoJSON.
 */
struct GeoJsonImportOptions
{
    /** Require mapget ID fields, validate supplied partition metadata and decode
     * MultiPolygon as a triangle mesh. This covers the supported mapget profile;
     * unknown fields are not exhaustively rejected and GLTF import is unsupported.
     */
    bool strict_ = true;

    /** Feature type to assume when the GeoJSON feature does not carry `typeId`. */
    std::optional<std::string> fallbackFeatureType_;

    /**
     * In best-effort mode, treat object-valued entries under `properties`
     * or its `attributes` alias as attribute-layer payloads instead of plain
     * JSON attributes.
     */
    bool objectPropertiesAsAttributeLayers_ = false;
};

/**
 * Import into an empty layer with no ID prefix. Features and their geometry
 * establish the targets for shared sequences, relations, properties and finally
 * attribute validities. GeometryCollection expansion supports one level.
 *
 * In best-effort mode a bad relation produces a warning. A property referring
 * to it becomes null; properties referring to surviving relations keep their
 * targets even when earlier relations were skipped. Strict mode throws on a bad
 * relation. On an exception, discard the partially populated target layer.
 */
void importGeoJson(
    PartitionFeatureLayer& tile,
    nlohmann::json const& geoJson,
    GeoJsonImportOptions const& options = {});
}
