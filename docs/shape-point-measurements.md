# Measurements on original geometry vertices

Use a point series when an attribute records values at positions along a feature's
geometry. Its [PointSeries declaration](../libs/model/include/mapget/model/pointseries.h) tells
mapget how to read those records and obtain a value at an original vertex. It can also make each source position
individually inspectable through the attribute's public `validity` field.
Original vertices are available for filtering, picking and inspection on features
with or without point-series declarations.

If you're **using a map**, start with [finding a declaration in the schema explorer](#finding-a-point-series-declaration)
and [reading it in a filter or inspector](#filtering-and-inspection). You do not need to
decode the source records yourself. If you're **writing a datasource**, follow the
DrivePath example below and [declare the series](#declaring-a-series) on the attribute's
use in the layer schema, not on each tile.

## Where a DrivePath stores its speeds

In the NDS.Live `ShapePoints` fixture, `DrivePath.545555028.4` has three vertices
at the start, halfway along the path and at the end. Its `DRIVING_SPEED` attribute
applies to the middle third of the path.

| Where | What is stored |
| --- | --- |
| Feature in the tile | The line geometry and a reference to the attribute through its `DrivePathAttributeLayer`. |
| `DRIVING_SPEED` attribute in the tile | One validity range from ⅓ to ⅔ of the line. The array `attributeValue.drivingSpeed.speedPoints` holds two records, 80 km/h at 0% and 60 km/h at 100%. |
| DrivePath layer schema | A point-series declaration for this use of `DRIVING_SPEED`. It locates the records, gives the percentage encoding and speed fields, requests linear interpolation, and sets `markerTag` to `drivepath-speed-point`. |

**Inspect the middle vertex.** The stored range covers it. Mapget reads the two
speed records and interpolates **70 km/h**. The first and last vertices fall
outside the range and therefore have no applicable speed.

**Inspect the attribute.** `attribute->validityOrNull()` returns a list with
**one entry**, the stored range. `attribute->validityView(feature, "DrivePathAttributeLayer")`
presents **three entries**. It returns the range first, then exposes each record's
position as a temporary point-shaped `Validity` tagged `drivepath-speed-point`. Selecting
either of those entries reveals its original speed and source record. The tag
belongs to the `Validity`. The datasource writes the speed records once, and
`AttributeValidityView` constructs their public validities when requested.

The feature supplies the geometry on which to locate a relative position.
`Validity::computeGeometry()` resolves the location of an existing validity.
The point-series declaration identifies which record supplies that position and
where to read its `normalSpeed`.
Two features can share speed records and use their own lines to locate the readings.
The [attribute API](../libs/model/include/mapget/model/attr.h) shows the calls for
selecting one marker. The [native marker test](../test/unit/test-attribute-validity-view.cpp)
checks the returned coordinates, reading, source-record path and unchanged tile bytes.

## Finding a point-series declaration

A declaration belongs to a use of an attribute on a feature. For driving speed,
the identifying names are `DrivePath` (feature type), `DrivePathAttributeLayer`
(attribute layer) and `DRIVING_SPEED` (attribute). The raw type of `speedPoints`
describes the fields of a speed record. The **layer schema** holds the additional
declaration that says how to locate each record on this feature and sample its values.

In the status UI, open **Schemas → Explore**, select the layer and feature in
the left navigator, then **Point measurements → Browse … point series**. Expand
the row for the attribute **and geometry** you want. Its source paths, sampling
rule, outputs, units and any named codec are available without loading a tile.
For example, the Sample Munich Road schema declares `CURVATURE` once for
`AdasRoadGeometryLayer` on `centerline` and once for `AdasRoadLayer` on `ADAS`.
The Lane layer in that same artifact declares no point series. In **Find in
root**, `pointMeasurements` finds the use-site declarations, not similarly named
raw fields. See the [schema explorer API](mapget-api.md#get-schemas-and-get-schemainspect)
for the equivalent HTTP queries.

For a running datasource, retrieve its [exact schema](mapget-python-schema.md#retrieval-and-binary)
with a matching mapget reader. In Python, `schema.layer("DrivePath").to_json_schema()`
returns the layer document. In C++, use `schema->layer("DrivePath")->toJsonSchema()`.
The layer's top-level `x-mapget.pointMeasurements.series` array contains the declarations.
Its sibling `codecs` object contains their named decoders. Layers without point
declarations or codecs omit `pointMeasurements`.

The schema generator in an NDS.Live build also lets you inspect the latest
DrivePath declaration supported by that build.

```sh
generate-live-featuremodel-schema --layer DrivePath |
  jq '."x-mapget".pointMeasurements.series[] | select(.attribute == "DRIVING_SPEED")'
```

In the percentage-based layout, `records` points to
`attributeValue.drivingSpeed.speedPoints`, `position.kind` is `fraction`,
`sampling` is `linear` and `markerTag` is `drivepath-speed-point`. A running
datasource publishes the layout for its own data version.

## Declaring a series

Start with the existing attribute payload. Bind it to the feature and attribute layer with
`LayerSchema::bindAttribute()`, register any named codec with `addPointCodec()`, then call
`addPointSeries()` before `MapSchema::finalize()`. The series names that particular
feature, attribute layer, attribute and geometry. Two uses of the same payload can
therefore sample different lines. [Layer schema API](../libs/model/include/mapget/model/layerschema.h)

The `Profile` constructor is a runnable C++ example. It binds a `SPEED` attribute,
locates the records at `attributeValue.records`, decodes their fractions from `position`
and `bits`, and exposes the stored `speed` as `normalSpeed` in km/h. The tests below
the constructor create real tiles and read the results through the public API.
[Producer and reader example](../test/unit/test-attribute-validity-view.cpp)

Choose the position encoding used by the source records. Dense arrays use geometry
order, sparse arrays can carry a vertex index, and fractions and distances use the
geometry measure declared by the producer. For parallel columns, the column lengths
must agree. For a profile shared by several paths, use `branches_` and its target and
record paths to select the records belonging to the attached feature. The declaration
documents the position encodings and path origins together. [PointSeries](../libs/model/include/mapget/model/pointseries.h)

## Coverage is not sampling

If a marker appears under an attribute but the vertex shows no value, check the
assignment first. The untagged stored validities determine which original vertices
the attribute covers. A range can fall entirely between two vertices. With no assignment,
`omittedValidityCovers_` lets a producer declare whole-geometry coverage. An explicit
empty list covers zero vertices. Multiple matching ranges on one attachment keep their
backlinks and yield one occurrence. [Coverage at a vertex](../libs/model/src/shapepoint.cpp)

For a covered vertex, exact sampling reads matching records. Linear sampling combines
two decoded readings on the same continuation and carries their raw paths and weights.
Index-keyed interpolation uses distance along the path. On a bent DrivePath, its planar
longitude/latitude percentage and a percentage of geographic length in metres can
locate different points. [Sampling and provenance](../libs/model/src/shapepoint-sampling.cpp)

When a record contains its position, `markerTag_` lets an attribute inspector show
that position as a public validity. If the datasource already stores tagged point
validities, use `Position::Kind::TaggedValidity` and supply one record per stored
validity with the matching tag, in order. A persistent property link can use the
ordinal returned by `Attribute::appendTaggedValidities()`. A derived marker's record
is reached through `markerSample()` instead. [Validity and property links](../libs/model/include/mapget/model/validity.h)

## Filtering and inspection

Open a geometry once with `auto range = feature->shapePoints(geometryOrdinal);`.
The range shares lazy indexes across its vertices; `range.at(pointIndex)` returns
an optional `ShapePointView` for one **original** vertex, not the Nth filter match.
Keeping the view is enough to inspect that vertex after the range goes out of scope.
Its query context exposes `$attributes.*` in attachment order, or a specific named
use such as `$attributes.LaneAdasLayerWithGeo.CURVATURE.*`. Read the public field for
its values, or `$samples.curvature.*` for each candidate and its contributors.
A repeated exact value remains individually selectable. An interpolated value is
one candidate with two contributors. [Shape-point API](../libs/model/include/mapget/model/shapepoint.h)

An attribute filter selects a **public validity row**. A `shapepoint` filter selects an
**original vertex**. Use `shapepoint-attribute` for a style that draws a separate glyph
for each reading. Its pick carries the vertex and a locator for the attribute occurrence,
field and candidate. The inspector can reopen that candidate with `forEachSample()`
and follow `contributors[*].path` from the stored attribute to the exact raw record.
Where the producer supplies a connection to another feature, the candidate also exposes
`continuation`. [Filter implementation](../libs/model/src/featurelayer-filter.cpp) · [Subset picks](mapget-model.md) · [Native-to-WASM fixture](mapget-dev-guide.md#original-shape-points)
