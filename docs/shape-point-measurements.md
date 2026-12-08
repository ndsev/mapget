# Measurements on original geometry vertices

Use a point series when an attribute records values at positions along a feature's
geometry. Its schema declaration tells mapget how to read the source records and
how to obtain a value at an original vertex. It can also make each source position
individually inspectable through the attribute's public `validity` field.
Original vertices are available for filtering, picking and inspection on features
with or without point-series declarations.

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

Suppose a Lane's CURVATURE attribute has an array named `records`. Each record
has an integer `point` (an original vertex index) and a `code`. The following
declaration belongs to the **use** of CURVATURE in one attribute layer, not to
the shared physical Attribute type. A different use can measure a different
geometry. First declare the typed records and bind the attribute through the
normal LayerSchema API, then register the decoder and series before finalizing:

```cpp
// Example table with two known codes. A real producer supplies its complete table.
mapget::PointSeries::Codec curvature;
curvature.tableOnly_ = true;
curvature.codes_ = {{.raw_ = 7, .value_ = -0.15296},
                    {.raw_ = 511, .value_ = 0.0}};
layer->addPointCodec("curvature-code", std::move(curvature));

mapget::PointSeries s;
s.featureType_ = "Lane";
s.attributeLayer_ = "LaneAdasLayerWithGeo";
s.attribute_ = "CURVATURE";
s.geometryName_ = "ADAS";
s.records_ = {"records"};
s.position_.kind_ = mapget::PointSeries::Position::Kind::VertexIndex;
s.position_.field_ = {"point"};
s.fields_ = {{"curvature", {"code"}, "1/m", "curvature-code"}};
layer->addPointSeries(std::move(s));
```

Paths contain literal field names. A raw value may be at a different path from
its contextual field name. MapSchema validates the source paths, numeric operands,
output types and codec references before publication.

The compact artifact contains the producer types, point declarations and the types
of decoded results and their explanations. It does **not** contain an occurrence
object and list for every attribute on every feature. On first use,
`layer->shapePointQueryType(featureName)` derives the named and enumerable
point fields from that feature's actual attribute bindings and declarations.
This also works on features with ordinary attributes and no sampled fields.
Native filtering and WASM completion use the same builder. Keep the returned
SIMFIL type: its numeric ID belongs to its own pool, not to the source MapSchema.
The native process (or one WASM module) keeps the two most recently used host
views warm **across all schemas**, not two per datasource. Active readers can
hold additional views across eviction. Dropping a source also drops its warm
ownership. Compiled point expressions can be shared by concurrent evaluations,
but the expression cache alone does not keep a point view alive.
Schema statistics count its live view types and allocated capacity
separately from the published artifact. Subset results use published schema
types, never a view-local type ID.

For scale, a native run over the 20 feature types in a 12-layer NDS.Live
schema measured roughly 0.6–18 ms to construct a cold host view, and
3.7–4.6 MB of allocated capacity per view. Those are machine- and
schema-dependent measurements, not latency guarantees or process RSS.

New point-series declarations use V10, which carries the producer-defined marker tag.
Existing V7 schemas have no declared samples. V8 and V9 schemas without a legacy
marker destination can still be read; a schema that used that destination must be
regenerated. Mapget cannot infer whether an old marker represents an ADAS measurement,
a speed anchor or another kind of location. Update native and WASM consumers together.

## Coverage is not sampling

**First** decide whether this occurrence covers this original vertex. Stored
applicability is authoritative: a named geometry, offset range, logical point
sequence, direction or host reference cannot be replaced by coordinate equality.
A range between two vertices can legitimately cover **zero** vertices.
Overlapping occurrences remain distinct; multiple matching validities of one
occurrence do not duplicate its value. Setting `omittedValidityCovers_` is a
producer statement about an **absent** validity field. An explicit empty list
never means complete coverage.

**Then** read the requested field from the local series:

| Position or storage | Meaning |
| --- | --- |
| Dense | One element per original vertex; a length mismatch is an error. |
| VertexIndex / LogicalIndex | Key by original vertex or by a sequence interleaving vertices and inserted attribute points. Insertions are not extra original vertices. |
| Fraction / Distance | Read the declared numerator and width, or scale distances into metres. A fraction is `p/(2^bits-1)`; widths may be per record or per enclosing occurrence. |
| VertexMeasure | A producer-retained, finite, strictly monotone M array, one entry per original vertex. M is not inferred from elevation or the XY chord. |
| Interval | Supply start/end paths, the axis and endpoint inclusivity. Return all covering records. |
| TaggedValidity | Pair each record with the next stored point validity bearing the declaration's tag. Other tags and assignment ranges are skipped. |
| Parallel columns | Resolve the position and value columns on `records_`. Pair by raw row ordinal, validate lengths and retain repeated positions. |

Exact sampling never snaps an off-vertex marker to an original index. Linear
sampling uses ordinary decoded values in one continuation, never crosses a
branch, never extrapolates and never invents a missing endpoint. For index-keyed
anchors, weights use distance along the declared path, not the number of intervening
vertices. For length fractions choose the producer's convention. NDS.Live
DrivePath percentages use planar longitude/latitude length. An ordinary stored
`RelativeLengthOffset` uses geographic length in metres. Halfway along a bent
line can land at different coordinates under those two conventions.
A separate applicability measure, a local assignment origin and reverse stationing
are explicit declaration choices.

