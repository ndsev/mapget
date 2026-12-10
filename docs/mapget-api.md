# HTTP / WebSocket API Guide

Use `/tiles` to retrieve complete source partitions and `/filter` to select
features, attributes, relations or shape points on the server. Interactive
renderers use the returned subsets for search, styling and selection.

The opt-in [MCP API](mapget-mcp.md) exposes `POST /mcp`, `GET /mcp/info`,
OAuth resource metadata, native data/schema/query/diagnostics tools, and browser
actions over the existing interactive WebSocket. Native tools work without an
open browser; partition extraction reuses service scheduling and authorization.
MCP is disabled unless `--mcp local` or `--mcp oauth` is supplied (or
equivalent `mapget.serve.mcp` YAML / `HttpServiceConfig::mcp` settings).

Datasource access requires a matching `auth-header` alternative, when configured,
AND every `auth-claims` requirement. HTTP/WebSocket claims come only from an
explicitly trusted authenticating proxy; an arbitrary claims header or bearer
token on an ordinary REST route does not establish identity. This applies to
catalog/schema discovery, tiles, filtering, locate, object discovery and
attachments, including cached and indirect requests. See
[configuration](mapget-config.md#restricting-access-with-auth-claims) for the trust setup.
Global `/status` and `/status-data` remain global diagnostics; configuration
endpoints retain their separate administrative policy.

## Base URL and stream formats

JSON requests use `Content-Type: application/json`. `/tiles` and `/filter`
support:

- `application/binary`: the versioned `TileLayerStream` format.
- `application/jsonl`: one JSON value per line.
- a top-level `responseType` of `binary`, `jsonl`, or `json`; `json` is an
  alias for JSON Lines.

For a Python datasource, use the mapget wheel built for your native host's
mapget revision. The server, datasource and browser WASM reader must agree
on the stream's **major and minor** versions. This train uses 6.6: a sparse
column identifies individual readings in feature subsets. A 6.5 reader
rejects these frames. The MapSchema codec is versioned separately: declaring
per-occurrence continuations selects codec 11 for that artifact. Spatial extent
policies also add explicit terminal exclusion statuses.

`/filter` JSON Lines interleaves status records with payload records. Select
payloads by `type: "PartitionSubsetLayer"`; do not assume the first line is a
layer. Its `partition` is tagged for tiles and objects. Dependency field
`sourceTileKey` retains its historical spelling but contains a generic
`MapPartitionKey`, including `object/<id>` for object sources.

`Accept-Encoding: gzip` enables response compression. Binary clients may send
`stringPoolOffsets`, keyed by datasource `stringPoolId`, to suppress string
pool entries they already possess.

Streaming responses require HTTP/1.1 and use chunked transfer encoding. Both
keep-alive and `Connection: close` requests are supported: `close` closes the
connection **after** the complete response, not before asynchronous results
arrive. Clients must consume the terminating chunk (and gzip trailer when
compressed); an early disconnect cancels the outstanding request.

Tile `MapPartitionKey` values retain four parts:

```text
<LayerType>:<percent-escaped mapId>:<percent-escaped layerId>:<signed tileId>
```

The removed stage suffix is not accepted.

## Object partitions

All payload requests use the same `/tiles`, `/filter`, and `/interactive`
paths. Tile-only callers may retain `tileIds` and `priorityTileIds`. Generic
callers use `partitions` and `priorityPartitions` instead:

```json
{
  "requests": [{
    "mapId": "City",
    "layerId": "Road",
    "partitions": [{"kind": "object", "id": "18446744073709551615"}]
  }],
  "responseType": "binary"
}
```

A tile partition is `{"kind":"tile","id":131073}`. Object IDs must be
unsigned decimal strings, never JavaScript numbers. Do not supply both
coverage forms. Priority partitions must belong to the requested set. The
layer's advertised `partitionKind` must match every requested partition.
C++/Python clients serialize the tagged form, including tile requests.
Exact roots and feature-ID restrictions accept `partition` instead of
`tileId`. `/locate` accepts optional `layerId` and `partition` restrictions;
its candidates/results use `partitionKey`. Object keys have the form
`Features:City:Road:object/18446744073709551615`.

Attachments accept a URL-encoded tagged JSON `partition` query parameter in
place of `tileId`. Binary feature, subset and source-data payloads carry the
same identity; string pools remain datasource-owned, not object-owned.

Object filtering is object-local: no tile halos, adjacent-object matching,
or automatic cross-partition relation-target fetches. Intra-object relations
and point groups are supported. External references remain in the source
model, but unresolved relations are not synthesized into drawable outputs.
Grouping never merges members from different objects, even if they share a
spatial grid cell. Generic two-way relation ownership uses stable endpoint
identity rather than the tile-only southwest rule.

The [model guide](mapget-model.md#tile-and-object-partitions) defines the
identity/metadata contract; the [developer guide](mapget-dev-guide.md#object-datasource-integration)
explains discovery, scheduling, and a runnable datasource example. The tile
examples below remain valid; use the tagged alternatives for object layers.

### `POST /objects/discover`

Discover associations without loading or converting object payloads:

```json
{
  "requests": [{
    "mapId": "City",
    "layerId": "Road",
    "tileIds": [536870912, 536870913]
  }]
}
```

Use valid packed tiles at the layer's `tileAssociationLevel`. An optional
`sourceId` has the same routing/assertion meaning as on payload requests.
Batches contain 1..256 discovery tiles; responses preserve their input order.
The endpoint applies datasource authorization before scheduling discovery.

```json
{
  "responses": [{
    "mapId": "City",
    "layerId": "Road",
    "tileId": 536870912,
    "status": "success",
    "objects": [{"id": "18446744073709551615", "bounds": [11, 48, 12, 49]}],
    "message": "",
    "timestamp": 1789632000000,
    "ttlMs": 5000
  }]
}
```

Each input tile gets one response. `bounds` is optional WGS84
[west,south,east,north]; west > east denotes an antimeridian crossing.
Bounds are informational; they neither clip the payload nor define its anchor.
Duplicate object references within one association list are removed on the
wire. `success` with an empty list means known empty coverage; `unavailable`
means missing association data; `failed` reports a backend, authorization,
metadata or admission error. Failed/unavailable results contain no objects.
Malformed request syntax returns HTTP 400. Per-tile failures remain in the
HTTP 200 batch so other discovery tiles can succeed.

`timestamp` is Unix milliseconds; `ttlMs` describes association freshness,
not object-payload freshness (zero means no expiry). Responses use
`Cache-Control: no-store`; consumers explicitly retain associations according
to this freshness. Mapget does not add a second unbounded association cache.
Clients form the union of discovered IDs and request wanted objects through
the ordinary payload/filter paths. A disappeared discovery tile does not
remove an object still referenced by another visible tile.
Do not reuse the feature GeoJSON timestamp unit here: feature-layer JSON
timestamps are Unix microseconds, whereas discovery timestamps are milliseconds.

Discovery uses the global worker cap and datasource concurrency permits.
Pending discovery is bounded to 4096 jobs; overload/removal/shutdown produces
failed results rather than retaining an unbounded callback queue. No second
worker pool is created. Running datasource calls must finish before shutdown.
The bound is service-wide, not per session, and counts pending queries, not
the number of object references returned. Discovery requests are neither
coalesced nor cached by mapget. Keep batches small when latency matters: this
endpoint returns one ordinary JSON response after **all** its queries finish,
not a stream of early results.

Discovery is independent of `/interactive` sessions and their outbox gates.
Closing the discovery HTTP connection does not cancel submitted queries.
Invalidating/removing a map fails its queued discovery jobs; running calls
can still complete with old associations. Clients must discard responses for
superseded catalog/view state. Datasources must impose their own I/O timeouts.

Remote datasource servers expose a different, single-query version of this
endpoint: `{ "layerId": "Road", "tileId": 536870912 }` returns one discovery
result directly, without `requests`/`responses` wrappers. This is the
service-to-datasource protocol, not the client-facing API above.

<!-- mcp:
title: "Datasource discovery contract"
keywords: ["sources", "initialization", "not ready", "failed source", "layer catalog"]
hint: "This is the HTTP contract. Native MCP source discovery exposes a compact projection; query coverage and schema separately."
-->
## `GET /sources`

`/sources` returns the datasource catalog as a JSON array. Ready entries
contain `sourceId`, `stringPoolId`, `mapId`, `mapFormat`, `schemaId`, small layer
metadata, coverage, and supported zoom levels. Feature types, ID compositions,
and feature-model schemas live in the separately retrieved schema artifact.
`stringPoolId` is the serialized string namespace; it is not datasource
routing identity.

Only one primary datasource may advertise a given map. Add-on datasources may
augment that primary source. Requests normally identify a map and layer;
`sourceId` is an optional assertion/routing override for clients which already
know the catalog entry.

By default the endpoint waits for the current datasource reload. Use
`?blocking=false` to receive initializing and failed catalog placeholders.
Unchanged ready sources remain ready during a reload and retain their
`stringPoolId`; only new or replaced instances need initialization. A catalog
revision change does not itself imply a dictionary change. Clients must still
reset dictionary-dependent data when a source's actual `stringPoolId` changes.
Catalog entries include:

- `status`: `initializing`, `ready`, or `failed`;
- `statusMessage`, optional `progress`, and `retrying` (initialization recovery);
- `configIndex` and configured datasource `type`.

Responses carry `X-Mapget-Sources-Revision` and an `ETag` of
`"sources-<revision>-<visible-source-digest>"`. Validators include the authorized
source IDs, so a changed identity cannot reuse a broader catalog at the same
revision. Responses are `Cache-Control: private, no-cache`; `If-None-Match` may
produce `304 Not Modified` only for the same visible catalog.

Both 200 and 304 responses include `X-Mapget-Sources-Config-Status` (`ok` or
`error`). A rejected configuration leaves the last accepted catalog available;
`X-Mapget-Sources-Config-Message` carries an ASCII, single-line explanation capped
at 1024 bytes. The detailed server log retains the original message. Unchanged
invalid input does not keep advancing the catalog revision. Restoring valid
input clears this status. An unavailable datasource type is instead a terminal
failed row in an otherwise accepted configuration, with `retrying: false`.

## `GET /schema`

Resolve a ready source's exact immutable schema before constructing or parsing
its feature/source/subset partitions:

```http
GET /schema?sourceId=datasource-0&schemaId=<percent-encoded-schemaId>
Accept: application/octet-stream
```

Both parameters are required, nonempty, and at most 4096 bytes each. Use the
`sourceId` and `schemaId` from the same catalog entry. `mapFormat` describes the
source format but is **not** a lookup key or a substitute for `schemaId`;
two providers with the same format can have different projected contracts.
The request never chooses a schema by a caller-supplied format description.

Successful responses contain the binary `MapSchema` artifact, not JSON Schema
or a tile stream. It includes its versioned envelope, exact identity, private
schema dictionary, and native model columns. Readers validate the complete
artifact and expected identity before installing it. The current transport
accepts artifacts up to 64 MiB. This dictionary is independent of the
datasource's streamed `StringPool`.
The size check applies to the encoded artifact; it does not impose an allocator
budget on schema construction or the transient encoding buffers.

| Status | Meaning |
| --- | --- |
| `200` | Complete binary artifact for the current authorized source binding. |
| `304` | Authorized binding exists and `If-None-Match` matches. No body. |
| `400` | Missing, empty, or oversized selector. |
| `404` | Source is absent, not ready, unauthorized, removed, or bound to another token. |
| `503` | Bounded work queue is full or shutting down; retry later. |
| `500` | Artifact serialization failed. |

An artifact-digest ETag supports `If-None-Match`, including weak validators,
validator lists, and `*`. Responses use `Cache-Control: private, no-cache,
no-transform` and `Vary: *`: immutable bytes do not grant source access. Every
request, **including a conditional request or an encoded-cache hit**, checks
source authorization and the current exact token. Unknown and unauthorized
bindings return the same `404` without an ETag. A source removed or rebound
while encoding is rechecked before publication. Re-fetch the catalog after a
stale binding; do not reinterpret old numeric type IDs under a new schema.

Encoding runs outside the HTTP event loop and catalog locks on the bounded
service worker pool. The HTTP representation cache retains at most its most
recent encoded artifact; response streams share those bytes without full-body
copies. Active transmissions remain valid after cache eviction.

`/status-data` includes the public endpoint's encoded buffers under
`memory.transport.schema-artifacts`: `allocated-bytes` counts shared allocations
once across the cache and active responses, `retained-cache-capacity-bytes` is
the cache-only subset, and `max-artifact-bytes` advertises the codec limit.
These allocations contribute once to known ownership. Decoded graph storage
remains part of service metadata accounting, not this transport subtotal.

### Remote datasource boundary

`DataSourceServer` exposes `GET /schema?schemaId=...` for its one initialized
datasource. This is the trusted remote/process protocol, not the public
source-authorization endpoint; secure that listener at the deployment boundary.
`GET /info` advertises only the small metadata and artifact reference. The
datasource server encodes off its I/O loop with one lazy worker and at most
32 admitted schema requests. Its conditional/cache/binary behavior matches
the public endpoint.

`RemoteDataSource` and `HttpClient` resolve the advertised artifact during
initialization, before exposing usable metadata. An authorized conditional
binding check precedes reuse of the shared decoded-content cache; concurrent
misses coalesce by exact identity and failures remain retryable. Model metadata
constructors and binary layer readers never perform network I/O. Legacy inline
`featureTypes` and `featureModelSchema` inputs still normalize into a local
`MapSchema`, but canonical catalogs no longer emit those redundant fields.

Schema requests use a 30-second network timeout, as does `RemoteDataSource`'s
initial `/info` request. `HttpClient`'s initial `/sources` request does not set a
network timeout or expose initialization cancellation. `RemoteDataSource` checks
initialization cancellation around network requests and during shared schema
waits; a cancelled waiter exits without cancelling a loader still used by another
source. A synchronous network request already in progress may wait until its timeout.
The current HTTP client buffers the response before
the 64 MiB decoder check, so this is not yet a pre-buffer network byte limit.

`HttpClient::getSchema(sourceId, schemaId)` fetches/revalidates the exact artifact.
`HttpClient::sourceCatalog()` returns initialized catalog dictionaries retaining
their real source IDs, including add-ons sharing a map ID. `sources()` retains
its typed C++ return value. Installed schema owners are supplied to the binary
reader for cross-layer projected values; unknown identities fail explicitly.

## `GET /schemas` and `GET /schema/inspect`

`/schemas` returns `{ "schemas": [...] }`: one row per exact currently authorized
artifact, with `mapSchemaId`, descriptive `mapFormat`, layer roots, produced
feature roots, cached graph statistics, and authorized `consumers`. A consumer's
`role` distinguishes the published effective graph from a provider's native
contract; composed consumers also list their constituent identities/formats.
`ownerInstances` and `retainedBytes` count distinct in-memory owners, even if
independent owners have equal content identities. These capacities are not RSS.
Retired graphs are weakly observed for aggregate memory accounting, not retained
or exposed as an authorization-free historical catalog.

`statistics.counts.physicalTypes` and `queryContexts` separate stored value
definitions from generated query contexts; `types` is their total consumption
of the shared ID namespace, whose maximum is `statistics.limits.typeId`.
Layer and feature roots use numeric `typeId` and report `open` and
`reachabilityComplete`. A layer's presentation `category` is `Features`,
`SourceData`, or `Metadata`; the last category is explicitly a heuristic for
SourceData layer names beginning with `Metadata-`, not another transport type.
Layers report `pointSeriesCount` and `pointCodecCount`; a produced feature
reports its own `pointSeriesCount`. These counts describe the schema. Open a
declaration or codec with `/schema/inspect` to read its contents.

`/schema/inspect?mapSchemaId=<exact-artifact>&typeId=<numeric-type>` returns
one native descriptor's metadata and `fields`, `elements`, `alternatives` links.
Children carry `$ref` type IDs rather than recursively expanded graphs, so
shared and cyclic types are safe to explore. Field links retain edge-specific
`required` and `role` metadata, plus shallow native `descriptor` facts (`kind`,
`typename`, `nullable`) for useful labels without fetching descendants. Native
`enumCount`, `namedValueCount` and up to three `namedValueNames` distinguish
symbolic values from numeric alternatives without copying large value tables
onto every edge. Expanding the type returns its complete value metadata.
Numeric previews retain `numericDomain` bounds, unit, encoding and conversion
metadata, with at most two `ordinaryRanges` and their full `ordinaryRangeCount`.
The UI labels these as raw ranges and shows scale/offset separately; it does not
reinterpret them as converted display values. Exact large integers remain lossless.
Opening a produced feature root also returns its
`featureTypes` contracts: ID compositions, production status and source-owned
forward relation declarations with explicit completeness/locality. An absent
relation inventory is not an assertion of no possible relations.
Where present, descriptors also report `baseTypeId`, composition mode, field
aliases, multimap field edges, and `annotationBytes`. A physical attribute's
`descriptor.attributeOwners` identifies each named use and its measurement
count. Its optional `attributeQueryTypeId` points to a generated query context,
not a second stored attribute.

Add `layerId=<layer>&find=<name>` to search descendants of the selected `typeId`
instead of opening its descriptor. This uses the same `LayerSchema::find`
implementation as MCP `mapget_query_schema(find=...)`: case, spaces, underscores
and hyphens are ignored; field names, producer type names, enum symbols and named
constants are ranked together. Lookup-only context edges are not traversed.
The result contains `items`, `complete`, `reason`, and `discovery`, plus the exact
artifact/layer/root identity. Items include `typeId`, kind/type, representative
path segments and matching symbol previews; a type can occur on more paths
than the response lists. Search returns at most 32 types and is bounded to
100,000 work units, two seconds and one MiB. Partial scans or omitted matches
are explicitly marked; an empty partial response does not establish absence.
Use a narrower root or search term rather than treating partial results as a
complete inventory. The `find` term is limited to 128 bytes.

Read `items` for ranked physical types and `pointMeasurements` for matching
attribute uses in the same response. For
feature-root searches, pass `featureType` as well, particularly when roots
share a type. Search by use-site attribute/layer, feature, output field, codec,
unit, geometry, marker tag, or the term `pointMeasurements` for all matching
series. For additional pages use the declaration view with the **same**
`layerId`, `typeId`, `featureType` (if given) and `find`.

**Declaration views.** All calls below are `GET /schema/inspect` with the exact
`mapSchemaId`. Unless listed, a `typeId` is neither needed nor meaningful.

| `view` | Selectors | Result |
|---|---|---|
| `pointMeasurements` | `layerId`; optionally `featureType`, then both `attributeLayer` and `attribute`; optional `find`, `typeId`, `offset` | A page of bindings with geometry and output names. Each `index` is local to this exact artifact **and layer**, not a type ID. |
| `pointMeasurements` | `layerId`, `series=<index>` | One full declaration in the layer JSON interchange vocabulary, plus `attributeTypeId` when there is a physical payload. Paths are arrays of literal field names. Codecs are referenced by name. |
| `codecs` | `layerId`; optionally `after=<name>` | Layer codec names and code counts, including registered but unused codecs. Continue with `nextAfter`. |
| `codecs` | `layerId`, `codec=<name>`; optionally `offset` **or** `raw=<signed decimal>` | Table-only versus affine fallback, scale, offset, and exact entries with declared values, status or bounds. Raw codes are returned as decimal strings, including full 64-bit values. An empty exact lookup means no explicit entry, not that the reader should ignore the fallback. |
| `identities` | `offset`, or `identity=<feature type>` for detail | Map-wide identity names and their actual producing layers, or one identity's primary and alternate reference ID compositions. An identity can legitimately have no producer in this map. |
| `incomingRelations` | `featureType`; optional `layerId` checks production membership | Forward families in this artifact that explicitly declare this target type, even a reference-only identity; includes declaring layer, source type, locality and completeness. `undeclaredFeatureLayers` counts layers with no relation inventory. This is not a search for relation instances in tiles. |
| `typeKeys` | optionally `layerId`, case-sensitive `prefix`, `offset` | Registered keys and type IDs in the map-wide or selected layer namespace. Same-spelled keys can bind different IDs. |
| `annotations` | `typeId` | Retained type annotations; the encoded block is limited to 32 KiB before decoding. Reading the physical descriptor never requires reading the block. |

Series, identities, registered keys and codec code tables return at most 32
rows per page. Continue with the returned `nextOffset` rather than counting
hits: a filtered series page can scan 256 declarations and return **zero**
matches plus a continuation. A null cursor means the list is exhausted.

The status page's **Schemas** tab uses these endpoints. The overview includes
subsystem name/version pairs and can be filtered by format, module, version or
consumer. **Explore** opens a focused view with a Back button and a bookmarkable
`#schemas/<artifact>[/<layer>/<root>]` fragment (with a final feature name if
two bindings share the same root ID), hiding the overview and monitoring
graph while exploring. A searchable layer/type navigator
selects one root at a time. It starts with **Features**; **Raw Source Data** and
**Metadata** are separate category choices. Open/partial contracts are explicit.
The inventory and artifact details separate physical types, query contexts and
remaining type-ID capacity. Equal format labels may have different layer
inventories, so navigation always retains the exact artifact identity.
Open **Point measurements → Browse … point series** on a feature, or expand
**Named attribute uses** on a physical attribute, to see bindings distinguished
by feature, attribute layer and geometry. Open a row for raw paths, position,
sampling, applicability, outputs and marker semantics. Named codecs load only
when opened. An empty panel means the selected use has no declared series. Inspect its
physical type to see which fields the datasource stores. **Artifact,
versions, consumers and memory** also provides the map-wide identity index,
registered schema keys and direct type-ID lookup.
Use **Find in root** to search types and declarations below the root. Use
**Filter immediate members** to narrow the children of one expanded node.
Named values retain optional physical `rawValue` ordinals separately from their
logical values. Nullable types get a compact label; real alternatives remain
individually navigable even when their labels happen to match.
Ordinary polling never traverses every schema type or loads map partitions.
Type IDs must always be interpreted within the exact artifact returned by the
inventory.

Both endpoints check datasource authorization. Removed, inaccessible or stale
artifacts return 404; malformed selectors return 400. An inventory changing during
collection returns 409; retry the snapshot rather than combining generations.
Inventory traversal has a 16,384-step/two-second budget; non-search type inspection is bounded to
16,384 work units, two seconds and a one-MiB response. Over-budget requests
return 413: narrow the selection or retrieve the authorized binary artifact.
Responses are
`Cache-Control: no-store`. Binary `/schema` remains the source-bound installation
API; a format description is not an authorization token.

## `POST /tiles`

`/tiles` streams complete feature/source-data partitions. Erdblick uses this path
only for explicit, short-lived inspection fetches; normal map rendering uses
`/filter`.

```json
{
  "responseType": "binary",
  "stringPoolOffsets": {"my-string-pool": 312},
  "requests": [
    {
      "mapId": "Tropico",
      "layerId": "WayLayer",
      "tileIds": [545554572],
      "priorityTileIds": [545554572]
    }
  ]
}
```

Each request has:

- `mapId`, `layerId`, and an ordered `partitions` array (or tile-only `tileIds`);
- optional `sourceId`;
- optional `priorityPartitions` (or tile-only `priorityTileIds`), which must
  reference requested partitions and affect scheduling only;
- optional `featureIds`: partition/id groups used by the inspection boundary;
  each group accepts tagged `partition` or legacy `tileId`, not both.

The restricted form is:

```json
{
  "requests": [{
    "mapId": "Tropico",
    "layerId": "WayLayer",
    "tileIds": [545554572],
    "featureIds": [{
      "tileId": 545554572,
      "ids": ["Road.545554572.1001"]
    }]
  }]
}
```

At most 4096 distinct canonical feature IDs are accepted per envelope. The
service may load/cache the complete source tile internally, but only the named
features cross this response boundary.

The common binary header and service JSON identify the catalog provider by
`sourceId`. A response restricted to feature IDs retains that provider, even
if no requested feature exists. For a shape-point pick, request the recorded
provider and partition, find the canonical feature ID, then look up the original
geometry and vertex ordinals. A missing host or out-of-range ordinal yields no
pick. Matching the provider does not prove that its data has not changed.

`tileIdsByNextStage` and filter fields are rejected. Close the HTTP connection
to cancel an in-flight stream.

## `POST /filter`

`/filter` evaluates an ordered multi-channel definition over one or more
complete source-tile sets and streams immutable `TileSubsetLayer` outputs. A
REST definition lives on the envelope; source requests only select coverage:

```json
{
  "responseType": "jsonl",
  "channels": [
    {
      "channelId": "roads",
      "scope": "feature",
      "featureTypes": ["Road"],
      "featureFilter": "properties.frc <= 4",
      "entryFilter": "typeId == 'Road'",
      "featureFields": [
        "properties.name",
        "properties.category"
      ],
      "entryFields": [],
      "geometryTypes": 6,
      "geometryName": "centerline",
      "rewrite": false
    }
  ],
  "bindings": {
    "selected": false,
    "threshold": 12.5
  },
  "requests": [
    {
      "mapId": "Tropico",
      "layerId": "WayLayer",
      "tileIds": [545554572]
    }
  ]
}
```

REST identity defaults to an empty `filterId` and generation zero.
Interactive filters require both fields.

### Channel evaluation

Give each channel a unique `channelId`. Choose its `scope` for the rows you want
(the default is `feature`):

| Request scope | Rows |
|---|---|
| `feature` | Selected features. Put projections in `featureFields`. A point-grid group returns `group` rows. |
| `attribute` | An attribute occurrence and its selected validity on an admitted feature. |
| `relation` | Stored relations, using the channel's `relation` options. |
| `shapepoint` | Original vertices of the selected geometries. |
| `shapepoint-attribute` | Individual readings at those vertices. These also use the `shapepoint` result channel and carry a sample locator. |
| `auto` | Feature or attribute rows, according to the schema's interpretation of `entryFilter`. |

Use `featureTypes` and `featureFilter` to select the host features and the
geometry selectors to constrain the geometry used by the scope. Then
`entryFilter` selects individual rows in that scope. `featureFields` run on
the owning feature; `entryFields` run on the row, where available.

Filters and projections compile against the schema for their context.
Set `rewrite: true` to normalize `entryFilter` with
`LayerSchema::normalizeSearchQuery()`. For relation and both shape-point
scopes, leave `rewrite` at its default, `false`.

If a client has already prepared a search against a schema, send its exact
`schemaId`, explicit scope and predicates with `rewrite: false`. Before
requesting tiles, the server compares that ID with the selected datasource.
A mismatch asks the client to prepare the search again.

A predicate matches if it produces any truthy SIMFIL value. An empty
sequence, `false`, `null` and undefined do not match on their own. Numeric
zero is a value: a heading of zero degrees matches `$heading`. If evaluation
fails for one candidate, the channel reports an issue and continues.

Since binary protocol 5.3, `values` and `hostValues` contain **one array per
requested expression**, preserving every result in evaluation order. Examples:
`[]` is an empty sequence; `[null]` is one null; `[{"name":"Road"}]` is one object;
`[[1,2]]` is one array-valued result; `[1,2]` is two scalar results. These are
individual expression slots, so a complete two-expression `values` might be
`[[42], [{"name":"Road"}]]`. Compound values are copied into the subset's
model, not stringified or retained as pointers into a source tile. Native
undefined is distinct from null; its JSON representation is `{"_undefined":true}`.

To distinguish a failed projection from a successful empty sequence, check
`valueErrors` or `hostValueErrors`. The failed slot is empty; its error gives
the zero-based `expressionIndex`, the `stage` (`compilation`, `evaluation` or
`materialization`) and a `message`. The channel also aggregates issues. Copying
a compound result requires its field names to exist in the destination
dictionary. A missing name or exhausted budget fails the entire slot.

Use `bindings` for SIMFIL constants and overlay fields. Values may be null,
booleans, signed 64-bit integers, finite floating-point numbers or strings.
For example, the server accepts `9223372036854775807` and rejects
`9223372036854775808` as out of range.

<!-- mcp:
title: "Filter shape-point contexts"
keywords: ["shapepoint", "original vertex", "curvature", "slope", "$pointIndex", "$pointCount", "$heading", "$attributes"]
-->
### Shape-point contexts

Use `scope: shapepoint` to get one row per selected original vertex. This
channel selects vertex 1 of each Lane line named `ADAS` and requests its
curvature. `geometryTypes` is a bit mask on the source geometry (`2` selects
lines). A concrete `geometryName` matches exactly; omit it or use `"*"` to
visit all names. Grouping, relation options and `pointCloudMaxPoints` belong
to other scopes.

```json
{
  "channelId": "lane-curvature",
  "scope": "shapepoint",
  "featureTypes": ["Lane"],
  "geometryTypes": 2,
  "geometryName": "ADAS",
  "entryFilter": "$pointIndex == 1",
  "entryFields": ["$attributes.LaneAdasLayerWithGeo.CURVATURE.*.curvature"]
}
```

Use `$feature` for the host, `$geometry` for the selected geometry and
`$attributes.<layer>.<name>.*` for the occurrences that cover this vertex.
Omit `entryFilter` to receive vertices even where a measurement is missing.
The [DrivePath example](shape-point-measurements.md#where-a-drivepath-stores-its-speeds)
shows how coverage and interpolation determine the reading.

Two named fields are useful for drawing direction arrows. Request them by name
in a predicate or projection:

- `$pointCount` counts all original vertices in this geometry or visible slice,
  including coincident vertices. Select the last one with
  `$pointIndex == $pointCount - 1`.
- `$heading` gives the horizontal direction along a line in degrees clockwise
  from true north, in `[0, 360)`. At a bend it bisects the incoming and outgoing
  great-circle bearings; at an endpoint it uses the one available direction.
  It uses distinct horizontal neighbours in the original line, including ones
  the filter dropped. A non-line geometry, isolated vertex or undefined
  tangent (such as a U-turn) gives `null`; a northbound tangent gives zero.

Each `shapePointEntries` row carries `featureId`, `geometryOrdinal`,
`sourceGeometryType`, optional `geometryName`, `pointIndex` and a three-component
`position`. The corresponding context names are `$geometryOrdinal` and
`$pointIndex`. A pick uses the host and these original indices in the source
partition identified by the local dependency. Filtering changes row numbers;
coincident vertices still have distinct original indices.

### One row per measurement

Use `scope: shapepoint-attribute` to select or style each reading separately.
For example, this channel requests the value, status, raw record indices and
line heading for each curvature reading on a Lane's ADAS line:

```json
{
  "channelId": "lane-curvature-readings",
  "scope": "shapepoint-attribute",
  "featureTypes": ["Lane"],
  "geometryName": "ADAS",
  "pointSeries": {"attributeLayerType": "LaneAdasLayerWithGeo", "attributeType": "CURVATURE", "field": "curvature"},
  "entryFields": ["$sample.value", "$sample.status", "$sample.contributors.*.recordIndex", "$heading"]
}
```

The optional `pointSeries` object accepts these selectors:

| Key | Match |
|---|---|
| `attributeLayerType` | Regular expression matching the **whole attribute layer name**. |
| `attributeType` | Regular expression matching the **whole attribute name** on that layer. |
| `field` | Exact name of a decoded output, such as `curvature`. |

All three selectors are optional; a supplied selector must be a nonempty string.
Omitted name selectors match any name. Omit `field` to use the sole distinct
output for each matching layer/attribute on the selected feature and geometry.
If a binding has several outputs, the channel lists their names in a
`pointSeries.field` issue and skips that binding; select one by name to retry.
An unmatched or absent reading contributes no row. A status-only reading
does contribute a row.

Use `$sample` for the reading and `$attribute` for the occurrence that supplied
it. The entry context also exposes `$name`, `$layer`, `$attributeIndex`,
`$fieldName` and `$candidateIndex` by name, alongside the vertex fields.
For example, `"sampleLocator":{"attributeIndex":0,"fieldName":"curvature","candidateIndex":1}`
identifies the second curvature reading of occurrence 0 at this vertex.
Candidates are numbered **before** `entryFilter`. For example, two curvature
records decoding to `-0.15296` appear together in the vertex projection
`[[-0.15296, -0.15296]]`. The per-reading channel returns two rows, with
candidate indices 0 and 1 and contributor record indices 0 and 1. Use the
locator together with the host, original geometry/vertex indices and local
source dependency to pick either reading. HTTP and interactive requests use
the same row format; only per-reading rows carry a locator.

<!-- mcp:
title: "Filter attribute contexts"
keywords: ["attribute scope", "validity", "feature scope", "attributeIndex", "validityIndex"]
-->
### Attribute contexts

Attribute rows expose the attribute as their root and add:

- `$feature`: owning feature;
- `$layer` and `$name`: attribute layer/name;
- `$attributeIndex`;
- `$hasValidity`;
- `$validityIndex` and `$validityCount`.

The explicit validity bit distinguishes an attribute with no validity from the
first validity of an attribute which has one. Effective validity geometry is
copied into the returned `AttributeValidityEntry`.

<!-- mcp:
title: "Filter geometry selection"
keywords: ["geometry selector", "semantic geometry", "boundary", "centerline", "validity geometry"]
-->
### Geometry selectors

`geometryName` is either a concrete semantic name such as `centerline`, or
`"*"` for all applicable names. Omission also means wildcard. `geometryTypes`
is an independent bit mask.

Geometry names are model semantics. Mapget does not interpret names as
high/low fidelity and has no LOD gate. A presentation which wants fewer
features uses an ordinary attribute filter such as FRC/PRC.

### Point-grid grouping

The initial grouping operator is feature-only:

```json
{
  "channelId": "merged-points",
  "scope": "feature",
  "featureFilter": "typeId == 'Sign'",
  "geometryName": "position",
  "group": {
    "kind": "point-grid",
    "origin": [0, 0, 0],
    "cellSize": [1.5, 1.5, 1.5]
  },
  "entryFields": [
    "count($features.*)"
  ]
}
```

For tile layers, the service scans the ordered request plus its required contribution halo once
in source-major order. Each scanned tile submits point contributions to their
canonical output cells. An output is emitted atomically after its own source
and every required halo contribution are terminal.

For object layers, contributions stay within each source object, without halo
loads or merging across objects. The source object is the only dependency of
its output. A grid cell shared by two objects therefore yields separate groups.

The group context is rooted at the deterministic representative feature and
adds `$features`, a direct array of participating feature model pointers.
`GroupEntry` contains representative geometry, representative feature ID, all
member IDs, the stable cell key, and projected values. Attribute grouping and
multi-input grouping are not supported.

### Stored relations

A relation channel carries relation options:

```json
{
  "channelId": "topology",
  "scope": "relation",
  "featureFilter": "typeId == 'Intersection'",
  "entryFilter": "name == 'connects'",
  "geometryName": "*",
  "relation": {
    "namePattern": "connects.*",
    "recursive": true,
    "mergeTwoway": true
  },
  "featureFields": ["typeId"],
  "entryFields": ["name"]
}
```

For tile layers, `recursive: true` follows stored relations through local tiles and resolves at
most one hop across a tile border. Target tiles are fetched synchronously
inside the sparse relation-resolution job; their features become endpoint
entries in the origin output subset. They are not emitted as independent
output tiles unless requested.

`mergeTwoway` pairs reverse descriptors. Exact-root/selection traversal is
owned by the selected origin; if both endpoints are explicit roots, the first
root in request order owns the pair. Generic tile display uses permanent
south-west endpoint ownership. If the permanent owner tile is outside the
requested output set, the pair is omitted rather than temporarily reassigned,
so panning cannot display the same relation under changing owners.

Generic cross-layer or cross-level targets remain owned by the source output.
Exactly-once ownership is per filter definition, not global across independent
clients or presentations.

Object layers traverse relations only inside the source object. Unresolved
targets do not trigger locate or additional partition loads. Generic object
display selects the owner by stable endpoint identity, not geographic position;
exact-root ownership follows the same selected-origin rule as tiles.

Relation contexts expose the stored relation as root and add `$source`,
`$target`, `$twoway`, and `$relationIndex`. The index is the descriptor's
stable ordinal in its source feature and lets a focused presentation select
one exact relation without treating a frontend pseudo-ID as a feature ID.

Exact roots are supplied on a source request:

```json
{
  "mapId": "Tropico",
  "layerId": "WayLayer",
  "tileIds": [545554572],
  "roots": [{
    "tileId": 545554572,
    "featureId": "Intersection.545554572.42"
  }]
}
```

An alternating key/value ID array plus `typeId` is also accepted.

### Result contract

Each output `TileSubsetLayer` carries `filterId` and `generation`. Its lifetime
is the original timestamp/positive TTL pair of the contributing local, halo,
or relation-source tile with the earliest absolute expiry. If none has a
positive TTL, the subset does not expire. It also inherits source `info()` and
contains:

- ordered channels and their concrete scope/field schemas;
- typed `FeatureEntry`, `AttributeValidityEntry`, `RelationEntry`,
  `ShapePointEntry` or `GroupEntry` arrays;
- source dependencies with `sourceTileKey`, `sourceFeatureCount` and `sourceId`;
- scalar `Filter/Entries/*#count` statistics and
  `Filter/Geometry/Vertices#count` for cheap pre-deserialization accounting;
- aggregated issues and SIMFIL traces;
- optional GLB attachment name.

Definition, binding, or exact-root changes advance the interactive generation.
Ordinary pending-set amendments and TTL refreshes retain it. A filtered output
is identified by `(filterId, generation, output MapTileKey)`; mapget rejects a
same-generation definition/root mutation while any overlapping output remains
active, queued, or handed off.

## `GET /attachment`

Attachments use a separate data channel:

```http
GET /attachment?mapId=Tropico&layerId=Display&tileId=545554572&name=island.glb
```

`sourceId` is optional. A successful response uses the datasource-supplied
MIME type and an ETag. Clients should revalidate with `If-None-Match`; the
server returns `304` when unchanged. `404` means no such attachment, `403`
means unauthorized, and `503` means the request was aborted.

Mapget coalesces in-flight production. The Erdblick transport retains bytes
only while active `TileAttachmentRef` users exist; there is no unpinned warm
attachment cache in the initial implementation.

## `GET /interactive`

Send a replacement window over the WebSocket listing the outputs your client
is still waiting to install. Pull the resulting binary frames from
[`/interactive/payload`](#getpost-interactivepayload). Keep the rest of the
viewport in the client so you can choose what to request next as the view changes.

An interactive message contains `requests`, optional envelope-level
`filterId`, `generation`, `channels`, optional `bindings`, and optional
`stringPoolOffsets`. The filter definition may be on the envelope and is
inherited by each request:

```json
{
  "filterId": "view-7",
  "generation": 4,
  "channels": [{
    "channelId": "roads",
    "scope": "feature",
    "entryFilter": "typeId == 'Road'"
  }],
  "requests": [{
    "mapId": "Tropico",
    "layerId": "Display",
    "tileIds": [545554572, 545554573]
  }]
}
```

**Size one window.** Read `requestWindow` from the initial or a subsequent
`RequestContext`. The current limits are `{"maxPartitions":128,"maxBytes":1048576}`
for one complete replacement in one WebSocket text message, across all groups. Each entry
in `partitions` (or `tileIds`) costs one slot, including repeated entries; an
empty group costs one. The byte limit includes the UTF-8 message, map/layer/filter
names repeated in output keys, and filter definitions inherited by groups.
Roots, bindings and priorities contribute to the metadata size too. An older
server may omit `requestWindow`; clients can still send bounded replacements.

**Refill on installation.** For a viewport of 200 partitions, send up to 128
highest-priority pending outputs in one replacement, fewer if you reach the byte
limit first. As your client installs tile or subset payloads, replace those
keys with the next pending outputs. Keep the keys you still need from the
previous window. On a pan, drop keys that have left the view. To withdraw
everything, send a complete `{"requests":[]}`; the server accepts this even
at capacity. `Status.allDone` reports backend completion. Payloads may still
be queued or in transit at that point.

**Handle a refusal.** A rejected proposal leaves the last admitted window in
place. For a window admission refusal the server discards the proposal and sends
`Status` with that `requestId`, `allDone:true`, `requests:[]` and an
`admission` object:

| `admission` | What the client should do |
| --- | --- |
| `{"code":"window_exceeded"}` | Reduce the number of outputs or the metadata, then send the smaller complete window. |
| `{"code":"busy","retryAfterMs":250}` | The proposal fits. After the indicated delay send the window you want **now**. Retrying is the client's responsibility. |
| `{"code":"unsupported_chunk"}` | Do not retry the fragment. Construct the current complete window without the top-level `chunk` field. |

**Breaking change in 2026.6.0.** Mapget no longer assembles indexed request
messages (`chunk.index` / `chunk.isLast`). Any proposal containing `chunk`,
even `{"chunk":null,"requests":[]}`, is rejected, not treated as a withdrawal.
If upgrading a custom client, do not just strip `chunk` from old fragments:
each would replace the preceding one and cancel its omitted keys. Deploy the
window-aware client before or alongside the backend. Both WebSocket routes
(`/interactive` and the legacy `/tiles`) follow this rule. WebSocket frame
fragmentation, HTTP streaming/payload pulls and the binary tile format are unchanged.

**Track applied state.** A completed replacement preserves overlapping work,
prunes omitted keys and starts additions. Repeating a key while its work is
active, its frame queued or its handoff current is idempotent. Omitting a
handed-off key releases its record. Repeating an expired key follows the normal
cache/refresh path: expiry is the value's timestamp plus positive TTL. With
missing or zero TTL the handoff lasts until omission or disconnect.

Admitted replacements enter a latest-wins mailbox and are reconciled outside
the WebSocket I/O thread. A newer replacement can
supersede an earlier one before it is applied; that earlier one may receive no
`RequestContext` or status. Use `requestId` to identify the applied state.
Protocol 4 removed `renewals`, `deliveryEpoch` and `deliveryEpochs`; the
server rejects requests containing those fields.

The request window limits admission of incoming work. Separate soft **outbox**
watermarks pause new jobs originating only from this session while it has too
many frames or bytes queued. Already-running and coalesced jobs can still
finish and queue their frames. Draining payloads below both watermarks reopens
that gate. These controls use the existing binary tile stream.

Server control messages are binary VTLV frames:

- `RequestContext`: JSON with `requestId`, opaque UUIDv4 `clientId`, catalog revision and `requestWindow`;
- `Status`: per-request state and final `allDone`;
- `SourceCatalogChange`: catalog revision/progress notifications;
- `ActionControl` (type 9): UTF-8 JSON for the separately versioned browser-action
  relay. This control type is not a tile request or a tile payload.

Since protocol 5.3, `clientId` is a cryptographically random, canonical lowercase
UUIDv4 string. It stays unchanged for the lifetime of its WebSocket connection;
reconnect creates a new ID. The server announces it in an initial `RequestContext`
with `requestId: 0`, without waiting for a tile request. Treat it as opaque
everywhere, including diagnostics.
Numeric IDs are no longer accepted. If handshake/session state is lost, the server
closes the connection instead of reconstructing it with empty authentication headers.

Per-partition load-state records use tagged `partition` identity, for tiles
as well as objects. Do not assume that a control record's identity is a numeric
`tileId` just because the request used the legacy coverage spelling.

`GET /tiles` remains a WebSocket alias for stale reverse-proxy deployments.
It does not change `POST /tiles` semantics.

## `GET|POST /interactive/payload`

Query parameters:

- `clientId`: required UUID string from `RequestContext`;
- `waitMs`: long-poll timeout, up to 30 seconds;
- `maxBytes`: pre-compression batch budget, capped at 64 MiB;
- `compress=1`: allow gzip when `Accept-Encoding` also permits it.

Responses are `200 application/octet-stream`, `204` on timeout, or `410` when
the session has gone away. A missing or malformed UUID returns `400`.
`/tiles/next` remains a deployment-compatibility alias with identical validation.
All payload responses, including errors, use `Cache-Control: no-store`.

Payload pulls do not yet check authenticated session ownership: knowing a live
UUID permits draining its queued data. Random IDs prevent practical guessing, not
leakage. Do not publish IDs in status pages or log them in proxy/access logs; use
HTTPS remotely. Disconnect invalidates the ID. This accepted limitation does not
replace the authenticated same-owner checks required for MCP actions.

<!-- mcp:
title: "Feature lookup and locate"
keywords: ["locate", "feature ID", "secondary identity", "canonical ID", "feature reference"]
-->
## `POST /locate`

`/locate` resolves secondary or canonical IDs:

```json
{
  "requests": [
    {
      "mapId": "Tropico",
      "typeId": "Road",
      "featureId": ["roadLocationId", 64774998151332387]
    },
    {
      "mapId": "Tropico",
      "featureId": "Road.545554572.1001"
    },
    {
      "mapId": "TargetMap",
      "typeId": "Road",
      "id": {"tileId": 33587669, "roadId": 42}
    }
  ]
}
```

Requests may also restrict lookup with `layerId` and a tagged `partition`.
Unauthorized sources are excluded before invoking datasource locate and again
before loading candidate partitions. An inaccessible target returns no matches,
including when another caller has already warmed its cache.
The response contains a parallel `responses` array. Each resolved result
includes `partitionKey`, tagged `partition`, `layerId`, and
`canonicalFeatureId`. Tile results additionally retain the legacy `tileId`
field containing the four-part key string; object results do not.
For example, an object result's identity fields are:

```json
{
  "partitionKey": "Features:City:Road:object/18446744073709551615",
  "partition": {"kind": "object", "id": "18446744073709551615"},
  "layerId": "Road",
  "canonicalFeatureId": "Road.18446744073709551615.1"
}
```

Canonical strings and named parts are resolved against the target layer's ID
compositions before datasource dispatch. The named `id` form is the same object
exported for foreign feature references; it requires `mapId` and `typeId` and
must not also contain `featureId`. Named parts are reordered by the matching
composition; missing required parts, unknown parts, and incompatible values do
not resolve. Only layers producing the requested type are considered, not layers
which merely declare its identity for references. Datasources only plan
candidate partitions and portable selectors; mapget loads candidates through its
normal cache/coalescing path and returns concrete primary feature identities.
Discovery is not a general feature-to-object index: object locate still needs
datasource-provided candidates. The object-local filter does not automatically
invoke locate to resolve references outside its source object.
Portable selectors use exactly one of `canonicalFeatureId`, `typeId` plus
`featureFilter`, or `typeId` plus `featureIdExpression`. The latter evaluates
once per loaded candidate tile with `$features` and optional scalar `bindings`,
then resolves the returned canonical IDs through the tile's primary-ID index.
It is intended for secondary identities that would otherwise require a nested
full-tile expression for every candidate feature.

## `GET /location`

`/location?name=munich&limit=10` searches the configured place-name database.
The response remains an array of matches with a stable provider-qualified `id`,
display `name`, WGS84 `[longitude, latitude]` `lonLat`, `source`, `countryCode`,
optional `population`, and `aabb: [[west, south], [longitudeExtent, latitudeExtent]]`.
The limit defaults to 10 and is capped at 50 and `--location-max-limit`.
Names shorter than two bytes return no matches; names over 200 bytes are rejected.
This is place lookup, **not** `/locate` (map feature-reference resolution).

Use `/location?id=wof:85633111` to resolve one exact place ID, including its
boundary when available. The response is still an array, with zero or one result.
`name` and `id` are mutually exclusive; there is no geometry toggle.
Malformed/missing IDs return an empty array. Name search never reads boundary coordinates.

| Field | Meaning |
| --- | --- |
| `placeType` | WOF category, e.g. `country`, `region` (state/province), `locality` |
| `geometryAvailable` | Whether this prepared database retains an actual boundary |
| `geometry` | Optional GeoJSON `Polygon`/`MultiPolygon`, including holes/islands; returned by ID only |
| `attribution` | `name`, `url`, `licenseUrl`; display the credit and distribute the artifact's embedded notices |

An extent is not a polygon. Point-only places never receive fabricated boundaries.
A dateline-crossing extent has a positive eastward longitude span even when its
east edge is west of its west edge. The representative `lonLat` need not be the
bounding-box center. Geometry is quantized to NDS integer coordinates; ingestion
repairs invalid areas and removes collapsed rings/components. Optional simplification
preserves individual feature topology, not shared administrative edges. Preparation
parameters, source notices and repair statistics live in dataset metadata, not per-place JSON.

The endpoint returns `400` for contradictory/invalid options, `413` for a boundary
over the packed-byte, decoder-allocation or vertex budget, and `503` when the
database or worker capacity is unavailable. Lookup/decoding runs on service
workers, not the HTTP event loop. Defaults are 16 MiB packed input, 32 MiB decoder
allocations and one million decoded vertices; no partial polygon is returned.

Configure a prepared plazs format-1 artifact with `mapget serve --location-db`, or
bundle it as `mapget-places.sqlite` next to the binary/module. Raw WOF exports,
GeoNames and the former JSON-boundary database are not accepted. See
[offline gazetteer preparation](mapget-location.md). No runtime network geocoder,
SpatiaLite extension, Python or GIS library is required.

## `GET /status`, `GET /status-data`, and `POST /status-data/cache-report`

`/status` is the operational HTML dashboard. Its live tabs poll
`GET /status-data`, which contains service/cache metrics, datasource
construction state, memory ownership, and interactive queue/pull statistics.
The live endpoint deliberately never parses cached feature tiles. The
dashboard keeps only extracted numeric samples in the browser for its rolling
history graph; its selectable 30-second to 15-minute windows create no
server-side history or additional endpoint work. The active tab chooses a
contextual default, such as queued tile/filter work on Overview and process
RSS on Memory.

Within the `service` object, `queued-tile-work-items` counts request tile keys
that have not yet been admitted to a worker. Overlapping requests can each
contribute one pending work item until scheduler admission coalesces their
shared source key. `in-flight-tile-jobs` instead counts already-coalesced
source tiles awaiting completion.

`POST /status-data/cache-report` explicitly generates one point-in-time cache
report. It returns `featureTree` storage measurements and a
`tileSizeDistribution`, together with `generatedAtMs`, `durationMs`, and the
cache counters captured for that report. Cache reports are serialized,
concurrent callers share an active run, and the blocking traversal executes
outside Drogon's HTTP event loop. The dashboard retains the result in the
browser until the customer regenerates or reloads it; automatic refreshes do
not repeat the analysis.

The `memory` object presents process residency, allocator state, and
explicitly owned mapget state as distinct measurement domains:

- `process` reports RSS/peak RSS and platform-specific process or cgroup
  controls where available;
- `mapget` breaks down retained metadata, catalog, scheduler, active-filter,
  and telemetry capacity;
- `active-filters` attributes source models, output models, relation targets,
  evaluation temporaries, and orchestration state to individual filter jobs;
- `datasources` contains each datasource's optional cooperative retained-state
  estimate;
- `cache` and `transport` account loaded string pools, serialized tile blobs,
  SQLite-owned state, and queued REST/interactive response buffers;
- `allocator` identifies the active `backend` and provides `allocated-bytes`
  for live heap allocations. With jemalloc, `active-bytes` covers pages backing
  allocations, `resident-bytes` estimates allocator residency, and
  `metadata-bytes` describes internal bookkeeping. `mapped-bytes` and
  `retained-bytes` describe virtual address space, not physical RSS;
- `allocator-trim` reports whether periodic glibc heap trimming is supported
  and enabled, its period, attempt/success counters, and the most recent
  duration and free-arena samples. It is disabled with jemalloc, whose
  `allocator` object instead reports `background-thread-enabled`, worker
  count/runs and configured dirty/muzzy page decay in milliseconds;
- `reconciliation` contains diagnostic differences between allocator-live
  bytes, anonymous RSS, file/shared RSS, and known ownership estimates.

Container values are capacity-based lower bounds rather than allocator-exact
measurements. They must not be added directly to RSS rows. The reconciliation
residuals can indicate allocator fragmentation, thread stacks, opaque mappings,
or missing ownership instrumentation, but they do not identify leaks by
themselves.

Allocator statistics are sampled on demand. jemalloc's statistics epoch is
refreshed, but sampling does not purge memory or flush worker thread caches.
Its resident estimate is not measured process RSS; retained virtual address
space is normally purged or decommitted. Allocator rows overlap and must not
be added together. An unsupported allocator yields `allocator: null` and no
allocator-based reconciliation, rather than counters from an inactive glibc heap.

## `/cache/reset`

`POST /cache/reset` clears every cached Feature and SourceData tile for one
exact map ID. The JSON request body is:

```json
{"mapId": "Example/Map"}
```

The endpoint is disabled by default. It is available only when mapget starts
with `--allow-cache-reset` and at least one
`--cache-reset-auth-header HEADER=REGEX` gate. A request must satisfy that global gate and the target
map's ordinary datasource `auth-header` and `auth-claims` gates. Header names are matched without
case sensitivity, values use full regular-expression matching, and multiple
configured alternatives are ORed.

A successful reset returns `204 No Content` after the cache and scheduler
boundary has been crossed. Invalid input returns `400`, a disabled or failed
global gate returns `403`, an unknown or caller-inaccessible ready primary map
returns `404`, and an invalidation failure returns `500`. Feature checks happen
before map lookup so an unauthorized caller cannot use the endpoint to probe
configured map IDs.

The operation is local to this mapget process. It does not clear datasource-
internal caches or notify other browser sessions.

## `/config`

<!-- --8<-- [start:config-endpoints] -->

`GET /config` returns:

- `schema`: the datasource configuration JSON Schema;
- `model`: the current editable datasource portion of YAML;
- `readOnly`;
- `datasourceConfigUnavailable` and its stable reason;
- caller-specific server capabilities such as `capabilities.cacheReset`;
- read-only public sections registered by the embedding application.

Sensitive password/API-key fields are represented by stable masked tokens.
Unavailable reasons include `getConfigDisabled`, `configPathUnset`,
`configFileMissing`, `configFileOpenFailed`, `configParseFailed`, and
`configValidationFailed`.

Configuration writes are accepted only when the server starts with
`--allow-post-config`:

- `POST /config` accepts a complete datasource model that satisfies the
  returned schema. Mapget preserves real secrets represented by masked tokens,
  writes the datasource-model portion, preserves unknown/public top-level YAML
  sections, and reloads the datasource catalog.
- `PATCH /config` accepts exactly `{"path":"/...","value":...}` plus an
  `If-Match` header containing the current full-file revision. The path is an
  opaque identifier and must exactly match a field writer registered by the
  embedding application; Mapget does not provide arbitrary JSON/YAML patching.
  A successful response returns the same path, the writer's canonical value,
  the new revision, and a matching `ETag`. Public-field writes use the same
  atomic whole-document replacement and revision safeguards without reloading
  datasources.

Because capabilities can vary with request headers, `GET /config` responses
include `Cache-Control: private, no-store`.

<!-- --8<-- [end:config-endpoints] -->

## Tile diagnostics and expiry

Binary tile headers and JSONL responses preserve nonfatal `warnings: string[]` independently of `error`. A tile with warnings and no error is usable. Feature-restricted responses, addon enrichment and filtered outputs preserve relevant warnings, including warnings from dependencies that yielded no matching entries. Nonlocal filter warnings identify their source partition. Source-data service JSON uses a `SourceData` envelope with the raw roots under `data`; the in-process source-data `toJson()` API remains an array.

Fatal tile values are cached for at most `mapget.serve.error-tile-ttl` seconds (default five), using ordinary `timestamp` and `ttl` metadata. Service JSON envelopes expose both too (`timestamp` in Unix microseconds, `ttl` in milliseconds). Filtered outputs propagate their dependencies' errors and earliest expiry; healthy outputs still complete normally. Successful empty source tile/object payloads are similarly bounded by `mapget.serve.empty-tile-ttl` (default one hour). Per-source `error-tile-ttl` and `empty-tile-ttl` override these globals. Zero disables expiry for that outcome, overriding positive producer TTLs; positive policies preserve shorter producer lifetimes. Zero does not prevent eviction or manual invalidation, and another contributor can still expire a whole add-on composition. Empty filter/inspection matches inherit their source lifetimes rather than receiving this cap independently. Consumers renew only still-retained, expired values. A failed tile must not suppress unrelated new viewport coverage. Invalid filter definitions and request-level failures remain request errors, not expiring tile values. Stateless requests terminate with their diagnostics; the server does not keep them open through an outage.

Catalog snapshots and source-change deltas expose a `retrying` boolean for datasource **initialization**. It stays true while a failed constructor is waiting or attempting recovery, then clears on success or terminal failure. The lifecycle status remains `failed` until ready. Constructor retry policy and browser transport reconnection are independent of runtime tile expiry.


### Explicit point-cloud visualization channels

Layer metadata may publish optional `defaultVisible: false` for alternative
representations which should start hidden. Clients retain saved user visibility
in preference to this default; omission preserves their existing defaults.

A feature-scope, point-only filter channel may set `pointCloudMaxPoints` to an
unsigned 32-bit integer. A positive value limits each candidate feature's
matching point geometries together. Objects within the quota retain every point,
including duplicates. Larger objects retain exactly the requested number of
original records, spaced evenly through source order, including both endpoints
when the quota exceeds one. Quotas are independent across features and channels. Feature membership and projected expressions are
evaluated on the source model before selection. Grouping and relation channels
cannot use this option.

Omitting the field preserves ordinary filtering. Zero explicitly requests exact
backend geometry. The field participates in subscription identity, so changing
it starts a new filter generation. When a positive-quota channel materializes
candidate features, result info includes `PointCloud/SourceRecords`,
`PointCloud/DeliveredRecords` and `PointCloud/Representation`. Counts include
repeated channel instances. The representation is `visualization/proportional-v1`.
This visualization option does not change the
canonical feature model or make an explicitly approximate source layer exact.

### Deferred incoming inspection

`POST /filter` supports `relation.traversal: "incoming"` for relation families derived
from the provider's forward feature-model declarations; no incoming opt-in is required. It is an inspection operation: regular
outgoing relation filters retain their existing behavior. Interactive incoming traversal
is rejected.

```json
{
  "channels": [{"channelId": "incoming", "scope": "relation", "relation": {"traversal": "incoming"}}],
  "requests": [{"mapId": "Map", "layerId": "RoadSurface", "partitions": [{"kind": "tile", "id": 545379780}],
    "roots": [{"partition": {"kind": "tile", "id": 545379780}, "featureId": "RoadSurface.545379780.101"}]}]
}
```

The envelope contains one layer request, with at most 16 exact roots and 16 partitions.
The service discovers authorized providers in the same map and **same tagged partition**,
including configured composite contributions. It uses schema declarations to restrict
both provider layers and relation names. Secondary IDs may use the normal locate selectors
against the already loaded target snapshot; this never schedules another partition load.
Recursion, two-way merging, filters, projections, geometry selection and point grouping
are unsupported in this mode.

The response sends ordinary feature snapshots, then typed incoming manifests, terminal
filter status, and EndOfStream. The binary stream uses message type **10** for the manifest;
JSONL sends the same manifest object as a line. Its `type` is `mapget.incoming.relations`
and `version` is `2`. Each manifest identifies `target`, `featureId`, required `snapshots`,
and `relations` containing the original `source` partition key, source `featureId`,
`relationIndex`, `name`, and resolved `targetFeatureId`. Relations remain source-owned.
`scope` lists admitted provider partition keys, including providers that returned no
matches. `status` is `no-possible-family`, `complete`, `partial`, or `unsupported-scope`.
The convenience `complete` flag is true for the first two states, strictly within
that scope. `issues` explains missing declarations, incompatible identity/partition
contracts, provider errors or limits. Unknown inventories are not evidence that
there are no incoming relations. Different tile levels or partition kinds are not
implicitly routed. Optional `expiresAtMs` includes empty provider dependencies.

Limits are 64 provider/snapshot keys, 4096 associations per target, 64 MiB retained models,
and 64 MiB snapshot output. Limiting source snapshots yields a consistent partial result;
an unavailable or oversized selected target fails the request. Catalog replacement invalidates
the response. Clients must require every promised snapshot, validate exact target ownership,
and observe successful termination before publishing the section. Cancellation aborts child
requests through the existing scheduler.

Native clients receive snapshots with `onFeatureSnapshot` and manifests with
`onIncomingRelations`; `FeatureInspectionView` validates and retains the bundle.
Python clients can call `Client.incoming_relations(map_id, layer_id, partition, feature_id)`.
The result exposes `target()`, `incoming()` and `collection()`.

## Request-scoped spatial extent limits

Spatial requests accept `spatialExtentPolicy`:

```json
{"defaultLimit": true, "maps": {"AnUnrestrictedMap": false}}
```

The map override wins over the default. Omitting the policy preserves legacy
unrestricted requests. The server obtains geometry from its current authorized
catalog; clients do not supply trusted exclusion geometry. `/tiles` request
items, filtered requests, `/locate`, and `/objects/discover` propagate this policy
to spatial child work. `/attachment` accepts its JSON serialization as the
`spatialExtentPolicy` query parameter. Service-wide metadata remains available.
Opaque object IDs remain unrestricted without sufficient spatial evidence;
association-tile discovery is restricted before datasource work.

Raw tile streams report excluded partitions with a Status record whose `type`
is `mapget.spatialExtent.status`, `state` is `OutsideSpatialExtent`, and
`excludedPartitions` contains tagged partition identities, alongside `mapId` and
`layerId`. Requests still terminate successfully; exclusions produce no synthetic
empty tile, cache entry, or TTL renewal. Filter status records carry
`excludedPartitions` and `spatialExtentRestricted`; clipped point-group halos also
produce a warning on the resulting subset. Discovery uses terminal
`outsideSpatialExtent`. An excluded attachment returns HTTP 422.

Policies are part of filtered-definition identity. Change the filter generation
when changing a policy. Interactive snapshots deliver the tile and filter roots selected by the client. A
change in display preferences alone does not invalidate retained outputs. Protocol version 6.4 adds these spatial
metadata, request and terminal-status contracts.

`mapget_get_coverage` exposes `coverageKnown`, `coverageComplete`, `coverageValid`,
`serviceMetadata`, and `geometryComplete`. Complete metadata and a complete
response are separate: response budgets may truncate returned geometry. A
geographic extent with all holes is atomic; legacy summary ranges do not contain
complete masks. Do not treat a truncated response as exclusion geometry.
For `coverageByLevel` sources, pass `level` to inspect the domain applicable to
that data level. The response includes `dataLevel` and the advertised `dataLevels`;
each returned range's `level` still describes its encoded grid resolution, which
can be coarser. Without `level`, ranges provide the aggregate overview. For sources
without level-specific domains, `level` continues to filter ranges by grid level.

`/locate` also returns `spatialExtentExclusions`, parallel to `responses`, containing
excluded candidate partition keys for each request. An empty match list with a
nonempty exclusion list reports an outside-extent result without fetching payloads.
