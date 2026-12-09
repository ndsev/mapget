# Measurements on original geometry vertices

To read curvature on a lane, open the lane's geometry in the inspector and select
a vertex. Expand **curvature** to see the readings that apply there. At a fork,
two connecting lanes can have the same curvature: each reading has its own
source record and can identify the connecting feature in `continuation`.

A datasource describes how to read an attribute along a particular feature
geometry with a **point series**. Use the [schema explorer](#finding-a-point-series-declaration)
to find the series your map provides. Use a [shape-point filter](#filtering-and-inspection)
to retrieve either the vertices or the individual readings.

## Where a DrivePath stores its speeds

Consider `DrivePath.545555028.4` in the NDS.Live `ShapePoints` sample. Its line
has three vertices: start, midpoint and end. Its `DRIVING_SPEED` attribute
applies to the middle third. To find the speed at a vertex, mapget uses three
pieces of data:

| Look here | What you find |
| --- | --- |
| Feature in the tile | The line and its attachment to `DRIVING_SPEED` in `DrivePathAttributeLayer`. |
| Attribute in the tile | One assignment from ⅓ to ⅔ of the line. In `attributeValue.drivingSpeed.speedPoints`, record 0 gives 80 km/h at 0% and record 1 gives 60 km/h at 100%. |
| Declaration in the DrivePath layer schema | The record path, percentage encoding, speed fields, linear sampling rule and marker tag `drivepath-speed-point`. |

**Select the middle vertex.** The assignment covers this vertex. Interpolation
gives **70 km/h**: both records appear under `contributors`, each with weight
0.5. Neither end vertex has an applicable speed because both are outside the
assignment.

**Open the attribute's validities.** The first entry is the stored assignment.
The next two mark the individual speed records on the line. Selecting either
marker shows its original reading. In C++, `attribute->validityOrNull()` gives
the one stored entry; `attribute->validityView(feature, "DrivePathAttributeLayer")`
gives all three. The view constructs the point-shaped validities on demand
and tags each one `drivepath-speed-point`. It uses the supplied feature's line:
two paths can share the records and still place the markers on their own geometry.
Use `Validity::computeGeometry()` to resolve the selected validity on that line.
See the [attribute validity API][attr-api].

## Finding a point-series declaration

1. Open **Status → Schemas**, choose **Explore** on your map's schema and select
   the layer and feature in the navigator.
2. Open **Point measurements → Browse … point series**. Find the attribute
   and geometry you want. For example, the Sample Munich Road schema declares
   `CURVATURE` on both `AdasRoadGeometryLayer` (`centerline`) and
   `AdasRoadLayer` (`ADAS`). Its Lane layer declares no series.
3. Expand a row to read the record paths, position, sampling rule and output
   fields. Open a named codec to look up a raw code. In **Find in root**,
   search for an output such as `curvature`, or for `pointMeasurements` to
   list declarations. The explorer reads the schema; raw fields with similar
   names appear separately in the type results.

For the same information over HTTP, use the [schema explorer API](mapget-api.md#get-schemas-and-get-schemainspect).
To inspect a full layer declaration in Python, [retrieve the map's exact schema][python-schema]
and call `schema.layer("DrivePath").to_json_schema()`; in C++ use
`schema->layer("DrivePath")->toJsonSchema()`. The layer's `x-mapget.pointMeasurements`
contains the `series` array and the named `codecs` table when provided.

With the NDS.Live schema generator installed, this command prints the
`DRIVING_SPEED` declarations for its latest supported DrivePath layout:

```sh
generate-live-featuremodel-schema --layer DrivePath |
  jq '."x-mapget".pointMeasurements.series[] | select(.attribute == "DRIVING_SPEED")'
```

In the percentage-based layout, look for `records` pointing to
`attributeValue.drivingSpeed.speedPoints`, `position.kind: fraction`,
`sampling: linear` and `markerTag: drivepath-speed-point`. Use the artifact
advertised by your datasource to check the layout of its version.

## Declaring a series

Bind the stored attribute payload with `LayerSchema::bindAttribute()`. Then
describe how to read it on this feature, attribute layer and geometry. Register
each named decoder with `addPointCodec()` and the series with `addPointSeries()`
before calling `MapSchema::finalize()`. Another use of the same payload can
name a different geometry or expose different readings.

The [C++ example (`Profile`)][profile] binds a `SPEED` attribute whose records
are at `attributeValue.records`. It reads each fraction from `position` and
`bits` and exposes the stored `speed` as `normalSpeed` in km/h.

Choose a position that matches the source: dense records follow original vertex
order; sparse records can supply vertex indices; fractions use the producer's
line measure. On a bent line, measuring segment lengths in longitude/latitude
degrees and measuring them in geographic metres can place the same fraction
at different locations. For parallel columns, supply equally long arrays.
For a shared profile with per-feature branches, give the target and record
paths in the [PointSeries declaration][series-api]. The [layer schema API][layer-api]
defines how to register it.

<a id="coverage-is-not-sampling"></a>

### Coverage and sampling

If an attribute marker is visible but a vertex has no reading, check its
assignment. The untagged stored validities select the covered vertices. A
short range can fall between vertices. For a series with
`omittedValidityCovers_`, omitting the assignment covers the whole geometry;
an explicit empty list covers zero vertices. Overlapping ranges on the same
attachment yield one occurrence with backlinks to the matching validities.

At a covered vertex, exact sampling exposes each matching record. Linear
sampling combines the bracketing numeric readings from one alternative and
reports their paths and weights. For index-based anchors, the weights follow
distance along the path. Measurements can also have a status, such as a named
special value; check the status when the reading has no numeric value.

To display a record position as a validity, give the series a `markerTag_`. For
positions already stored as tagged validities, choose
`Position::Kind::TaggedValidity`: record N pairs with the Nth stored validity
bearing that tag. Use the ordinal returned by `Attribute::appendTaggedValidities()`
for a stored property link. Use `markerSample()` to follow a derived marker to
its record. See [validity and property links][validity-api].

## Filtering and inspection

Choose the result that your application needs:

| Filter scope | One result represents |
| --- | --- |
| `attribute` | An attribute and its selected public validity; in the example, use it to inspect the two speed markers. |
| `shapepoint` | An original geometry vertex, including vertices with no measurements. Use it to draw the line's vertices or compare attributes at one point. |
| `shapepoint-attribute` | One reading of a declared field at a vertex. Use it to pick each curvature reading at a fork, including equal-valued readings. |

See the [filter request examples](mapget-api.md#shape-point-contexts) for the
selectors and returned fields. At a vertex, for example,
`$attributes.LaneAdasLayerWithGeo.CURVATURE.*.curvature` reads the values.
On each such occurrence, `$samples.curvature.*` supplies the candidates and
their contributors. An interpolated value is one candidate with two contributors.

In C++, open a geometry once with `auto range = feature->shapePoints(geometryOrdinal);`
and call `range.at(pointIndex)` for each original vertex you need. The returned
optional view keeps the feature snapshot and the range's shared indexes alive;
you can keep the view after the range leaves scope. For a picked reading,
`forEachSample()` gives the occurrence, field and candidate index. Follow
`contributors[*].path` from the occurrence's stored attribute to its raw record.
See the [shape-point API][point-api] and [subset pick identity](mapget-model.md#subset-layers).

[attr-api]: https://github.com/ndsev/mapget/blob/85ed06de1e97b1f406c1b89fbb023f6e52a83676/libs/model/include/mapget/model/attr.h
[python-schema]: https://github.com/ndsev/mapget/blob/85ed06de1e97b1f406c1b89fbb023f6e52a83676/docs/mapget-python-schema.md#retrieval-and-binary
[profile]: https://github.com/ndsev/mapget/blob/85ed06de1e97b1f406c1b89fbb023f6e52a83676/test/unit/test-attribute-validity-view.cpp
[series-api]: https://github.com/ndsev/mapget/blob/85ed06de1e97b1f406c1b89fbb023f6e52a83676/libs/model/include/mapget/model/pointseries.h
[layer-api]: https://github.com/ndsev/mapget/blob/85ed06de1e97b1f406c1b89fbb023f6e52a83676/libs/model/include/mapget/model/layerschema.h
[validity-api]: https://github.com/ndsev/mapget/blob/85ed06de1e97b1f406c1b89fbb023f6e52a83676/libs/model/include/mapget/model/validity.h
[point-api]: https://github.com/ndsev/mapget/blob/85ed06de1e97b1f406c1b89fbb023f6e52a83676/libs/model/include/mapget/model/shapepoint.h
