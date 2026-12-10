# Layered Data Model

Mapget represents map content as partitions of structured features: spatial tiles or opaque objects. This document gives a conceptual overview of that model so that you can interpret API responses, design datasources and reason about performance.

<!-- mcp:
keywords: [partition, tile, object, identity]
-->
## Tile and object partitions

`PartitionId` is a tagged identity: `PartitionId::tile(TileId)` or
`PartitionId::object(uint64_t)`. The tag is never inferred from the value.
Object zero and tile zero are different identities; tile zero retains its
metadata/source-data sentinel meaning. `tileId()` and `objectId()` reject
access through the wrong tag. Object IDs retain all 64 bits natively and in
binary streams; JSON carries object IDs as unsigned decimal **strings**.

`MapPartitionKey` combines payload type, map, layer and partition identity.
Tiles retain the existing four-component key. Object keys use `object/` in
the final component, for example `Features:City:Road:object/18446744073709551615`.
This prevents collisions even when a tile and object have the same numeric ID.

There is one implementation of each payload: `PartitionFeatureLayer`,
`PartitionSubsetLayer` and `PartitionSourceDataLayer`, all based on
`PartitionLayer`. The existing `Tile*Layer` names and `MapTileKey` are aliases;
existing include paths and tile-taking constructors remain usable. Code that
accessed the public key member `tileId_` must migrate to `partitionId_` and
use its checked `tileId()` accessor for spatial operations. `id()` and
`partitionKey()` both return the generic key.

Each `LayerInfo` declares `partitionKind` (`tile` by default, or `object`).
Object layers additionally require `tileAssociationLevel` in 0..15. That level
selects **discovery coverage**, not object resolution, geometry or identity.
Tile layers must omit `tileAssociationLevel`.
Objects discovered through several tiles are loaded and cached under one key.

Object geometry must not be anchored to a discovery tile. Call
`setGeometryAnchor()` before adding geometry; feature/subset layers serialize
that anchor explicitly. The initial object anchor is (0,0,0).

Filtered subsets retain the source layer's legal notice alongside its timestamp,
TTL and diagnostic information. The notice travels in the existing binary layer
header so clients can show copyright and terms when rendering either tile or
object partitions.

`PartitionLayer::setLegalInfo()` accepts an optional string; pass `std::nullopt`
to clear the notice. In Python, use `legal_info()` and `set_legal_info()`, with
`None` to clear it. An empty string remains a present notice.

Feature IDs remain schema-defined. A container-scoped ID part may retain its
existing name `tileId`, declared `U64` for object layers. Simfil stores integer
values as signed int64; use `std::bit_cast<int64_t>(objectId)` to preserve all
bits. Canonical feature-ID strings use the unsigned decimal value according
to the ID composition. Numeric model fields retain the signed projection;
this is not unsigned arithmetic in simfil.

Protocol **5.0** writes a partition tag and a 32-bit tile or 64-bit object ID
in each layer header. Feature GeoJSON includes `partition`; tile exports also
retain `mapgetTileId`. Old binary readers must be rebuilt/upgraded; there is
no old-binary object compatibility mode.

Subset JSON uses `type: "PartitionSubsetLayer"` and tagged `partition` too.
Its dependency field `sourceTileKey` retains its name but carries a generic
`MapPartitionKey`. Source-data JSON remains an array of roots; source-data
partition identity travels in the binary layer header, not in that JSON array.