For a series whose records carry their positions, set `markerTag_` to expose
those positions as public validities in source-record order. The
[DrivePath example](#where-a-drivepath-stores-its-speeds) shows how a reading
outside the assignment remains inspectable. Untagged assignments determine coverage.
With markers present, an explicitly empty assignment starts the public list
with `{"direction":"NONE"}`; an omitted assignment does not. One entry is
still unwrapped as an object in GeoJSON.

When the producer already stores the positions as tagged validities, select
`TaggedValidity`. In this mode `markerTag_` selects the stored positions.
Mapget pairs the first matching validity with the first raw value record, and so
on. When the record array is present, its length must match the number of stored
validities bearing that tag. The public view links each existing entry to its record.

To link a nested field to a point without repeating the geometry, append the
tagged locations with `Attribute::appendTaggedValidities` and use the returned
ordinal to create a `ValidityReference`. GeoJSON enumerates just
`{"$mapgetValidity": n}`; named lookup can follow the target. The tag describes
the point, not its identity. Even coincident points with the same tag retain
distinct indices.

An occurrence attached to another feature may refer to a different record array
inside a shared payload. Declare `branches_`, `branchTarget_`, `branchRecords_`
and `hostTarget_` for this case. One matching target selects its local records;
no match uses the primary array. The attachment has its own applicability.
If several branches match, bind the selected raw ordinal with
`attr->setPointSeriesBranch(...)`. Use `setPointSeriesGeometry(...)` for an
otherwise ambiguous geometry. A restricted clone must retain both discriminators;
neither is a new per-vertex field.

## Filtering and inspection

Open one range per host and geometry. The geometry ordinal is in the published
feature, and the visible point index is relative to that geometry (including a
sliced geometry). It is not the draw-buffer vertex or the position of an accepted row.

```cpp
auto points = feature->shapePoints(geometryOrdinal);
if (auto point = points.at(pointIndex)) {
    auto originalPosition = point->position();
    auto context = point->queryContext(); // independently retainable SIMFIL model node
}
```

- `$pointIndex`, `$geometryOrdinal` and `$attributes` are enumerable.
  `$geometry` and `$feature` are named-only: walking a point must not walk its entire host.
- `$pointCount` and `$heading` are also named-only. Select the terminal source
  vertex with `$pointIndex == $pointCount - 1` and project `$heading` for a
  digitization arrow. It is the local line tangent in degrees clockwise from
  true north, or null when there is no direction. Neither lookup scans attributes.
- For that terminal predicate, mapget evaluates only the last original vertex
  of each eligible nonempty geometry. It also recognizes leading exclusions
  such as `not any($geometry.geometryName == "edge") and $pointIndex == $pointCount - 1`.
  Filter diagnostics still count all original vertices. Other predicates,
  including those with per-vertex traces, use the ordinary scan.
- `$attributes.*` enumerates covering occurrences in source order.
  `$attributes.LaneAdasLayerWithGeo.CURVATURE.*` selects occurrences by name
  without creating a second enumerable list. `$attributeIndex` and the original
  indices in `$validities` identify the attachment and its applicability rows.
- `curvature` is the physical shortcut. Zero is a measurement; a missing or
  exceptional value is not zero. In SIMFIL, a named lookup emits **each**
  physical reading in source-record order, including equal readings. Structural
  lookup/JSON shows a scalar for one result, an array for multiple, and null
  when absent. A genuine decoding or interpolation error remains a diagnostic.
  Select `$samples.curvature.*` for the candidates, status/range/unit and raw
  contributors. An interpolated value is one candidate with two contributors.
- Each contributor carries its raw value, weight, raw record ordinal and a
  path of string/integer components **from the stored attribute**. For the row
  above this could be `["records", 0, "code"]` even though the original point
  index is **1**. A path is not a byte address. Use the enclosing occurrence's
  real source-data link unless the producer supplies more specific provenance.

For styles with one symbol per reading, request `shapepoint-attribute`. For
inspection, use `point.forEachSample(callback, select, onError, false)`: the
last argument skips building per-candidate SIMFIL contexts. Omit the selector
to enumerate all declared fields, even on a multi-field occurrence. The error
callback can report a bad binding while inspection continues with its siblings.
The optional locator on a returned subset row names the **original** attachment,
decoded field and candidate ordinal before style filtering. It is not a glyph
offset, raw record index, tile-global vertex number or a feature ID.

Some producers know which connected feature a repeated endpoint record denotes.
Only for such declarations, set `series.occurrenceContinuations_ = true` and
call `attribute->setPointSeriesContinuation(rawRecordOrdinal, canonicalFeatureId)`
on the **host attachment**, not on the shared payload. Only proven links
are stored. A single-contributor candidate can then expose `continuation`.
This optional string is not the raw `alternative` discriminator; a missing
link is never guessed from coordinates, value, endpoint order or another tile.

The range retains the source and initializes lookup tables on demand. Reading
`$pointIndex` does not visit attributes. Readers reuse sparse record indexes for
shared payloads and geometry distance tables for matching measures. Each context
and retained child keeps its own point identity; advancing an iterator does not
retarget it. A caller can pass a cancellation predicate to `shapePoints`. The
filter evaluator scopes `PointQueryError::Capture` per expression, including
materialization, so failures inside SIMFIL's non-throwing callbacks become
projection diagnostics. Direct native inspection still gets a `PointQueryError`
at the failing read.

For wire row layout, provider matching and original vertex lookup, see the
[subset model](mapget-model.md) and the [native-to-WASM fixture](mapget-dev-guide.md#original-shape-points).