See the [HTTP discovery contract](mapget-api.md#post-objectsdiscover) and
[datasource integration guide](mapget-dev-guide.md#object-datasource-integration)
for the discovery/load sequence and a runnable example.

<!-- mcp:
title: "Feature properties and attribute layers"
keywords: ["feature model", "properties", "attributes", "attribute layers"]
hint: "Feature values and schema descriptors are different objects. Inspect descriptor metadata first, then extract actual values."
-->
## Features and properties

The atomic unit of data in mapget is the feature. Conceptually, a feature is close to a GeoJSON feature: it has a unique identifier, one or more geometries and a flexible set of attributes. Mapget adds two ideas on top of plain GeoJSON:

- layered attributes with their own validity information, and
- explicit relations and source data references.

The `properties.layer` tree in a feature holds these layered attributes and their validity entries, while top-level entries under `properties` are regular attributes without layering.

To make this as fast as possible, mapget uses the simfil binary format with a small VTLV (Version-Type-Length-Value) message wrapper. This is explained in the following section.

<!-- mcp:
keywords: [feature IDs, identity, unique composition]
-->
### Feature identity and uniqueness

`PartitionFeatureLayer::newFeature()` rejects an existing identity before changing
model storage or the string pool. Identity consists of the feature type and the
required primary ID components, including any shared ID prefix. Optional ID
components do not distinguish features. The scope is one feature layer in one
partition; different types or partitions may reuse the same component values.
GeoJSON import uses the same check. Repeated detached feature references remain
valid, and `clone()` intentionally merges into an existing feature.

Insertion and `find()` share one hash multimap. Hash collisions are resolved by
comparing the actual identities. Protocol **5.1** serializes eight-byte
address/hash records without sorting; readers reserve and reconstruct the index.
Older stream readers reject this protocol because they require sorted entries.
The runtime index uses additional bucket/node memory compared with its wire form;
memory accounting reports that separately from serialized payload size.

Binary construction checks the index count and address bounds, but does not run
full semantic validation. After constructing a shared layer, call `validate()`
or `checkForErrors()` to detect duplicate IDs and inconsistent index entries in
untrusted or externally produced layers. `validateSchema()` is a separate check
against the schema's JSON validation projection.

## Datasource metadata

Datasource metadata advertises available maps and layers. Its exact schema reference
resolves to a separately shared immutable graph before any partition is constructed.

| Owner | Retained information |
| --- | --- |
| `DataSourceInfo` | Map/dictionary identity, runtime limits, layer metadata, format and shared MapSchema owner. |
| `LayerInfo` | Availability, partition addressing, coverage and same-named schema binding. |
| `MapSchema` | One immutable type graph, schema dictionary, map-wide feature identities and exact artifact identity. |
| `LayerSchema` | ModelNode view of layer-local produced feature roots and their payload schemas. |
| `FeatureTypeInfo` | Primary and secondary ID compositions made of `IdPart` records. |
| `Coverage` | Compact discovery tile ranges and optional filled bits. |

- **`DataSourceInfo`** identifies the datasource node, the map ID that node serves, all attached layers and operational limits such as `maxParallelJobs`. When a datasource is marked as `isAddOn`, the service chains it behind the main datasource for the same map.
- **`LayerInfo`** describes a single layer: type (`Features` or
  `SourceData`), partition kind, advertised zoom levels, coverage rectangles,
  read/write flags, semantic version and a shared schema-owner binding. Object
  layers also declare `tileAssociationLevel`; their coverage describes discovery
  tiles, not a spatial encoding of their opaque IDs. The service uses
  this to validate requests, and the reader/writer uses it when parsing tile
  streams.
- **`FeatureTypeInfo`** and **`IdPart`** list the allowed unique ID compositions per feature type, which is why clients can rely on the ID schemes described earlier.
- **`Coverage`** entries describe filled tile ranges so that caches and clients can reason about availability without probing every tile if a dataset is sparse.

When a tile is parsed from the binary stream, the reader calls a `LayerInfoResolveFun` to obtain the matching `LayerInfo` for interpreting feature IDs and field layouts. Full feature-ID validation is explicit, as described above. A client first reads `/sources`, resolves its schema references and only then publishes bound metadata to its binary readers.

`DataSourceInfo.mapLabel_` and `LayerInfo.layerLabel_` are optional presentation
captions, serialized as `mapLabel` and `layerLabel`. Missing or blank imported
labels fall back to technical IDs. They survive metadata copies and service
snapshots without changing schemas, dictionary identities or binary tile layout.
The service resolves literal source overrides and add-on captions when it
publishes the catalog. Clients read the resulting captions alongside the stable IDs.
See [display-label configuration](mapget-config.md#map-and-layer-display-labels).

### Worked Example: A Road Datasource

Pass this metadata to the Python `DataSourceServer` constructor to serve
`Road` features in the `Roads` layer of map `City`:

```json
{
  "mapId": "City",
  "layers": {
    "Roads": {
      "type": "Features",
      "partitionKind": "tile",
      "zoomLevels": [0],
      "coverage": [65536],
      "featureTypes": [{
        "name": "Road",
        "uniqueIdCompositions": [
          [{"partId": "id", "datatype": "U64"}],
          [{"partId": "roadCode", "datatype": "STR"}]
        ]
      }]
    }
  },
  "maxParallelJobs": 2,
  "addOn": false
}
```

| Field | What it means for this source |
| --- | --- |
| `mapId`, `layers` | Required. Request `City` / `Roads` to select this layer. Inside it, `Road` is a feature type. The service assigns the source identifier. |
| `type`, `partitionKind` | Default to `Features` and `tile`. For an object layer, use opaque unsigned object IDs and specify `tileAssociationLevel` for discovery. |
| `zoomLevels`, `coverage` | Optional discovery hints. A packed integer denotes a tile. A rectangle has same-level `min` and `max` and can use row-major `filled` bits to mark occupied tiles. Omitting coverage leaves the extent unspecified. |
| `uniqueIdCompositions` | Create `Road.42` with the first composition, `id`. Later compositions, such as `roadCode`, identify references. Implement `locate()` if the datasource can map a road code to a stored road. |
| `maxParallelJobs`, `addOn` | Default to 8 and false. An add-on contributes data to matching base partitions; clients request the combined layer. |

In `/sources`, clients receive `mapFormat` and the content-derived `schemaId`.
Retrieve that exact schema before decoding tiles. The producer's generated
`stringPoolId` identifies the dictionary used to decode its strings. To reuse
a native schema on the producer, supply its finalized owner in place of inline
definitions.

For example, send `{"mapId":"City","typeId":"Road","id":{"roadCode":"A7"}}` in
the [`/locate` request array](mapget-api.md#post-locate). The target datasource
resolves the named parts; use the returned partition and canonical ID. The
referring datasource can construct this reference from the named parts alone.

<!-- mcp:
title: "Feature model schema contract"
keywords: ["schema", "feature types", "fields", "completion", "attribute contexts"]
-->
### Feature Model Schema

Every usable datasource owns a finalized `MapSchema`, shared by its metadata and
partitions. `MapSchema` specializes simfil's `SchemaPool : ModelPool`; each named
`LayerSchema` is an owner-retaining `ModelNode` view into it. SchemaPool owns the
canonical generic types, dictionary, indexes, descriptor adaptation and codec.
MapSchema adds formats, layers, feature identities and relation/attribute semantics,
not another structural graph. Metadata copies retain this owner rather than copying
JSON or rebuilding each layer.

Feature identity definitions belong to the map, not to the referring layer.
`MapSchema::addFeatureType()` registers each ordered ID-composition contract once;
`featureIdentities()` and `getTypeInfo()` expose borrowed `FeatureIdentity` views over
that canonical inventory. `FeatureTypeInfo` and `IdPart` are declaration/import DTOs,
not retained copies. Identity compositions and parts are arena-backed views; `retain()`
pins the same schema when a view escapes its caller's lifetime. Registration
does not allocate a schema type or a pretend Feature root. A known identity may have
no available target layer, yet still be encoded in a same-map relation or validity.
Layers declare only what they actually produce, using `newFeature(name)` with a
registered identity, or `newFeature(info)` to register and produce in one call.
Different layers can provide different payload schemas for the same identity.
Same-name identities must agree in their ordered compositions. A datasource
add-on may instead use a subset of the base's compositions for a shared type:
each composition must match the part names, order, datatypes and optional/synthetic
flags exactly. The published schema keeps the base's primary ID, its alternatives
and its top-level ID fields; the add-on's addressing fields are not feature data.
Types introduced only by add-ons still require exact identities across contributors.
Description-only differences reuse the first prose.
`LayerSchema::getTypeInfo()` and `LayerInfo::getTypeInfo()` forward to the map-wide
inventory. They do **not** establish production or routing eligibility; use
`LayerSchema::producesFeatureType()` or `featureTypes()` for that.

- `DataSourceInfo.mapFormat_` describes the map format by name, version and a flat
  canonical set of subsystem-name/version pairs. It is descriptive, not a substitute for the exact
  content-derived `schemaId_`.
- `LayerInfo.layerId_` selects the identically named `LayerSchema`. Its kind must
  agree with runtime metadata; the catalog, not the schema, determines which
  source layers are available and authorized.
- Build the graph, finalize it, attach it with `DataSourceInfo::setMapSchema()`,
  then construct partitions. A published usable datasource never has an unresolved
  schema. Model constructors and field access do not perform network requests.
- `/sources` and remote `/info` carry `mapFormat` and `schemaId`, not the graph or
  repeated feature definitions. The binary [schema endpoint](mapget-api.md)
  transfers unknown artifacts separately. Consumers resolve each source before
  publishing it; another source's loading failure need not block that source.
- Legacy `featureTypes` and `featureModelSchema` input is still accepted, including
  GeoJSON manifests. Import normalizes it into the common graph. Identity-only
  declarations yield open property types, not invented field information.
  Mixing inline legacy declarations with a canonical `schemaId` is rejected.
- `TypeId` and schema dictionary IDs are local to an exact graph. They are not
  datasource string IDs. Schema discovery and query compilation must not insert
  schema-only names into the datasource-owned dictionary.
- `PartitionFeatureLayer::validateSchema()` is explicit full-feature validation.
  Ordinary identity checks use the schema-owned ID definitions without exporting
  JSON Schema.

The partition stream carries the exact schema artifact identity. A mismatching
reader must reject and refetch stale data, not reinterpret numeric type IDs.
Already loaded snapshots retain their original graph across catalog replacement.
Stream consumers must likewise preserve the matching string dictionaries for
retained models and serialized subsets. `StringPoolCache::retainStringPools`
releases cache ownership of obsolete namespaces without clearing dictionaries
still owned by decoded models. A feature identity with an unresolved type ID
reports the numeric ID, dictionary, map and layer, rather than substituting a
placeholder type name that produces a misleading schema error.
This is a coordinated binary protocol cutover; legacy metadata compatibility does
not mean old binary payload compatibility.
MapSchema envelope codec 7 embeds SchemaPool codec 4. Identities are stored once,
followed by each layer's produced-name/root associations. Previous codecs
are deliberately rejected; consumers must fetch a matching artifact rather than
reinterpret its payload. Native roundtrip fixtures cover both current decoding
and rejection of the old envelope.

Filter/search-facing consumers use the schema in several distinct ways.
Completion uses direct and nested schema fields for query suggestions.
`LayerSchema::normalizeSearchQuery` is the optional search-query
post-processing entry point used by mapget and Erdblick: it compiles through
SIMFIL's schema rewrite engine, inspects AST-derived referenced schema paths,
chooses feature or attribute scope, and emits guarded attribute-root
predicates where needed. Ordinary `/filter` filters and projections are always
schema-compiled in their actual contexts, even when normalization is disabled.
Schema-aware wildcard evaluation can skip branches which cannot contain a
requested field. Result styling uses scalar field metadata, enum types and
numeric ranges to initialize labels, categories and gradients. None of these
consumers replace the emitted feature data; the schema only describes and
constrains it.

<!-- mcp:
title: "Schema types and scalar semantics"
keywords: ["enum", "bitmask", "units", "numeric domain", "schema aliases", "constraints"]
-->
### Schema Types

`MapSchema` extends the canonical simfil `SchemaPool` with mapget metadata.
Borrowed `SchemaType`/`SchemaField` views expose scalar affinities, named feature/attribute kinds,
`typename`, nullable values, field-presence requirements, open objects, scalar
enum literals, and explicit `anyOf`/`oneOf`/`allOf` edges. Internally, a packed kind
contains a static name ID above `simfil::ValueType` affinity bits; generic traversal
uses the affinities, not Mapget-specific names. JSON export uses stable names,
for example `"kind": {"name": "Feature", "affinities": ["object"]}` inside
`x-mapget`, rather than serializing enum ordinals. Unversioned integer kinds on
legacy input use the historical encoding, never the current static-ID table.
Historical string-backed bitmask annotations remain string-backed: labels without
numeric masks do not establish raw bit values. Unknown metadata is not a scalar leaf
or proof that a field is absent. Finalization builds reachability indexes once;
open or incomplete subgraphs deliberately disable negative pruning.

Metadata-only completion uses a private `StringPool` and an environment retaining
one graph via `Environment::setSchema(layer->rootType())`. Pass the selected
`SchemaType` to `simfil::complete`; an empty compile root deliberately means
schema-free compilation, not an implicit environment default. Feature roots come
from `mapSchema->schemaType(layer->featureSchema(featureType))`.
`attributeQuerySchema(featureType, attributeSchema)` identifies a prepared root in
the same graph with the payload, aliases and actual runtime overlays: `$name`,
`$layer`, `$attributeIndex`, `$validityIndex`, `$validityCount`, `$hasValidity`,
and `$feature`. It does not construct sample model nodes or another registry.
Canonical schema path IDs belong to the schema dictionary, not the environment's
data dictionary. Return candidate strings across environments, never pool-local IDs.

Query overlays are explicit-only edges, represented by
`simfil::SchemaType::FieldRole::Context`. Wildcard and recursive data-field discovery
do not follow these edges; explicitly requesting `$feature`, `$source` or
`$target` still resolves them. Generated attribute-query overlay fields carry
this role, while a producer's ordinary `$`-prefixed field remains enumerable.
JSON Schema roundtrips preserve the distinction in `x-mapget.contextFields`;
descriptor queries expose `role: "context"` on the field edge.

`simfil::SchemaTypeModelNode` exposes descriptors directly over the same canonical
pool. Converting a `SchemaType` to a metadata node retains that pool; navigation
never constructs an independent schema model or expanded descriptor tree. For example,
`fields.items.elements[0].kind` queries schema metadata; completing
`items[17].name` traverses the represented item type. Descriptor objects have
`NoTypeId`, so feature-field pruning cannot accidentally suppress metadata.
Navigation preserves graph references, including cycles. Query evaluation owns its
work and cancellation limits. JSON export separately detects active-path cycles and
rejects exhausted depth, work or output-byte budgets without returning partial JSON.

Mapget's type descriptors add optional `schemaKey`, `jsonPointer`, `metaType`,
`zserioType`, `attributeType` and `attributeTypeCode` text from the same owner.
`attributeOwners` lists named use sites as `featureType`, `layer`, `name` and an
optional `featureLayer`. Owner nodes directly reference stable canonical rows;
there is no copied owner graph. A reusable Attribute payload can have several use
sites. Its generated query context contains only the applicable feature owners,
not an arbitrarily selected global name.

JSON Schema is an import/export format, not the retained representation or the
schema RPC payload. Explicit export produces draft-07 `definitions` with mapget
annotations for typed edges, aliases and semantic metadata. Imports remap foreign
numeric type IDs into the destination owner; they never assume equal numbers
mean equal types. Local `$defs`/`definitions` references, boolean schemas and
combiners are supported. Duplicate-key attribute wrappers retain their logical
value type rather than becoming an arbitrary union.

The graph is the only producer representation: there is no custom JSON emitter.
Each layer's export contains its reachable contracts and converter aliases, not
the entire map-wide graph. Use the binary artifact for exact map-wide identity.
`LayerSchema::fromJsonSchema` is a schema-only import: it can discover produced
feature roots but does not invent feature-ID compositions. Legacy datasource
inputs supply those separately to `MapSchema::importLayer` through its
`FeatureTypeInfo` argument. The binary artifact preserves the complete native
identity inventory as well as the type graph.
`addJsonSchema` can import a converter's declarative field fragment into the graph;
local fragment references remain isolated, while registered schema keys can refer
to shared native types. `setJsonSchemaAnnotations` retains validation constraints
(such as numeric bounds and patterns) and descriptive metadata on a type. It
rejects structural keywords and mapget-owned identity/type annotations: fields,
arrays, alternatives, kinds and enum literals must use the typed construction API.
These annotations support JSON validation, not additional SIMFIL pruning proofs.

`object.addField(name, child).setMultimap(true)` describes duplicate-key JSON projection
without changing the native value type. Its first `anyOf` branch describes one
native value, and the second describes an array of repeated values. These may
overlap when the native value is itself an array. `BitmaskKind` describes raw unsigned
bits with individual named masks and aliases; unknown bits remain data, not errors
or lost string tokens. Binary scalar types export the ordinary ModelNode
`_bytes`/`hex`/`number` wrapper and reimport as `Bytes`, not as objects.
`finalize()` builds indexes and freezes the entire graph. Subsequent mutation
fails; a changed contract requires a newly built graph and metadata snapshot.

<!-- mcp:
title: "Constructing native map schemas"
keywords: ["datasource", "schema construction", "Attribute", "Feature", "source data", "types"]
-->
### Native Construction

Providers should declare their payloads, not reimplement mapget's Feature envelope,
source-data links, geometry, validity, relation and attribute-point contracts.
`MapSchema::builtin()` owns those common shapes once per artifact. `primitive()`
and `arrayOf()` share unqualified scalars and arrays; their definitions are immutable.
Use `addSchema()` for genuinely distinct units, bounds, enums or annotations.
`nullable()` creates a shared nullable variant of a completed type without making
every use of the original nullable. It seals both types. Optional field presence
is separate from a nullable value and does not allocate an alternative.

Geometry coordinates have closed numeric-array types for their one to four levels
of nesting, rather than an unrestricted `Any` subtree. A native Point is three
numbers, with lookup-only `lon`, `lat` and `elevation` members. Bounds are an object
with `origin` and `size` Points. Attribute points admit the runtime display string
and lossless JSON Point representation. These contracts allow unrelated wildcard
fields to skip large coordinate buffers without losing named point lookups.

`LayerSchema::newFeature()` returns a `FeatureSchemaType` over the canonical
pool. It builds and seals the common envelope and primary ID fields; its
`properties()` and `attributeLayers()` containers remain extensible. A map-wide
identity is registered once, then reused by name in every producing layer.
`attributes` is a lookup alias for `properties`, never a second enumerable field.
`MapSchema::newAttribute()` returns an extensible `AttributeSchemaType` with the
shared validity and source-link fields. Both views borrow by default; `retain()`
explicitly pins the same graph without copying its declarations.

Native `LayerSchema::bindAttribute()` creates or reuses the named attribute-layer
container, adds the payload edge, and records the use site as one operation.
Conflicting existing edges are rejected. Producers do not repeat AttributeContainer
metadata or maintain a separate owner declaration. Binding requires a native
Feature envelope; legacy JSON imports use their explicit metadata boundary rather
than silently acquiring invented common fields.

```cpp
auto schema = std::make_shared<MapSchema>(format);
schema->addFeatureType(roadIdentity);
auto roads = schema->newLayer("Road", LayerType::Features);
auto road = roads->newFeature("Road");
road.properties().addField("name", schema->newScalarType(simfil::SchemaType::Kind::String));
auto speed = schema->newScalarType(simfil::SchemaType::Kind::Int);
speed.setNumericDomain({.unit = "km/h"});
auto attribute = schema->newAttribute("physical:Speed", "SpeedValue");
attribute.addField("value", speed);
roads->bindAttribute(attribute, "Road", "rules", "SPEED_LIMIT");
schema->finalize();
```

Generic `SchemaType`/`SchemaField` methods write directly to the owner's records,
including field presence, repeated-member semantics and Context roles. Mapget's
reserved-field checks run at those writes, not only in a specialized view, so
casting a view to its generic base cannot bypass them. Opening a properties object
remains possible while its common fields stay protected. After finalization all
views reject mutation.

Attribute names and owning feature layers/types remain explicit use-site metadata;
`setAttributeType()` records discriminator-enum provenance independently of payload
`typename`. A bare shared physical type does not choose one of its owners. Query
overlays are per feature root and physical Attribute, retaining that feature's
names and `$feature` binding without duplicating payloads.

`setRelationDeclarations()` publishes forward relation families natively, including
an explicitly empty inventory. Its absence means unknown, not "no relations".
The binary artifact stores this inventory directly; JSON annotations are generated
only at the interoperability boundary. Real distinct payload alternatives remain
distinct. In particular, duplicate `oneOf` branches cannot be deduplicated: exactly
one matching branch is different from one or more matching branches.

Named values may carry a separate exact `rawValue` source ordinal alongside their
model value. A string-valued enum can therefore retain its numeric wire code,
including zero and full-width unsigned integers. This is metadata, not an extra
per-leaf allocation. A finite enum may be closed only when the decoder's complete
value space is proven; unknown codes must otherwise remain representable.

### Add‑on datasources

Add‑on datasources are registered with `addOn: true` in metadata (`DataSourceInfo::isAddOn_` in C++) and must share the same `mapId` (and layer IDs) as the base datasource they extend. They have no independent scheduler permits; the worker serving a base feature tile evaluates matching add-ons inline:

The service publishes an **effective MapSchema** before admitting tiles for a
changed contributor generation. Compatible independent contracts compose
additively; conflicting identity compositions, field meanings or layer kinds
reject registration rather than silently overriding the base. Same-artifact
contributions reuse the existing graph. An unchanged descriptive MapFormat does
not suppress publication of a changed exact artifact.

The base family/version is retained, with a warning for a different add-on
family/version. Subsystems are a sorted, deduplicated set of `{name, version}`
pairs: two versions of one subsystem may coexist. Unnamed legacy contributions
receive a reserved `mapget.legacy-addon` qualifier derived from their normalized
schema identity, not map labels or configuration secrets. An unnamed legacy base
uses `mapget.legacy/1` when composition requires a family.

Providers still convert against their native schema. Only ingestion/copying
translates graph-local type IDs into the effective namespace; ordinary scalar
leaves acquire no extra tags and query evaluation needs no translation lookup.
The effective artifact and its exact contributor generations are immutable.
Replacement fences old jobs and invalidates cached composites before publication;
old model owners remain alive only as long as existing readers retain them.
The artifact persists ordered constituent formats/identities, but not the
construction-only translation tables. Servers reconstruct those tables from native
provider graphs; decoded client artifacts need none. Retained-memory statistics
include the tables when present. A reference-only identity becomes produced when
any compatible contributor supplies its feature root. Forward declarations remain
available if an inventory is incomplete: `relationDeclarationsKnown: false` means
unknown coverage, not an empty relation family.

- Clients request tiles for the base datasource map ID. When a base feature tile is loaded, the service also fetches the matching tile (same map, layer, and tile ID) from every add‑on datasource.
- The base tile is re-encoded into a combined string pool so that strings introduced by the add‑on tile can be referenced.
- Features from the add‑on tile are cloned into the base tile: attributes, attribute layers, geometries, and relations are merged into matching base features; if no match exists, a new feature is created in the base tile.
- If an add‑on feature uses secondary IDs, the service asks the base datasource
  for cheap locate candidates, applies their portable selectors to the already
  loaded base tile, and merges into the resulting primary features. Locate
  never loads or reconstructs the tile itself.
- Only feature layers participate in this overlay path. Add-ons may contribute a new tile-partitioned feature layer to an existing base map; they cannot introduce a standalone primary map. A new object-partitioned layer must first be advertised by the primary provider, which owns association discovery and geometry anchors. Add-on-only object layers are rejected explicitly until that routing contract is supported.

Clients see both base and add-on entries in `/sources` (add-ons are marked
`addOn: true`), but the base datasource remains the entry point for tile requests.
An overlay producer, including a Python LiveSource overlay, advertises its own
contract. Legacy inline schemas use the same compatibility checks, not a bypass
based on matching IDs. Access to a composed map requires authorization for the
primary and every pinned contributor, including schema discovery and cached data;
one provider's permission must not expose another provider's contribution.

<!-- mcp:
title: "Semantic geometry names"
keywords: ["centerline", "topology", "boundary", "ADAS", "geometry-name", "reference", "LOD"]
-->
## Complete source tiles and semantic geometry

Protocol 3 removed staged loading and backend feature LOD. A datasource request
produces one complete `TileFeatureLayer`. Mapget may cache that source tile,
but interactive clients normally receive immutable style/query subsets rather
than the complete model.

Every geometry can carry an optional semantic name such as `centerline`,
`topology`, `position`, `boundary`, `ADAS`, or `reference`. The layer stores
those names compactly:

- byte `0` means unnamed;
- bytes `1..255` refer to entries in a layer-local name table;
- geometry copied between model pools is remapped into the destination table;
- validity geometry references use the same representation.

Names describe data semantics. They do not encode high/low fidelity. A
stylesheet chooses a name and uses ordinary feature attributes—such as FRC or
PRC—to express presentation density.

Large GLBs are optional named attachments. A feature/subset layer carries the
attachment name and lightweight geometry/AABB nodes; attachment bytes are
produced and transferred separately on demand.

<!-- mcp:
title: "Canonical feature identifiers"
keywords: ["feature ID", "link ID", "primary ID", "secondary ID", "identity", "locate"]
-->
## Feature IDs

Every feature in mapget is uniquely identified by a composite ID. Logically, it is made up of:

- `typeId`: a feature type identifier such as `Road` or `Building`.
- One or more ID parts that together distinguish one feature from all others of that type.

In JSON, the full ID is exposed as a string:

```json
{ "id": "Road.1234.7" }
```

The exact composition of the ID parts is defined per feature type in the metadata (`FeatureTypeInfo`). Mapget supports multiple ID compositions per type: the primary composition is used in stored features, while secondary compositions can be used for references or for resolving external identifiers via the `/locate` endpoint. For example, a `Road` type might declare the following compositions:

```yaml
uniqueIdCompositions:
  -  # primary, used for stored features
    - { partId: tileId, datatype: I64 }
    - { partId: roadId, datatype: I64 }
  -  # secondary, used for referencing the road via an intersection
    - { partId: tileId, datatype: I64 }
    - { partId: intersectionId, datatype: I64 }
    - { partId: connectedRoadIndex, datatype: I64 }
```

A datasource writes features using the primary `Road.<tileId>.<roadId>` IDs, while an external system could send a locate request for `Road.1234.5.2` (`tileId=1234`, `intersectionId=5`, `connectedRoadIndex=2`) and receive the primary ID needed to fetch the feature.

References to another map do not require its schema in the source map. Relations,
validities (including transition endpoints), and subset entries represent these
foreign IDs with named parts:

```json
{"mapId":"TargetMap","typeId":"Road","id":{"tileId":33587669,"roadId":42}}
```

Create them through `newFeatureId(typeId, parts, externalMapId)`. The existing
`FeatureId` wrapper stores the names and values without consulting the source
schema, applying its tile prefix, or changing its feature identity declarations.
The map and type names must be nonempty and at most 1024 bytes. There must be
1..255 uniquely named parts; each name is 1..1024 bytes and follows ordinary
ID-part naming rules. Values are signed 64-bit integers or strings; numeric and
string parts remain distinct. An unsigned value above `INT64_MAX` can be supplied
as a decimal string and validated against the target composition during locate.

Foreign IDs have no canonical string until the target map resolves them. Use
`toJson()` (`to_dict()` in Python), not `toString()` (`to_string()`), and pass the
object to [`POST /locate`](mapget-api.md#post-locate). Locate validates and orders
the named parts against the target schema, then returns a concrete primary ID.
A missing target map or incompatible composition leaves the reference unresolved.

Local references remain canonical strings. An explicitly named reference to the
owning map is validated against that map's compositions and exported as a string.
Feature creation, uniqueness, secondary-ID validation, and tile prefixes are
unchanged. Foreign `{mapId, id: "canonical.string"}` objects are not accepted:
their unnamed parts cannot be interpreted without the target schema.

<!-- mcp:
keywords: [geometry, validity, attribute scope, offsets]
-->
## Geometry and validity

Mapget supports a range of geometry types, including:

- Points and multipoints.
- Lines and polylines.
- Polygons and derived meshes.

All geometries may carry three‑dimensional coordinates. Internally, the model stores either a single geometry directly or a geometry collection when a feature combines several primitives. Each geometry may also have a `name`, which can be referenced by attribute validity information.

Validity information describes where and how an attribute or relation applies along a feature. A validity entry may include:

- A direction along the feature.
- A reference to a named geometry or an embedded sub‑geometry.
- A start and end, expressed either as scalar offsets or as positions.
- A single `point` attribute for point‑like validity.

Together, these fields allow datasources to express, for example, that a speed limit applies only along part of a road, or that a relation to another feature is valid only within a spatial region.

At the JSON level, a single validity is exposed as an object. Multiple validity entries are exposed as an array in request order. The same flattening rule applies to attribute `validity` as well as relation `sourceValidity` / `targetValidity`.

```json
"validity": {
  "direction": "POSITIVE",
  "offsetType": "MetricLengthOffset",
  "start": 31.0,
  "end": 57.6,
  "geometryName": "centerline"
}
```

Here `offsetType` describes how `start` and `end` should be interpreted (for example as metric distance along the line string or as relative length fractions).

A house number can apply along a road and mark a building several metres away.
Put both entries in `validity`: the untagged range defines coverage on the road,
and the point tagged `house-position` locates the building. A property can link
to that point:

```json
{
  "validity": [
    {"offsetType": "RelativeLengthOffset", "start": 0.2, "end": 0.8},
    {"tag": "house-position", "geometry": {"type": "MultiPoint", "coordinates": [[11.5, 48.1, 0]]}}
  ],
  "properties": [{"validityRef": {"$mapgetValidity": 1}}]
}
```

The property refers to **stored entry 1 of this attribute**. A singleton has ordinal zero
even when its JSON representation is an object. GeoJSON import reconstructs the link.

An attribute's public `validity` list can also include entries derived from its payload.
For example, the DrivePath schema tells `AttributeValidityView` how to present each raw
speed record's position as a tagged `Validity` when the attribute is inspected. Its
stored assignment range determines where a vertex can receive an interpolated speed.
The [DrivePath example](shape-point-measurements.md#where-a-drivepath-stores-its-speeds)
shows which entries are stored in the tile and which are constructed on demand.

Transition-number validities are exposed semantically rather than as baked helper geometry:

```json
"validity": {
  "from": "Road.545555028.1",
  "fromConnectedEnd": "END",
  "to": "Road.545555028.2",
  "toConnectedEnd": "START",
  "transitionNumber": 1
}
```

### Interwoven attribute points

Some source formats define logical attribute points between the vertices of a
canonical line geometry. `AttrPointSequence` preserves that source indexing
without duplicating every shape point. A sequence references one local feature
and one of its attached line geometries; only inserted `AttrPoint` coordinates
are stored. Both shape vertices and inserted points then occupy stable indices
in the complete interwoven sequence.

Strict mapget GeoJSON publishes shared definitions once at FeatureCollection
scope:

```json
"attrPointSequences": [{
  "id": 0,
  "featureId": "Road.545555028.1",
  "geometryIndex": 0,
  "geometryName": "centerline",
  "attrPoints": [{
    "index": 1,
    "point": [11.305, 48.005, 0.0]
  }]
}]
```

Validities refer to these definitions by tile-local index. A point uses
`attrPointIndex`; an inclusive range uses `attrPointIndexRange`:

```json
"validity": {
  "direction": "POSITIVE",
  "attrPointIndexRange": {
    "sequence": {"$mapgetAttrPointSequence": 0},
    "start": 1,
    "end": 3
  }
}
```

`featureId` and `geometryIndex` are authoritative. `geometryName` is emitted
when present as a readable consistency check. Sequences and individual
inserted points may carry `_sourceData`; strict import/export preserves both.
Consumers can resolve each logical index to its WGS-84 coordinate or metric
offset through the sequence while retaining the original source index for
inspection. C++ callers can materialize an inclusive range with
`AttrPointSequence::points`; Python exposes the inserted nodes through
`AttrPointSequence.attr_points()` and returns an `AttrPoint` from
`append_attr_point`. Sequence- and point-level source references must be
created by the same `TileFeatureLayer` that owns the sequence.

### Validity internals

The validity objects exposed in JSON map directly to the `Validity` C++ class:

- **Geometry description** indicates how a validity links to geometry:
  - `SimpleGeometry` embeds or references a complete geometry object.
  - `OffsetPointValidity` and `OffsetRangeValidity` point into an existing geometry by name and add offsets.
  - `FeatureTransition` references two features plus their connected ends; mapget derives the rendered transition polyline from that semantic payload.
  - `AttrPointIndexValidity` and `AttrPointIndexRangeValidity` reference a shared interwoven `AttrPointSequence` by source-faithful logical index.
  - `NoGeometry` is used when only direction or feature references are available.
- **Geometry offset type** controls the coordinate space used for offsets:

  | Offset type            | Meaning                                                                                     |
  |------------------------|---------------------------------------------------------------------------------------------|
  | `GeoPosOffset`         | `start`/`end` carry real WGS‑84 coordinates, useful for geographic snippets.               |
  | `BufferOffset`         | Offsets refer to point indices in the referenced geometry’s vertex buffer.                 |
  | `RelativeLengthOffset` | Values represent fractions (0–1) along the total geometry length.                          |
  | `MetricLengthOffset`   | Values represent metres along the geometry (requires a polyline geometry).                 |

- **Direction** (`POSITIVE`, `NEGATIVE`, `COMPLETE`, `NONE`) describes whether the attribute applies relative to the digitisation direction of the referenced geometry. `EMPTY` remains an internal sentinel and is not serialized.

Attributes and relations can attach their own validity lists, so a datasource can mix and match: an attribute may reference a geometric sub‑range via `OffsetRangeValidity`, while another attribute or relation may carry a semantic `FeatureTransition`.

<!-- mcp:
keywords: [provenance, source data, links, references, relations]
-->
## Source data references and relations

Features can refer back to their original source material and to other features.

- Source data references group pointers to raw data, such as blobs or records in an external system. They are organised per feature in a `SourceDataReferenceCollection`.
- A `SourceDataCompoundNode` may be marked as an address scope. Its stored address remains canonical and absolute, but presentation clients may show that node and its descendants relative to the scope node's offset. This is useful for records embedded in a larger virtual address space, such as decoded SQL blob cells.
- Relations connect a feature to other features by ID. Each relation has a `name`, a target feature ID and optional validity information for both the source and the target.

These mechanisms make it possible to keep a clean separation between the processed map model and the original data sources while still preserving traceability.

`PartitionSourceDataLayer::findSourceData(address, containing, maxNodes, maxMatches, cancelled)`
resolves a native `SourceDataAddress` without changing the model or its string pool.
Exact lookup supports both bit ranges and opaque addresses. Containment lookup requires
bit ranges and returns all smallest enclosing matches, not an arbitrary first match.
Presentation scopes never change these absolute lookup coordinates. A zero-length span
is a point in a half-open range. Cycles, cancellation, and node/match budgets are checked;
failure returns an error rather than an incomplete set of ambiguity candidates.
Python exposes the same operation as `find_source_data`, with errors raised as `ValueError`.
The [MCP extraction API](mapget-mcp.md#extraction-and-native-source-links) accepts this
native address plus the owning map/partition, not frontend inspection URLs.

<!-- mcp:
title: "Maps layers and tiles"
keywords: ["mapId", "layerId", "tile", "map layer", "zoom level"]
-->
## Tiles, maps and layers

For efficiency, mapget serves data in tiles. Each tile is identified by a zoom level `z` and grid coordinates `x` and `y` in a binary tiling scheme:

- The world is divided into `2^(z+1)` columns in longitude and `2^z` rows in latitude.
- Tile IDs uniquely encode `(z, x, y)` as a single integer.

When a datasource produces data, it groups features into tiles for a specific map and layer:

- The map ID (for example `EuropeHD`) identifies the overall dataset.
- The layer ID (for example `Roads` or `Lanes`) groups features of similar semantics.

Features are stored in `TileFeatureLayer` objects, and optional raw data is stored in `TileSourceDataLayer` objects. Both are delivered through the same streaming protocol and can be distinguished by their layer type.

## Model structure and simfil integration

Internally, mapget models features, subsets, and source data as trees of simfil
model nodes owned by a partition. `PartitionFeatureLayer` and
`PartitionSubsetLayer` share `PartitionFeatureModelLayerBase`, which owns common
feature-ID and geometry storage and derives from both `PartitionLayer` and
`simfil::ModelPool`. `PartitionSourceDataLayer` derives directly from those two
bases. The familiar `Tile*Layer` names are aliases, not additional classes or
separate object/tile implementations.

The most important model classes and their relationships are summarised here.
The two `PartitionId` accessors are checked alternatives: calling `tileId()`
on an object throws, and vice versa.

```mermaid
classDiagram
  class PartitionLayer {
    +PartitionId partitionId()
    +TileId tileId()
    +string stringPoolId
    +string mapId
    +LayerInfo~&~ layerInfo()
    +nlohmann::json toJson()
  }

  class PartitionId {
    +PartitionKind kind()
    +TileId tileId()
    +uint64_t objectId()
  }

  class PartitionFeatureModelLayerBase {
    +Point geometryAnchor()
  }

  class PartitionFeatureLayer {
    +Feature::Ptr newFeature(typeId, idParts)
    +model_ptr~Feature~ at(index)
    +size_t size()
    +QueryResult evaluate(query, node)
    +complete(query, point, opts)
  }

  class PartitionSubsetLayer {
    +FilterIdentity filterIdentity()
    +vector~TileSubsetChannel~ channels
    +vector~TileSubsetDependency~ dependencies
    +vector~FilterIssue~ issues
    +vector~FilterTrace~ traces
  }

  class TileSubsetChannel {
    +string channelId()
    +Scope scope()
    +vector~string~ featureFields()
    +vector~string~ entryFields()
    +forEachFeatureEntry(cb)
    +forEachAttributeValidityEntry(cb)
    +forEachRelationEntry(cb)
    +forEachGroupEntry(cb)
  }

  class PartitionSourceDataLayer {
    +model_ptr~SourceDataCompoundNode~ newCompound(initialSize)
    +Environment& evaluationEnvironment()
  }

  class SourceDataCompoundNode {
    +SourceDataAddress sourceDataAddress()
    +void setSourceDataAddress(address)
    +bool isSourceDataAddressScope()
    +void setSourceDataAddressScope(enabled)
  }

  class Feature {
    +string_view typeId()
    +model_ptr~FeatureId~ id()
    +model_ptr~GeometryCollection~ geom()
    +model_ptr~AttributeLayerList~ attributeLayers()
    +model_ptr~Object~ attributes()
  }

  class GeometryCollection {
    +model_ptr~Geometry~ newGeometry(geomType, initialCapacity)
  }

  class Geometry {
    +GeomType geomType()
    +void append(Point)
    +optional~string_view~ name()
    +model_ptr~SourceDataReferenceCollection~ sourceDataReferences()
  }

  class AttributeLayerList {
    +model_ptr~AttributeLayer~ newLayer(name)
  }

  class AttributeLayer {
    +model_ptr~Attribute~ newAttribute(name, initialCapacity)
    +bool forEachAttribute(cb)
  }

  class Attribute {
    +string_view name()
    +model_ptr~MultiValidity~ validity()
    +model_ptr~SourceDataReferenceCollection~ sourceDataReferences()
  }

  class Relation {
    +string_view name()
    +model_ptr~FeatureId~ target()
    +model_ptr~MultiValidity~ sourceValidity()
    +model_ptr~MultiValidity~ targetValidity()
    +model_ptr~SourceDataReferenceCollection~ sourceDataReferences()
  }

  class MultiValidity {
    +model_ptr~Validity~ newPoint(...)
    +model_ptr~Validity~ newRange(...)
    +model_ptr~Validity~ newGeometry(...)
    +model_ptr~Validity~ newFeatureId(...)
    +model_ptr~Validity~ newGeometry(...)
    +model_ptr~Validity~ newFeatureTransition(...)
    +model_ptr~Validity~ newComplete(...)
    +model_ptr~Validity~ newDirection(...)
  }

  class Validity {
    <<value object>>
  }

  class SourceDataReferenceCollection {
    +void forEachReference(cb)
  }

  class SourceDataReferenceItem {
    +string_view qualifier()
    +string_view layerId()
    +SourceDataAddress address()
  }

  class simfil_ModelPool {
    <<simfil::ModelPool>>
  }

  class simfil_ModelNode {
    <<simfil::ModelNode>>
  }

  PartitionLayer "1" *-- "1" PartitionId
  PartitionLayer <|-- PartitionFeatureModelLayerBase
  PartitionFeatureModelLayerBase <|-- PartitionFeatureLayer
  PartitionFeatureModelLayerBase <|-- PartitionSubsetLayer
  PartitionLayer <|-- PartitionSourceDataLayer
  PartitionSourceDataLayer "1" *-- "many" SourceDataCompoundNode

  simfil_ModelPool <|-- PartitionFeatureModelLayerBase
  simfil_ModelPool <|-- PartitionSourceDataLayer

  simfil_ModelNode <|-- Feature
  simfil_ModelNode <|-- GeometryCollection
  simfil_ModelNode <|-- Geometry
  simfil_ModelNode <|-- AttributeLayerList
  simfil_ModelNode <|-- AttributeLayer
  simfil_ModelNode <|-- Attribute
  simfil_ModelNode <|-- Relation
  simfil_ModelNode <|-- MultiValidity
  simfil_ModelNode <|-- Validity
  simfil_ModelNode <|-- SourceDataReferenceCollection
  simfil_ModelNode <|-- SourceDataReferenceItem

  PartitionFeatureLayer "1" *-- "many" Feature
  PartitionSubsetLayer "1" *-- "many" TileSubsetChannel
  Feature "1" *-- "0..1" GeometryCollection
  GeometryCollection "1" *-- "many" Geometry
  Feature "1" *-- "0..1" AttributeLayerList
  AttributeLayerList "1" *-- "many" AttributeLayer
  AttributeLayer "1" *-- "many" Attribute
  Attribute "0..1" *-- "1" MultiValidity
  Relation "0..1" *-- "1" MultiValidity : source
  Relation "0..1" *-- "1" MultiValidity : target
  Validity ..> Feature : transition refs
  MultiValidity "1" *-- "many" Validity
  Geometry "0..1" *-- "1" SourceDataReferenceCollection
  Attribute "0..1" *-- "1" SourceDataReferenceCollection
  Relation "0..1" *-- "1" SourceDataReferenceCollection
  SourceDataReferenceCollection "1" *-- "many" SourceDataReferenceItem
```

From a simfil perspective, each of the model classes shown above is either a direct `simfil::ModelNode` derivative or a thin wrapper built on simfil’s node types. `TileFeatureLayer` and `TileSourceDataLayer` act as model pools: they own the storage for all nodes in a tile and provide the environment required to evaluate simfil expressions directly against tile content.

<!-- mcp:
title: "Filtered subsets and provenance"
keywords: ["subset", "filter results", "sourceTileKey", "partial data", "attribute validity"]
-->
## Subset layers

`TileSubsetLayer` is the immutable result of one `/filter` definition for one
output tile. It derives from `TileFeatureModelLayerBase`, so it reuses the
compact feature-ID and geometry model, but it does not contain complete source
features.

The layer owns every result node. Its ordered `TileSubsetChannel` roots contain
aggregate arrays which reference typed column entries:

- `FeatureEntry`: feature ID, selected geometry collection, and feature
  projections;
- `AttributeValidityEntry`: feature ID, effective geometry, host projections,
  entry projections, attribute identity/index, and explicit validity
  metadata;
- `RelationEntry`: one resolved source/target pair, endpoint feature entries
  and geometries, relation identity/provenance/direction, and projected values;
- `GroupEntry`: stable group key, representative feature/geometry, projected
  values, and all participating feature IDs.
- A `ShapePointEntry` identifies a vertex by host feature ID, original geometry
  ordinal and original vertex index. Its position is the source coordinate at
  that index. Coincident coordinates can identify different rows.

A channel's `scope()` determines which typed aggregate is terminal.
Relation-channel feature entries are supporting endpoints rather than
additional terminal rows.

For a picked vertex, call `shapePointEntryAt(index)` on its subset channel.
The row supplies the position and projections for drawing. To inspect the
source, load the host feature by canonical ID from the local dependency's
partition and provider. Call `feature->shapePoints(geometryOrdinal).at(pointIndex)`
using the row's original indices. For a sliced geometry, `pointIndex` counts
from the start of the visible slice.

For a picked **reading**, also read the row's `sampleLocator()`: it selects the
attribute occurrence, decoded field and candidate on that vertex. This
distinguishes two equal curvature readings from different continuations.
`forEachShapePointEntry` visits accepted rows in source order; several reading
rows can belong to the same vertex. They share geometry metadata and host
projections.

The point query context can read `$pointCount` directly from the source geometry.
Use `$heading` for the local line tangent. It uses distinct neighbours in the
source geometry, including vertices skipped by the filter. A range shares the
computed tangent across consecutive coincident vertices.

Protocol 5.3 projections are result sequences: the outer `values`/`hostValues`
array corresponds positionally to the requested expressions, and every element
is another array containing that expression's zero, one, or many results.
Compound results are owned by the subset's model pool, including nested arrays
and objects; they are not JSON strings or source-model pointers. Indexed
`valueErrors`/`hostValueErrors` distinguish a failed empty slot from a successful
empty sequence. The [API guide](mapget-api.md#post-filter) describes the wire
conventions. Copying field names only reuses existing destination dictionary
IDs; missing foreign keys are reported, not inserted into the datasource pool.

Each subset also carries:

- `filterId + generation` semantic identity;
- the timestamp and positive TTL pair of the finite-lifetime source
  dependency with the earliest absolute expiry, when one exists;
- source dependencies with the full partition key, the complete source's
  `sourceFeatureCount` and its catalog `sourceId`;
- inherited source `info()` statistics plus subset-owned terminal-entry and
  stored-geometry vertex counts;
- aggregated structured issues and typed SIMFIL traces;
- an optional attachment name.

During service execution one output state may own an unpublished,
single-writer work-in-progress subset. Cross-tile contributions contain source
feature pointers/descriptors, not partially constructed model nodes. The
completed value is serialized once and is immutable to consumers.

The service sets the catalog provider on the partition with `PartitionLayer::setSourceId`.
The cached partition, the local filter dependency and a feature-restricted clone
retain that ID. A standalone builder without a catalog leaves the ID empty;
the string-pool ID is not a substitute. Equal provider IDs (including two
empty IDs in a standalone model) do not establish that two loads have identical content.

## Binary tile streaming

To minimise overhead for large responses, mapget uses a compact binary format for tile streaming. Note, that this format is about 5-10x times larger than raw NDS tiles, but more suitable for untyped feature-centric filtering, visualization, styling and inspection. The format is a sequence of messages with a simple header:

- A fixed‑size version field that encodes the tile stream protocol version.
- A message type byte.
- A 32‑bit length field.
- The message payload, whose structure depends on the message type.

The main message types are:

- String pool updates that carry field name dictionaries.
- Feature tiles representing `TileFeatureLayer` instances.
- Filter results representing `TileSubsetLayer` instances.
- Source data tiles representing `TileSourceDataLayer` instances.
- Control/status messages for interactive sessions.
- An explicit end‑of‑stream marker.

On the receiving side, a tile stream reader validates the protocol version, updates or reuses string pools per datasource node and reconstructs tile layer objects as messages arrive. Clients that do not need the compact binary form can instead use `application/jsonl` and let the server handle the conversion to JSON at the cost of much higher bandwidth and CPU usage.

Measurements in the size comparison table below show that the binary tile format is roughly 25-50% smaller than equivalent JSON/bson/msgpack encodings, which is why the model is optimised around the simfil binary representation:

--8<-- "size-comparison/table.md"

## JSON representation

When a tile is streamed as JSON Lines, each `TileFeatureLayer` becomes a single JSON feature collection object that records the map and layer it came from:

```json
{
  "type": "FeatureCollection",
  "mapId": "EuropeHD",
  "layerId": "Roads",
  "tileId": 123456789,
  "features": [
    { "type": "Feature", "id": "Road.1234.7", "...": "..." },
    { "type": "Feature", "id": "Road.5678.3", "...": "..." }
  ]
}
```

Source data tiles follow a similar pattern but expose an array of source data items instead of features. The exact JSON layout mirrors what `TileFeatureLayer::toJson()` and `TileSourceDataLayer::toJson()` produce, so a client can round‑trip between binary and JSON representations without losing information.

Tile-stream protocol 2.1 adds a sparse address-scope flag for SourceData
compound nodes. The marker changes presentation only: serialized
`SourceDataAddress` values and feature source-data references remain in the
same canonical address namespace.

Each feature inside that tile looks like this:

```json
{
  "type": "Feature",
  "id": "Road.1234.7",
  "typeId": "Road",
  "geometry": {
    "type": "LineString",
    "coordinates": [
      [11.0, 48.0, 0.0],
      [11.1, 48.0, 0.0]
    ],
    "name": "centerline"
  },
  "properties": {
    "layers": {
      "Traffic": {
        "speedLimit": {
          "value": 80,
          "validity": [
            {
              "direction": "POSITIVE",
              "offsetType": "RelativeLengthOffset",
              "start": 0.1,
              "end": 0.5,
              "geometryName": "centerline"
            },
            {
              "direction": "NEGATIVE",
              "offsetType": "RelativeLengthOffset",
              "start": 0.6,
              "end": 1.0,
              "geometryName": "centerline"
            }
          ]
        }
      }
    },
    "source": "HDMapProvider",
    "qualityFlag": "surveyed"
  },
  "relations": [
    {
      "name": "connectedTo",
      "target": "Road.9876.1"
    }
  ]
}
```

Simfil objects (including `AttributeLayerList`, which inherits from `simfil::Object`) can legally contain overlapping field names. When `ModelNode::toJson()` detects duplicate keys it rewrites the structure so each key maps to an array of values and adds `_multimap: true` as a hint for the consumer. For layered attributes this means that multiple layers with the same name will show up as arrays:

```json
"layers": {
  "Traffic": [
    { "speedLimit": { "value": 80 } },
    { "speedLimit": { "value": 60 } }
  ],
  "_multimap": true
}
```

## Tile diagnostics (protocol 5.2)

Every `PartitionLayer` carries ordered, deduplicated string warnings through `warnings()`, `addWarning()` and `setWarnings()`. They are nonfatal, may coexist with a fatal error, and survive binary serialization for feature, subset and source-data layers. Warned tiles remain cacheable.

The service caps fatal error tiles using `mapget.serve.error-tile-ttl` (default five seconds), preserving shorter positive producer TTLs. Error tiles are cached and expire through the normal `timestamp + ttl` path, including datasource expiry notification. They never inherit the ordinary successful-tile lifetime. Per-source `error-tile-ttl` and `empty-tile-ttl` override the corresponding global policy; an explicit zero disables expiry for that outcome, even when the producer supplies a positive TTL. Omitted overrides inherit the global policy. Zero does not prevent eviction, reset or a refresh caused by another contributor in an add-on composition. Successful source layers with no roots use `mapget.serve.empty-tile-ttl` (default one hour), preserving shorter positive explicit TTLs instead of inheriting the ordinary nonempty fallback. Errors take precedence over emptiness; empty filter results merely inherit their source lifetimes. There is no separate runtime retry field or backoff. Filter outputs preserve errors and the earliest dependency expiry, including failed halo/relation tiles, without aborting unrelated outputs.

Feature and subset JSON include `warnings` when nonempty and `error` when set. Strict feature JSON import validates diagnostics. `PartitionSourceDataLayer::toJson()` remains the raw root array; `toServiceJson()` wraps it in `{type: "SourceData", partition, mapId, mapgetLayerId, data, timestamp, ttl?, warnings?, error?}`. All service JSON envelopes expose `timestamp` in Unix microseconds and optional `ttl` in milliseconds. Python exposes `warnings`, `add_warning`, `set_warnings`, and `to_service_json` alongside ordinary tile TTL methods.

`PartitionFeatureLayer::newFeature()` still rejects duplicate identities before allocating. It throws `DuplicateFeatureIdError`, including the retained canonical identity, rejected ID parts and partition key. Producers that support best-effort conversion may catch only this exception at the individual source-record boundary.

Binary readers and writers must both use protocol 6.6, including exact schema
bindings, typed scalars and version-2 incoming manifests. Error and empty-tile
expiry reuse the existing timestamp and TTL fields. Incompatible SQLite tile and
string-pool caches are cleared by the normal startup compatibility check.

### Incoming inspection ownership

A layer schema declares forward relation families: `ownerType`, stored relation
`name`, `targetTypes`, converter-backed `complete`, and `locality` (`same-container`,
`may-cross-container`, or `unknown`). `LayerSchema::relationDeclarations()` reads
these contracts from produced feature roots; a referenced feature type is not an
owner merely because its identity is known. There is no incoming opt-in flag.

The service derives `incomingRelationTargetTypes` and
`incomingRelationCoverageUnknown` from authorized readable providers. Absent/open
metadata means unknown coverage, not proof that no relations exist. See
[Incoming Relation Discovery](#incoming-relation-discovery) for scoped result
statuses and completeness rules. The native shared graph and its explicit JSON
Schema projection preserve the same declarations.

`IncomingRelationCollection` identifies backend-associated source relation ordinals and
supporting snapshots. `FeatureInspectionView` retains the selected target and each original
source model, validates their map/partition and association identities, and exposes source
handles. It does not append inverse relations to the target or change normal feature JSON,
SIMFIL queries, filtering, styles or GeoJSON export. Restricted snapshot cloning also retains
attribute-point sequence geometry hosts when the host feature was not selected explicitly.


<!-- mcp:
title: "Scalar types and extracted result ownership"
keywords: ["enum", "bitmask", "speed limit", "special values", "projection", "provenance", "units"]
-->
### Scalar Types And Extraction

An ordinary scalar acquires its type from its concrete parent field or array
element. Enum names, units, integer encoding, bounds, ordinary ranges and named
special values describe the same raw value rather than replacing it. A speed
value of `255`, for example, can remain numerically `255` while its type marks
it as unbounded. Unknown, variable and saturated states have separate meanings;
a consumer must not silently place those values on an ordinary speed gradient.
A unit is present only when the producer can establish it, not guessed from a
field name.

Known string-valued enums remain strings. If the source can supply an unrecognized
numeric enum code, its schema admits that numeric branch explicitly and the code
is preserved. Named values supplement, rather than incorrectly close, a type
that also accepts continuous numbers. Bitmasks are a dedicated scalar kind;
zero, combined masks, aliases and all 64 raw bits survive serialization.

The native leaf representation stays compact. Explicit concrete object/array
bindings disambiguate aliases and unions. `Feature::setSchema()` selects an
admitted concrete root before populating its containers; raw
`SourceDataCompoundNode::setSchema()` binds the corresponding decoder type.
Both reject foreign or unknown types.

`PartitionSubsetLayer` continues to store `values[expression][result]`. The shared
simfil `copySequence()` path preserves typed compound containers, wraps a scalar
only when its evaluated `Value` carries type provenance, and leaves computed
unqualified scalars ordinary. Typed-scalar and bitmask columns belong to the
inherited ModelPool. There are no result-specific schema trees, per-row type
side tables or guessed destination types. The pool retains exact referenced
graphs once and remaps IDs when a result combines different graphs. Readers must
supply all those installed bindings before decoding the result.

<!-- mcp:
title: "Scoped incoming relation discovery"
keywords: ["incoming", "relation", "inspection", "reverse", "scope", "completeness"]
-->
### Incoming Relation Discovery

Producers declare stored **forward** relation families and typed targets on
produced feature roots. Finalization derives reverse possibilities; no incoming
opt-in flag or second inverse relation registry is needed. Reference-only feature
types do not become producing layers. Source-owned relation identities and
ordinals remain authoritative.

The service searches the selected target partition and compatible readable,
authorized provider partitions of the same map. It checks partition kind, tile
level and target identity contracts. It does not scan the whole map, infer a
cross-partition routing rule from a type name, or manufacture target-owned copies
of relations. Secondary references remain bounded to the selected snapshot.

An incoming manifest reports `scope` (provider partition keys) and `status`:

| Status | Meaning |
| --- | --- |
| `no-possible-family` | Known forward inventories contain no eligible family. |
| `complete` | Discovery completed within the reported scope, including zero matches. |
| `partial` | Some declarations, provider loads or conversion coverage are unknown, or a limit was reached. |
| `unsupported-scope` | A family exists but cannot be searched in the supported partition/identity scope. |

The retained `complete` boolean is true only for the first two states. It never
claims global completeness. `issues` explains incomplete discovery, and expiry
includes dependencies that yielded no matches. The catalog's
`incomingRelationTargetTypes` and `incomingRelationCoverageUnknown` are small
service-derived hints; backend authorization and scope checks still apply.

## Spatial coverage metadata

A layer may publish `spatialExtent`, an array of geographic regions. Each region
has `bounds: [west, south, east, north]` in WGS84 degrees and may have an
`exterior` ring and `holes` (arrays of `[longitude, latitude]` pairs).
East smaller than west denotes an antimeridian crossing. A supplied exterior is
authoritative; its hole interiors are excluded and all ring edges are included.
A tile touching the shape is included. Every region contributes.

`coverageComplete: true` explicitly authorizes negative filtering only when the
metadata validates. Missing/false completeness or malformed
optional metadata leaves spatial requests unrestricted. Present authoritative
`spatialExtent: []` with completeness true means known empty. Otherwise the
legacy `coverage` grid ranges/bitmaps supply the shape (an empty list with explicit
completeness true also means known empty); an empty `filled` mask
still means the whole rectangle. Geographic extents override their legacy grid
approximation, preserving holes. Coverage resolution is independent of requested
data resolution. `serviceMetadata: true` identifies nonspatial service metadata
and exempts it from exclusion.

Sources whose availability differs by data level may additionally publish
`coverageByLevel`, for example:

```json
{"13": {"coverage": [33588352], "complete": true},
 "15": {"coverage": [], "complete": false}}
```

Keys identify requested data levels in `0..15`, independently of the encoded
coverage cells' grid resolution. This map takes precedence over the aggregate
`coverage` and `spatialExtent` for admission, selection, overlay bounds and picking.
An absent level is unknown. An empty entry with `complete: true` is known empty;
an incomplete entry never authorizes exclusions at that level. Unknown coverage
on another level does not disable a complete level's filter. The aggregate
`coverage` remains a conservative overview for consumers without level selection.
Service metadata is exempt regardless of this map. Source-specific index-level
selection belongs in the producer; the evaluator consumes the resolved domains.

`CoverageQuery` in the native model interprets these rules for both the service
and erdblick's WASM boundary. It provides compact rectangles and original-region
bounds without expanding an entire large rectangle into individual cells.
Uncertain add-on composites are marked incomplete pending full contributor union.

Polygon validity uses robust orientation at full input precision: translating a
small polygon must not turn it into unknown coverage. `CoverageQuery::overlappingPolygons()`
returns the first overlapping pair of geographic polygon-region indices (bbox-only regions are excluded), including shared
boundaries and respecting holes/dateline wrapping. This is a producer validation
helper; generic mapget coverage still accepts unions of overlapping regions.
