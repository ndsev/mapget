# Mapget Developer Guide

This guide describes complete source partitions,
server-evaluated subset layers, semantic geometry names, and lazy attachments.

## Components

- `libs/model` owns `PartitionFeatureLayer`, `PartitionSubsetLayer`,
  `PartitionSourceDataLayer`, feature-model nodes, SIMFIL integration, and the
  binary stream.
- `libs/service` owns datasource registration, complete source-partition caching,
  worker scheduling, object discovery, filtering, cross-tile coordination, locate, and
  attachment routing.
- `libs/http-service` exposes REST and interactive transports.
- `libs/http-datasource` runs datasources in another process/host.
- `libs/geojsonsource` and `libs/gridsource` are built-in providers.
- `libs/pymapget` exposes the same model/service contracts to Python.

`apps/mapget` wires these libraries into the CLI.

## Schema ownership and readiness

Build and finalize one `MapSchema` before publishing a usable `DataSourceInfo`.
Use `MapSchema::getOrBuild()` with a key derived from the complete format and
converter inputs to coalesce identical construction, then `setMapSchema()` to
bind runtime layer metadata. Builders can outlive an individually cancelled
waiter; capture inputs by ownership, never references to a datasource constructor
or its progress callback. Completed cache entries retain graphs weakly.

A published graph is immutable. Metadata and partitions share it; source reload
publishes a new snapshot instead of changing an ordinary shared pointer beneath
readers. Layer names match exactly. Feature ID definitions are registered once on
`MapSchema`, including identities whose target layers are unavailable. A layer
stores only produced-name/root associations; `newFeature(name)` links the canonical
identity to a layer-specific payload. There are no reference-only registration
lists or copied `LayerInfo`/`LayerSchema` identity vectors. Lookup forwards to the
map owner, so routing and feature creation must separately check production.
Conflicting same-name identity contracts are rejected map-wide. Open legacy
contracts remain usable for GeoJSON/custom sources without invented field facts.

Construct generic records through the mutable owner's typed factories and
`SchemaType`/`SchemaField` operations, not layer-level forwarding setters.
`FeatureSchemaType` and `AttributeSchemaType` add native envelope invariants over
that same storage. Native attribute binding publishes the actual named container
edge and its owner metadata together. A shared payload's declaration and its use
sites remain distinct; cloning a type does not clone its layer production or
attribute assignments. Thin legacy roots remain generic views, not pretend native
envelopes. `LayerSchema::mapSchema()` deliberately returns a const owner; retain the
original mutable owner while constructing a graph rather than casting it writable.

`SchemaType::kind()` packs the semantic name and structural affinities; nullability
can change its affinity bits without changing the type's meaning. Compare semantic
names with `SchemaType::kindNameId()`, and use `hasAffinity()` for runtime structure.
Compare complete packed kinds only when the exact affinity set is intentional.

Remote clients fetch the authorized exact schema separately before using catalog
metadata. Binary constructors take installed schema resolvers and do no network
I/O. Missing or mismatched schema identities are errors, including for cached
partitions. Protocol 6.3 includes self-describing foreign identities, shared
SchemaPool graphs and the revised static dictionary for enum raw-value metadata.
It rejects older streams before decoding their differently numbered fields.
MapSchema codec 7 embeds SchemaPool codec 4; native and WASM consumers must be
rebuilt together. Service schema composition, authorized
artifact inventory and weak owner accounting live in `service-schemas.cpp`, as
methods of the existing datasource registry rather than a separate schema service.

`LayerSchema::find()` owns bounded declaration discovery on a finalized graph.
Its private search execution visits enumerable edges, ranks fields/types/named
values, and returns representative paths with explicit completeness. MCP and the
status explorer's REST endpoint use that same implementation; the MCP adapter
alone adds tool-specific follow-up arguments. Keep authorization, exact-artifact
selection and post-encoding owner rechecks in each transport. Do not duplicate
graph traversal in the browser or turn status polling into schema enumeration.
The optional `test/status-page` Playwright suite exercises the embedded status
HTML independently of erdblick; native schema/search tests cover the API and
MCP/REST parity.

The [model contract](mapget-model.md#feature-model-schema) documents graph,
scalar provenance and incoming relation semantics. The [HTTP API](mapget-api.md)
documents schema retrieval; [Python schema views](mapget-python-schema.md)
describe owner-retaining access from bindings.

### Schema memory measurements

Service statistics count each registered `MapSchema` owner once, including its
dictionary, type columns and indexes; small metadata snapshots are counted
separately. Partition counters include typed scalars, bitmasks and schema
binding tables. These are capacity-based lower bounds, not a complete heap census:
binding wrapper/control-block allocations, temporary construction/codec buffers
and graphs retained only by retired partitions or clients are not fully attributed.

`memory.transport.schema-artifacts` reports the public HTTP service's encoded
buffer capacities once, including evicted buffers still held by active responses.
It does not include a separate datasource server's cache or client receive buffers.
The artifact-size limit is checked after encoding; it is not a bound on scratch
memory or all concurrent responses. Measure cold construction peaks separately
from retained graph capacity and distinguish process peak RSS from live allocations.

## Object datasource integration

Existing tile datasources can keep `fill(TileFeatureLayer::Ptr const&)` and
`fill(TileSourceDataLayer::Ptr const&)`: these are aliases of the generic
partition models. Object-aware fills inspect `layer->partitionId()` and use
`objectId()`; do not call `tileId()` for objects. Publish object addressing and
`tileAssociationLevel` in each relevant `LayerInfo`, including source-data
layers, and choose an explicit geometry anchor before inserting points.

Override `DataSource::discoverObjects(ObjectDiscoveryRequest const&)` to
return an `ObjectDiscoveryResult`. The default reports unavailable, not empty.
It returns associations only; ordinary fills still load object payloads.
Exceptions and invalid result bounds/TTL become failed discovery responses.
The scheduler shares datasource permits and worker threads with tile/object
loads, alternates discovery and payload selection, and cancels queued
association work on invalidation/shutdown. `/status-data` includes
`queued-discovery-jobs` and accounts queued request storage.

Remote/process sources use the same discovery hook through
`DataSourceServer::onObjectDiscoveryRequest`. Their `/objects/discover`
request is a single `{layerId,tileId}` query because the remote endpoint owns
one datasource; the public service endpoint supports map-scoped batches.
Remote `/tile` and `/attachment` accept the URL-encoded tagged `partition`.
Python exposes `PartitionId`, `PartitionKind`, `MapPartitionKey`,
`ObjectDiscoveryRequest`, `ObjectReference`, `ObjectDiscoveryResult`,
`ObjectDiscoveryStatus`, `Client.discover_objects`, and
`DataSourceServer.on_object_discovery_request`. Legacy tile model names refer
to the same Python classes; `Request`/`FilterRequest` accept PackedTileId or
PartitionId values in their existing `tiles` argument.

Feature-ID integer parts use signed int64 in the shared simfil model. For an
object's full uint64 identity, project its bits rather than converting through
a double; use the U64 ID-part declaration so canonical IDs format unsigned.
Native locate implementations return generic partition keys. Optional layer
and partition restrictions prevent guessing when several layers reuse IDs.

### Discovery and payload lifetime

There are two independent operations, not a new object-loading pipeline:

1. The client queries spatial associations using valid packed tiles at
   `tileAssociationLevel`. `Service::discoverObjects` validates routing,
   authorization, layer kind and level, then queues one discovery job per tile.
   The provider returns object IDs, optional bounds, and association freshness.
2. The client unions those IDs across wanted discovery tiles and sends tagged
   object partitions through `/tiles`, `/filter`, or `/interactive`. Ordinary
   source jobs load/cache complete objects and evaluate any attached filters.

An object has one `MapPartitionKey` per map/layer/payload type regardless of
how many discovery tiles reference it. Discovery neither fills objects nor
creates payload-cache entries. Object payloads use the existing cache and
in-flight coalescing index; discovery queries use neither. String pools remain
datasource-owned. A discovery tile never supplies an object's geometry anchor.

Association `timestamp + ttlMs` and payload `timestamp + ttl` are independent.
The former controls when a client refreshes its spatial associations; the
latter controls cache expiry and payload renewal. Removing an association
does not invalidate a cached object, and a client must retain an object while
another wanted discovery tile still references it. Zero TTL means no expiry
in either case. See the [cache guide](mapget-cache.md#object-partition-caching).

```mermaid
sequenceDiagram
  participant C as Client
  participant H as HTTP service
  participant W as Shared workers
  participant D as Datasource
  participant K as Partition cache
  C->>H: POST /objects/discover (association tiles)
  H->>H: Validate and allocate ordered batch slots
  H->>W: Enqueue discovery queries
  W->>D: discoverObjects (datasource permit)
  D-->>W: IDs, optional bounds, timestamp, TTL
  W-->>H: Complete each batch slot
  H-->>C: One JSON response after all queries finish
  C->>C: Union object IDs across wanted discovery tiles
  C->>H: POST /filter (tagged object partitions + channels)
  H->>W: Submit ordinary coalesced source jobs
  W->>K: Lookup MapPartitionKey
  alt Fresh cached payload
    K-->>W: Complete source object
  else Miss or expired payload
    K-->>W: No fresh payload
    W->>D: fill (datasource permit)
    D-->>W: Complete object with explicit geometry anchor
    W->>K: Cache complete object within configured limits
  end
  Note over W,D: Backend permit is released before filter evaluation
  W->>W: Evaluate channels and object-local groups/relations
  W-->>H: Completed PartitionSubsetLayer
  H-->>C: Stream string-pool delta and subset payload
```

The same payload jobs serve `/tiles` and interactive requests. The diagram
shows `/filter`; discovery is a separate REST exchange in all cases.

### Discovery execution and cancellation

Discovery and payload jobs share the global worker cap and each primary
datasource's concurrency limit. The scheduler alternates job kinds when both
are runnable. There is a service-wide limit of 4096 **pending queries**, not a
memory bound on returned association lists. Discovery has no interactive
session gate, deduplication, or separate worker pool. The public HTTP endpoint
aggregates at most 256 queries and responds only after all have completed.

`Service::discoverObjects` has no completion-thread guarantee:

- Validation/admission failures can call back before submission returns.
- Accepted queries normally call back on the worker executing the provider.
- Map invalidation/shutdown calls back for queued jobs on the thread performing
  that operation; jobs whose source disappeared may also fail on a worker.

Callbacks run outside the scheduler mutex. Capture owned state, synchronize
shared state, and keep callbacks short and nonthrowing. In particular, a
discovery worker retains its datasource permit until the callback returns;
waiting there for another service job can exhaust permits/workers. Payload
jobs, by contrast, release their backend permit before filter evaluation and
consumer callbacks.

There is no per-query cancellation handle, and disconnecting an HTTP client
does not remove its discovery work. Map invalidation/shutdown fails queued
queries but cannot interrupt a running provider call. Running discovery may
still publish associations from the previous catalog state; clients must
discard stale responses. Shutdown joins those calls, so providers need bounded
I/O timeouts. Payload filters retain their existing cooperative cancellation
and output-ownership checks; discovery does not replace that mechanism.

### Runnable object datasource

[`examples/python/object-datasource.py`](../examples/python/object-datasource.py)
serves one synthetic road object near Munich, with a full-range uint64 ID,
explicit anchor, and independent association/payload TTLs. It declares known
empty discovery outside that object's association tiles. It requires only the
mapget Python package and its ndslive-math dependency, not an NDS account.

From a mapget checkout, start the datasource and public service in separate
terminals:

```bash
python examples/python/object-datasource.py --port 9100
```

```bash
mapget serve --host 127.0.0.1 -p 9101 -d 127.0.0.1:9100
```

The datasource prints the discovery tile IDs. To exercise discovery and load
the union of returned objects through the public client:

```python
import mapget
from ndslive.math import PackedTileId

client = mapget.Client("127.0.0.1", 9101)
tile = PackedTileId.from_wgs84(11.57, 48.14, 13)
associations = client.discover_objects(
    mapget.ObjectDiscoveryRequest("ObjectExample", "Road", tile))
if associations.status != mapget.ObjectDiscoveryStatus.SUCCESS:
    raise RuntimeError(associations.message)
partitions = [mapget.PartitionId.object(ref.object_id) for ref in associations.objects]
if partitions:
    for layer in client.request(mapget.Request("ObjectExample", "Road", partitions)):
        print(layer.partition_id().object_id, layer.geojson())
```

Do not feed an object ID to `PackedTileId`, even when it fits in 32 bits.
Python keeps the object ID as an exact integer; JSON transport uses a decimal
string. The example's U64 feature-ID part uses a signed bit projection only at
`new_feature`, not for discovery or `PartitionId.object`.

The executable example is covered by `test-python-object-datasource-example`
(discovery, empty/error responses, JSON and binary object loading, filtering,
and cache reuse). Run it with
`ctest --test-dir build -R '^test-python-object-datasource-example$' --output-on-failure`.

## Development setup

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build
```

Useful options include `MAPGET_WITH_WHEEL`, `MAPGET_WITH_SERVICE`,
`MAPGET_WITH_HTTPLIB`, `MAPGET_ENABLE_TESTING`, and
`MAPGET_BUILD_EXAMPLES`.

### Native Linux allocator

`MAPGET_WITH_JEMALLOC` defaults to `ON` for native Linux server builds. CPM
downloads a checksum-pinned jemalloc 5.3.0 release archive, and its supplied
configure/Make build produces `bin/libjemalloc.so.2` with statistics and
background purging enabled. GNU Make is required even with a Ninja parent
build; Autoconf is not required. Cross-compilation, Windows, macOS and
model-only/WASM builds keep their platform allocator.

`mapget_target_use_allocator(executable)` links an embedding executable such
as MapViewer to the same allocator. Do not apply it to shared libraries or
Python extensions: the process must choose its allocator at startup. Ship
`libjemalloc.so.2` and `jemalloc-COPYING` beside the executable; the build
provides an `$ORIGIN` runtime search path. MapViewer's Docker packaging includes
both files. CMake installation places the library under the install libdir.

Use `-DMAPGET_WITH_JEMALLOC=OFF` for system-allocator comparisons and sanitizer
builds. `/status-data` detects which DSO actually supplies `malloc`, so loading
an unrelated allocator library cannot switch reporting away from the real
allocator. Python wheels do not link jemalloc or change interpreter allocation.

Allocator regression tests cover the linked and system-allocator executables,
`MALLOC_CONF` overrides, cross-thread C/C++ frees, and idle background purging:

```bash
ctest --test-dir build -R '^test.mapget.allocator' --output-on-failure
```

## Datasource contract

A `DataSource`:

- returns `DataSourceInfo` from `info()`;
- fills one complete `TileFeatureLayer` or `TileSourceDataLayer`;
- may implement cheap `locate()` planning for secondary IDs;
- may implement `discoverObjects()` for spatial association lookup on object layers;
- may implement `attachment()` for a named lazy payload.

`DataSource::locate()` returns candidate `MapPartitionKey`s plus a portable
in-partition selector. A selector is either an exact canonical feature ID, a typed and
schema-compiled SIMFIL `featureFilter`, or a typed `featureIdExpression` with
scalar bindings. `featureIdExpression` is evaluated once against the candidate
partition's `$features` view; its returned canonical IDs use the partition's
primary-ID index instead of evaluating a predicate against every feature. Planning must
be side-effect free and must not fetch, fill, or convert a partition. The service
loads every candidate through the ordinary cache/coalesced scheduler, applies
the selector to the complete partition, and only then decides missing versus
ambiguous. The same contract is used by public `/locate`, stored-relation
targets in tile filters, add-on composition, and `RemoteDataSource`. Object
filters deliberately do not expand their source-object boundary.

`DataSourceInfo::stringPoolId_` names the serialized string namespace. The
service catalog separately assigns `sourceId`. Only one primary datasource may
advertise a map; add-ons compose behind it. This constraint keeps
`MapPartitionKey` sufficient for cache and in-flight identity.

Config reloads reconcile ready registrations instead of tearing down the whole
catalog. `DataSourceConfigService` fingerprints parsed YAML structure, including
the complete descriptor, config path and shared non-source settings.
`Service::Impl::applyDataSourceConfig` reuses a ready row only when both its
effective `sourceId` and fingerprint match. The existing datasource, detached
metadata and scheduler registration remain intact; no dictionary ID is copied
onto a newly constructed instance. Withdrawn registrations invalidate their
maps. Newly ready add-ons also invalidate their composed primary map even if
its primary instance is retained; unrelated maps keep their cached tiles.

Completion commits one source-model snapshot and its coalesced recipients under
the scheduler lock, before invoking their callbacks outside it. A later reload
or add-on publication does not revoke those committed deliveries: even if the
first callback recomposes the map, the remaining recipients receive the same
old model and its pinned schema. Invalidation removes its cache entry; new work
uses the replacement registration, and descendant loads from an old request
cannot switch to it. Queued/in-flight abort callbacks are isolated individually,
so a throwing consumer cannot strand other requests or suppress catalog updates.

Failed or missing add-on contributions remain warnings on an otherwise usable
composite, with the contributor's error-tile policy applied before lifetime
composition. Positive policies cap the lifetime; zero contributes no retry
deadline. This includes synthetic roots for add-on-only layers. Successful empty
contributions use their empty-tile policy. Per-source overrides take precedence
over global settings, including explicit zero. The composed cache entry retains
the earliest finite dependency expiry: when it expires, all contributors are
loaded again, even contributors whose own policy is zero. No separate native
contribution cache is maintained.

The catalog remains in current YAML order and publishes a new revision.
Unfinished constructors retain the existing generation-based cancellation and
late-publication guards; they are not migrated between generations. Failed
rows are eligible for construction again. Fingerprints stay private and must
not become public datasource identities or string-pool namespaces.

There are no stages and no backend feature LOD. Datasources give
geometries stable semantic names. Validities which target a particular
geometry use the same name. A layer-local table represents up to 255 names in
one byte per geometry/reference.

Large GLBs should use `glbAttachmentName`. Keep any AABB/geometry nodes needed
for low-cost rendering decisions in the source tile. If a datasource must
build a GLB to discover those bounds, it may retain the completed bytes and
return them from `attachment()`; the initial contract does not require a more
complex manifest pipeline.

Built-in providers include:

- `RemoteDataSource` / `RemoteDataSourceProcess`;
- `GridDataSource`;
- `GeoJsonSource`.

See `examples/cpp/local-datasource` and `examples/python/datasource.py`.

### Shared payload cancellation

Slow native datasources can override `fill(tile, TileCancellationCheck const&)`
for feature and/or source-data partitions. Check the probe between expensive
phases and within long loops; throw `TileLoadCancelled` to stop without creating
a tile error. The old one-argument fills remain supported: default contextual
fills check before and after calling them, but cannot interrupt their work.
An override of `DataSource::get` must forward its trailing cancellation probe.

The probe belongs to the shared source job, not its first requester. Aborting
one request or removing one output must not interrupt another consumer of the
same partition. New requests join existing jobs when enqueued, including when
worker admission is blocked. When no consumers remain, or on map invalidation
or shutdown, the probe becomes permanently true and the in-flight key is
detached. A later request may start a replacement immediately. Cancellation,
epoch, and job-identity guards keep a late result from caching or completing
that replacement. The old job still holds its worker/source permit until it
unwinds; cancellation does not create additional worker capacity.

Datasource-internal single-flight caches need the same aggregation at their
own sharing boundary. Do not cancel a shared SQL read or decoded blob solely
because its initial tile job was cancelled while another job still needs it.
Probes must be cheap, thread-safe, nonthrowing and nonblocking; do not re-enter
the service or caches from a probe. Cancellation is cooperative: synchronous
remote requests and legacy providers finish their current call before the
post-call check, so I/O timeouts are still necessary.

## Model ownership

`PartitionFeatureLayer` and `PartitionSubsetLayer` both derive from
`PartitionFeatureModelLayerBase`. The base owns compact feature IDs, geometry
columns, source references, and the semantic geometry-name table.

`PartitionSubsetLayer` additionally owns:

- ordered `TileSubsetChannel` roots;
- typed feature, attribute-validity, relation, and group entry columns;
- dependency, issue, trace, and filter-identity data.

The channel aggregate arrays reference entries in layer-owned columns.
Channels provide typed `forEach*Entry` accessors and terminal `scope()`.
Relation rows reference supporting `FeatureEntry` endpoints; there is no
separate endpoint model class.

The value is mutable only while one output state constructs it. Consumers
receive an immutable serialized value. There is intentionally no `seal()`
defensive lifecycle in the initial implementation.

## Service, workers, and cache

The principal service requests are:

- `LayerTilesRequest`;
- `FeatureLayerFilterTilesRequest`;
- `AttachmentRequest`;
- `LocateRequest`;
- `ObjectDiscoveryRequest` (association lookup only).

The tile-named request classes also accept `PartitionId` values; their names
do not select a separate tile-only execution path.

`Service::Impl` composes a ready-source registry and one global
`ServiceScheduler`. All workers are homogeneous: each owns one source partition
through cache/backend loading and every attached direct or filter consumer. A
source's `maxParallelJobs` is a permit limit for backend access rather than a
number of dedicated threads. The payload job releases that permit before it runs
SIMFIL evaluation and result callbacks, allowing another worker to enter the
datasource without retaining the completed tile in a second queue. Add-ons
remain nested in the matching primary partition job and share its concurrency. The
service-wide worker cap is configurable with `--worker-count`; its default is
`clamp(2 * hardware_concurrency, 16, 32)`.

Complete source jobs are admitted in request order and sources are considered
round-robin. A worker claims the next `MapPartitionKey`, coalesces through the
in-flight tile index, reads the cache or invokes the datasource, caches the
complete result, and notifies every waiter.
`priorityPartitions` (or tile-only `priorityTileIds`) promotes requested keys. It does not add
coverage or change data semantics.

Requests may share an atomic work-admission gate which is fixed before
submission. A closed gate keeps that request's unscheduled keys queued while
workers continue with other requests. It does not detach the request from a job
selected for another live consumer, and backpressure does not suppress work
which has already started. Opening a gate calls `Service::notifyWorkAvailable()`
so sleeping workers reconsider the queued keys.

One coalesced source partition may serve ordinary tile consumers and several filter
requests. Those filters run sequentially on the worker that completed the partition,
and each source-local evaluation scatters immutable contributions to every
dependent output. Loaded source models therefore remain bounded by active
workers rather than accumulating in an independent evaluation queue.

Terminal worker failure must erase the in-flight entry and terminally notify
every waiter. A catch path which only logs is a request leak.

### Filter evaluation

`featurelayer-filter.cpp` owns source-local evaluation and deterministic final
materialization. `service-filter.cpp` owns the filter request API plus
`FilterRequestExecution`, including request-wide operators, cancellation, and
publication. The rest of the service implementation is split by ownership:

- `service-datasources.cpp`: ready registry and config-backed catalog lifecycle;
- `service-scheduler.cpp`: global workers, datasource permits, coalescing, and invalidation;
- `service-tiles.cpp`: ordinary tile request methods, tile jobs, add-on composition, and attachments;
- `service-locate.cpp`: locate candidate planning and result assembly;
- `service-discovery.cpp`: discovery routing/validation and submission to the shared scheduler;
- `service-statistics.cpp`: service and memory-accountability snapshots;
- `service.cpp`: the thin public `Service` facade.

```mermaid
flowchart LR
  Definition["channels + bindings<br/>ordered output coverage"]
  Union["source union<br/>tiles: outputs + halo/targets<br/>objects: requested objects only"]
  Cache[(complete source cache)]
  Scan["one scan per source partition<br/>all bundled channels"]
  Output["OutputTileState<br/>single-writer WIP subset"]
  Complete["group / relation completion"]
  Result["immutable PartitionSubsetLayer"]

  Definition --> Union --> Cache --> Scan --> Output --> Complete --> Result
```

Every channel first applies feature type, geometry, and `featureFilter` gates.
It then expands feature/attribute/relation candidates, applies `entryFilter`,
and evaluates projections. `featureFields` always run against the owning
feature; `entryFields` run against the terminal context.

All expressions are schema-compiled. `rewrite` controls only optional
`LayerSchema::normalizeSearchQuery()` processing of `entryFilter`. Native
SIMFIL truthiness is used. A candidate-local error becomes an aggregated
`FilterIssue`; request-level structural failures abort the request. Source tiles
carrying an error instead produce subsets with the original error, error code,
and lifetime. Their partially converted features are not evaluated, but every
requested channel is still initialized in its original position. Relation
completion can therefore accept an empty channel, and point-group completion
can retain healthy members from neighboring source tiles. An error on an output
is not a reason to skip all finalization or abort unrelated outputs. An expired
error tile can be loaded again after its datasource recovers.

`FilterRequestExecution` owns one bounded `SimfilExpressionCache` for the
request lifetime. Source scans, group/relation completion, and relation-target
selectors share immutable compiled ASTs through that cache, while each
source-local evaluator binds those ASTs to its own environment and retains
runtime lookup plans only for that worker. Cache keys include query/options,
schema identity, and the exact typed request bindings so compilation can be
shared across source tiles without crossing compile-time semantics.

Attribute contexts add `$feature`, `$layer`, `$name`, `$attributeIndex`,
`$hasValidity`, `$validityIndex`, and `$validityCount`.

Projection preserves one ordered result sequence per expression. Each slot is
a subset-owned `simfil::Array`, including zero-result and singleton cases.
`ExpressionEvaluator::Projection` retains evaluated values only until native
`ModelPool::copySequence()` materializes them into the destination. Objects,
arrays, scalar strings and undefined do not need a JSON roundtrip. Failed slots
are empty, with indexed compilation/evaluation/materialization errors; the
channel also retains aggregate issues. Dictionary mapping uses existing IDs
only: no downstream string-pool insertion or per-subset replacement dictionary.
Protocol 5.3 readers must consume this sequence shape, not the former scalar slots.

### Original shape points

To expose a measurement on a feature, [declare its record paths and geometry](shape-point-measurements.md#declaring-a-series).
The [DrivePath example](shape-point-measurements.md#where-a-drivepath-stores-its-speeds)
walks from two stored speeds to the 70 km/h reading at the middle vertex.

A shape-point channel selects original geometry vertices after its feature
predicate succeeds. Shape-point channels on the same feature share one
`ShapePointRange` per selected geometry, so different style rules can reuse
the geometry's coverage, distance and record indexes. The scan copies only
successful rows and their requested projections into the subset. Its temporary
point contexts expire at the end of the host-feature scan.

The lane curvature fixture produces the same bytes for native and WASM
consumer tests. With native tests enabled, regenerate it in a local directory.

```sh
cmake --build build --target generate-shape-point-fixture
build/bin/generate-shape-point-fixture build/shape-point-fixture
build/bin/generate-shape-point-fixture build/shape-point-samples --samples
```

`catalog.json` describes the source. `schema.bin` holds the MapSchema artifact
and `dictionary.frame` holds a complete framed string-pool message. The files
`source.bin`, `selected.bin` and `subset.bin` are raw partition payloads
from the production writers. `expected.json` records the original ordinals,
projection values, catalog provider and selected raw measurement for pick verification.

### Point groups

The initial group operator is feature-only point-grid grouping. For tile layers, the source
union contains requested output tiles plus the contribution halo. Each source
tile is scanned once in source-major order and publishes immutable
`FeatureLayerPointGroupMember` values to canonical cells.

The output's WIP subset may already contain local rows, but publication waits
for its own source and all required halo contributions. Group completion sorts
members deterministically, exposes the representative feature as root plus
`$features`, and emits representative geometry with all participating feature
IDs. Attribute grouping and multi-input grouping are intentionally deferred.

For object layers, the source union is exactly the requested object set:
there is no spatial halo. Grid membership is still computed from positions,
but each group remains owned by its source object. Members from two objects
never merge merely because they occupy the same grid cell. The output keeps
the source object's anchor and depends only on that object.

### Relations

Stored relation traversal records descriptors while scanning source roots.
For tile layers, missing cross-tile targets are fetched synchronously in sparse one-hop
resolution jobs. A cross-tile endpoint is copied into the origin output as a
supporting feature entry; the target source tile is not automatically another
output.

Target completion only snapshots terminal tile state while holding the filter
request's coordination mutex. Portable selectors are then grouped by target
tile, deduplicated, and evaluated outside that mutex. Their results are cached
for the request so repeated relation descriptors neither rescan the tile nor
block cancellation and unrelated workers behind SIMFIL evaluation.

The relation root is overlaid with `$source`, `$target`, `$twoway`, and
`$relationIndex`. `$relationIndex` is the stable descriptor ordinal within the
source feature.

For tile layers, `mergeTwoway` pairs reverse descriptors:

- exact-root traversal is owned by the selected origin; the first explicit
  root wins if both endpoints are roots;
- generic display uses a permanent south-west endpoint owner;
- if that permanent owner is outside requested coverage, the pair is skipped
  rather than temporarily reassigned;
- cross-layer/level targets normally leave ownership at the source output.

Object layers resolve only intra-object targets. Missing targets do not invoke
locate or schedule another object/tile load, even if another requested object
might contain the feature. Source references remain intact in the complete
model, but unresolved relations do not become drawable subset rows. Generic
two-way ownership compares `(mapId, layerId, partitionId, featureId)` rather
than geographic southwest coordinates; exact-root traversal still belongs to
the selected root. This avoids inventing a spatial owner for opaque IDs.

Request order controls processing. Output stream order may differ.
`filterId + generation + output MapPartitionKey` identifies a semantic output
slot. The generation changes with filter semantics, not viewport movement or
TTL refresh. Interactive clients send complete pending-output snapshots;
mapget preserves overlapping active work and rejects results whose request no
longer owns that output key.

### Construction and cancellation

One `OutputTileState` may own a WIP `TileSubsetLayer`. Its evaluation job
writes local rows. Halo/relation jobs publish descriptors or source
model pointers, never model nodes allocated in arbitrary pools. The last
terminal dependency takes exclusive ownership, appends deterministic
cross-tile rows, and serializes.

Cancellation is cooperative. Check at feature boundaries and in fixed batches
inside very large group/relation loops. Request state remains alive until
in-flight writers return.

## HTTP service

`HttpService` derives from `Service`. Drogon owns network event loops; mapget's
bounded homogeneous workers own blocking datasource and evaluation work.

The `serve` command registers datasource schemas and static mounts first, then
binds the HTTP listener before loading configuration or launching legacy
remote/process datasources. This ordering is a lifecycle boundary: Trantor
terminates the process directly when listener binding fails, so no datasource
constructor thread or child process may be active before `HttpServer::go()`
returns successfully.

- `tiles-http-handler.cpp`: stateless `/tiles` and `/filter`, response
  negotiation, JSONL/binary streaming, gzip, and backpressure.
- `tiles-ws-session.cpp`: atomic `/interactive` pending snapshots,
  output-owner reconciliation, bounded frame queues, TTL-aware handoff
  bookkeeping, string-pool offsets, control/status frames, and
  `/interactive/payload` draining.
- `tiles-request-json.cpp`: canonical request parser shared by both paths.
- `object-discovery-handler.cpp`: bounded, ordered discovery batches; only validation and
  scheduling run on the I/O thread, not datasource discovery.
- `attachment-handler.cpp`: attachment validation, routing, ETags, and
  conditional responses.
- `mcp-help.cpp`: source-backed, annotated Markdown sections in one mutex-protected
  SQLite FTS5 index. Native help calls and coalesced periodic refreshes run on service
  workers; rebuild failures roll back the index transaction. See
  [documentation search and packaging](mapget-mcp.md#documentation-search).

Small endpoints such as `/sources`, `/location`, `/locate`, `/status`,
`/status-data`, and `/config` return ordinary responses.

Place lookup is owned by `libs/location`. `LocationLookup::search` returns compact
matches; `find` resolves a stable provider ID including its available boundary.
`SqliteLocationLookup` is a thin adapter over the independent `plazs::Gazetteer`.
Plazs owns WOF ingestion, FTS search, quantized zserio boundary chunks, versioning
and format validation. Mapget translates WOF IDs, labels and bounds to its public
contract; it has no second importer or geometry codec.
Decoder allocations and output vertices are bounded independently of encoded bytes. REST and native MCP share
this owner and run lookup on service workers, keeping file I/O and polygon parsing
off the HTTP event loop. Preparation is offline and independent of ordinary builds;
see [gazetteer ingestion and provenance](mapget-location.md).

Interactive connection identity is a server-generated UUIDv4 string, announced
immediately in a `RequestContext` frame with request ID zero. It is independent of
the tile request sequence, survives viewport updates, and expires on disconnect.
The same identity is reserved for browser-action targeting; do not allocate a
second viewer session ID. Losing the handshake context closes the connection;
it must never create a replacement with empty authentication headers. Payload
pulls still treat the UUID as a bearer capability (owner checks are deferred), so
their responses are not cacheable and status snapshots must not expose these IDs.

The VTLV reader recognizes `ActionControl` (type 9) separately from tile data and
status messages. Its application relay version is distinct from the tile stream's
major/minor version. Action dispatch must not allocate tile request IDs or share
tile outbox admission. The [MCP guide](mapget-mcp.md) documents enablement,
authentication, transport revisions, limits and cancellation semantics.

MCP transport/authorization is separate from tile scheduling; native execution reuses it:

- `mcp-action-catalog.*` owns immutable, locally loaded browser-action catalogs
  and compiled argument/result validators. Tabs advertise names and the exact
  catalog identity, never executable code, descriptions or permission rules.
- `mcp-viewer-relay.*` owns verified connection identities, registrations, bounded
  calls, cancellation and deadlines. Its mutable state is confined to one control
  event-loop thread, checked at entry; callbacks do not block on datasource workers
  or a request-wide mutex. Construct, use and destroy it on that same thread.
- `mcp-auth.*` owns restart-scoped trust configuration and public signing-key
  validation/cache. Its provider-neutral permission rules produce verified
  relay principals; browser proxy claims and MCP bearer tokens are separate inputs.
- `mcp-server.*` owns HTTP dispatch and the private control event loop. It
  authenticates each call, installs the MCP/info/metadata routes, marshals
  WebSocket lifecycle events, drives deadlines, and owns bounded asynchronous
  POST streams. It does not own a second viewer-session identity or tile work queue.
- `mcp-mapget-tools.*` owns permission checks, bounded admission and shutdown.
  Its nested `Catalog` in `mcp-mapget-catalog.*` owns the immutable mapget tool
  definitions and compiled validators. `Call` in `mcp-mapget-call.*` owns one
  invocation's authority, budgets, result and completion. Each call owns a
  `Query` in `mcp-mapget-query.*` for private simfil state and bounded conversion;
  extraction calls additionally own an `Extraction` in `mcp-mapget-extraction.*`
  for scan position, continuation state and one outstanding partition request.
  Every implementation owner has a matching header/source pair. Child callbacks
  lock a weak reference to the enclosing Call, so no independent query/extraction
  lifetime or back-reference ownership cycle is introduced.
  Metadata operations use `Service::scheduleTask` on homogeneous workers; callbacks
  must never synchronously wait for another service job. Extraction evaluates the
  delivering worker's model before advancing to the next partition. No second pool
  or queue of materialized partitions is introduced.

The resource boundary verifies credentials before creating a relay `Principal`.
JWT verification runs on the control loop; key refresh uses asynchronous HTTPS,
not a blocking request on Drogon's I/O threads or datasource workers. Shutdown
drains native calls and ends relay calls before stopping HTTP and joins the private loop. Route handlers
must own their callable closures: passing a stack-local lvalue lambda to Drogon's
forwarding-reference binder can retain a dangling reference after setup returns.
Deliver invoke/cancel frames in order on the connection, not through its tile outbox. Check
all `mapget.actions.*` envelopes on that path, including invalid/unknown ones;
never fall back to tile reconciliation because action validation failed. Check
raw HTTP/WebSocket body limits and nesting before downstream parsing;
the relay's checks on parsed values are not a replacement for transport limits.

The catalog accepts bounded Draft-07 schemas, including nonrecursive local JSON
Pointer references. Remote references, unimplemented keywords/dialects and
`format` assertions are rejected rather than silently ignored; use explicit
constraints such as `pattern`. Argument roots must be closed objects. Root
`allOf`/`if`/`then`/`else` branches may constrain declared application properties
and their presence, but may not close/count the whole object, constrain `clientId`,
or introduce root references. This keeps client-ID injection validation-invariant;
nested property unions and constraints are supported. Results are objects. Validation
never applies defaults or coerces values. The native code treats the trusted
build-exported `catalogId` as opaque instead of implementing a second JSON
canonicalizer. Application schemas remain owned by the webapp build.

`McpServer::refreshCatalog` checks the configured artifact's modification time and
size on info/tool discovery, tool calls, and browser registrations. All catalog
access, including `/mcp/info`, runs on the control loop. A changed file is fully
validated before publication; a missing or invalid replacement leaves the last
good catalog active. Failed file versions are not recompiled on every request.
There is no watcher, polling task, remote schema fetch, or browser-selected path.
`McpViewerRelay::replaceCatalog` retires old registrations with the existing
`mapget.actions.error` envelope (`reason: catalog_changed`), without closing
ordinary tile sockets. Each admitted call retains its immutable catalog for
result validation. Existing deadlines and uncertain mutation slots survive the
swap; the browser retires new admission without cancelling accepted work.

The relay binds the verified browser owner and initial permissions to the physical
WebSocket, not to the lifetime of the handshake's credentials. Attachment requires
valid credentials; later registration, discovery and calls do not recheck that
old token's expiry. Each MCP caller is independently authenticated and must match
the connection's owner. Its expiry still caps calls and late result delivery.
Only disconnect/shutdown removes the connection binding; catalog changes can
retire its advertised actions without changing ownership. See the
[MCP security contract](mapget-mcp.md#hosted-authentication) for the accepted browser-session
revocation tradeoff.

Caller lifetime and browser execution lifetime also differ. Timeout/cancellation ends
the HTTP waiter and sends a best-effort cancel, but a dispatched mutation may
still be executing. A 2025 MCP transport disconnect only drops the HTTP waiter,
not the browser action; the MCP guide describes the revision-specific semantics.
Keep that tab's single mutation slot until its matching
terminal reply or connection close. Even an error with an unknown outcome is a
terminal reply; uncertainty about effects is not uncertainty about termination.
Late replies release that slot without reviving completed callbacks. Outstanding
mutation slots also count toward per-principal/global admission limits. Reads
remain possible within the remaining budget. Never replay an uncertain mutation.
Malformed or over-budget replies do not prove termination; their mutation slot
can remain busy until disconnect if the browser already finished and ignores a
subsequent cancel. Keep browser/server result budgets aligned. Do not add an
automatic reset/retry which can release a still-executing mutation.

Standalone tests under `[mcp-actions]` exercise the native lifecycle and a pinned
copy of the webapp's argument, result and relay fixtures. The snapshot provenance
is in `test/unit/data/viewer-actions/README.md`; update it together with the
webapp contract, not as an independent server schema fork.

Native cases under `[mcp-native]` cover all native actions, exact/compound results,
source references, independent privileges and single-worker/cancellation behavior.
`test-native-mcp` exercises actual HTTP results and headless startup. The
[catalog validation worklist](mapget-mcp.md#catalog-validation-worklist) separately
tracks upstream protocol schemas and real-client conformance; native unit tests
alone do not prove that clients expose every tool to their models.

When a client pans, it submits one replacement listing the outputs it still
needs to install. Keep keys whose payloads are pending and refill slots as
the client installs payloads. A server-side completion can precede installation.
See the [interactive request example and limits](mapget-api.md#get-interactive).

One WebSocket text message carries one complete replacement. The session
rejects the retired top-level `chunk` field before changing dictionary
offsets, reserving credits, or replacing anything in the mailbox. An empty
fragment must never withdraw pending work. For a plain request the session
sizes the whole proposal **before expanding output keys**. Reconciliation
keeps overlapping work, reprioritizes queued frames and prunes omitted keys.
The session releases its lock before cancelling service work.

Each admitted window holds a lease on the process-wide bookkeeping budget.
The cost in credits is the largest of 1, the partition-slot count, and the
metadata bytes rounded up to 4 KiB units. The mailbox, reconciler and backend
callbacks share that lease. A retiring callback can therefore keep an older
window charged after a pan or disconnect. Its last owner releases the charge.

Each connection reserves the larger of three times its largest window and
the sum of its live windows. This leaves room for an installed window, one
being reconciled and one waiting. One connection may hold up to 2,048 credits
of live windows. Of 24,576 process credits, 384 are reserved for small accounts
(largest window at most eight credits, sum at most 24). A proposal exceeding
available capacity gets a refusal so the client can retry its latest window.

In `/status-data`, `tilesWebsocket.request-window` reports reserved/peak
credits and busy rejections. `request-index-allocated-bytes` and
`peak-request-index-allocated-bytes` measure actual allocator requests for the
session's output-key indices and per-request key vectors, including scratch
indices. They exclude nested strings, JSON, service-side request objects,
cache entries and response buffers. Compare them with
`pending-controller-allocated-bytes` (queued frames), not just process RSS.
After a withdrawal compare with the same sockets connected and idle: some
standard libraries allocate a sentinel even for an empty index. After disconnect
the session's fixed index allocations must be released as well.

Complete snapshots enter a per-session latest-wins mailbox. A small shared
control executor performs potentially expensive request expansion and
reconciliation away from Drogon's I/O threads, while each session admits at
most one executor task and therefore remains serialized. Replacing an
unapplied mailbox value is safe because every completed envelope describes
full replacement state. Expansion also checks for a newer sequence before its
atomic commit, bounding stale request churn without introducing a second
tile-work queue.
Each turn reconciles at most one snapshot and requeues at the executor tail if
more have arrived; a continuously changing session cannot monopolize a worker.

Filter pruning maintains an atomic count of pending outputs per source tile.
The source-local SIMFIL cancellation probe reads that count without taking the
request coordination mutex, so an evaluation whose outputs were all removed
can stop at its next cooperative boundary. Any partial result is discarded
before contribution commit.

The outbox watermarks regulate new work originating only from this session.
Crossing either watermark closes its backend work gate. In-flight and shared
jobs finish normally and enqueue their frames, so the queue can temporarily
exceed a watermark. Payload pulls drain the queue; falling below both limits
reopens the gate.

When a tile frame leaves the outbox, the session retains only its key
and optional absolute semantic expiry from `timestamp + ttl`; it never retains
a second payload copy. A later omission clears that handoff. An expired
handoff no longer suppresses an ordinary repeated request, while a missing or
zero TTL relies on omission or connection teardown.

## Binary streaming and string pools

`TileLayerStream` uses versioned VTLV messages for:

- string-pool updates;
- complete feature/source-data layers;
- subset layers;
- request context/status/catalog controls;
- end of stream.

Match the **major and minor** tile-stream protocol versions at both ends of a
binary connection. The reader accepts patch differences. This release writes
`6.3.0`; an HTTP datasource advertises its stream version in its metadata.
The common header distinguishes a 32-bit tile ID from a 64-bit object ID by
a partition-kind tag (introduced in protocol 5). A legacy JSON request can
select the same tile, but its binary reply still uses the current layout.
Protocol 4 removed the delivery epoch from the subset prelude.

HTTP clients send the highest known string ID per `stringPoolId`. Writers emit
only the missing suffix; readers merge it into `StringPoolCache`. Persistent
caches use self-contained string data as configured.

The `TileSubsetLayer` prelude follows the ordinary `TileLayer` base bytes and
contains `filterId` and generation, so routing metadata can be read without
constructing every model node.

## Configuration endpoints

`GET /config` returns schema, masked datasource model, read-only state, and
registered public sections. `--allow-post-config` enables configuration writes:
`POST /config` validates and replaces the datasource model, while
revision-guarded `PATCH /config` dispatches one opaque path and complete value
to an exact `PublicConfigFieldWriter` registered by the embedding application.
Both preserve unrelated public YAML; field PATCH does not reload datasources.

## Logging and diagnostics

- `/status` renders a live dashboard backed by `/status-data`.
- `MAPGET_LOG_LEVEL`, `MAPGET_LOG_FILE`, and
  `MAPGET_LOG_FILE_MAXSIZE` configure logging.
- Service/cache and interactive queue metrics are available in status data.

## Releases

**Publish the stable release.** Set `MAPGET_VERSION` in `CMakeLists.txt` to
`X.Y.Z` on `release/X.Y.Z`. After the canonical PR merges into `main`, an
authorized maintainer (or Tron when enabled) publishes the reviewed GitHub
Release draft as **final**. Use `vX.Y.Z` and set `target_commitish` to the
**exact merge SHA**. GitHub creates a missing tag at publication. If the tag
already exists, GitHub uses its existing target: verify the peeled commit and
stop on a mismatch. Stable tags are immutable. See the [GitHub Releases API](https://docs.github.com/en/rest/releases/releases#update-a-release).

The final publication starts **CI and Deploy** on `release.published`. CI
checks the event SHA, tagged commit and checkout against each other, verifies
the tag/CMake/SCM versions, tests the wheels and verifies each package's name
and version before uploading to PyPI. Tron's release-readiness checks, when
enabled, happen before publication. PR builds test packages; publishing a
final draft is the event that authorizes the stable upload. In particular,
editing an already published prerelease does not start it.

**Publish a preview.** Dispatch **CI and Deploy** on `release/X.Y.Z`. It
serializes requests for that branch and publishes the next `X.Y.ZrcN` on
PyPI, starting at `rc1`. A candidate is a separate package version; its
publication leaves Git tags and GitHub Releases untouched. The workflow
refuses previews after `X.Y.Z` is final on PyPI. See the
[installation instructions](https://github.com/ndsev/mapget/blob/938a23dcc4868c614f243414e8fe3c996e1c1ecf/docs/mapget-setup.md#installing-mapget).

**Recover a failed stable upload.** Rerun the failed jobs on the *original*
`release.published` run. This reuses successful jobs' artifacts at the same
commit and version and skips files already on PyPI. Changed code or wheels
require a new version. If there is no publication run, check the publisher
credential and workflow ref first; dispatching on a tag cannot recover it.

### One-time publisher cutover

1. Before the first release on this path, ensure the new workflow is on
   `main` **and** the commit to be released. Freeze tag/release creation
   during the switch and let any old `Create Release` run finish. Historical
   tags still contain their original workflows; do not dispatch on them.
2. The old `Release tags are workflow-owned` ruleset restricts creation,
   update and deletion of `v*.*.*` together. First install and verify an
   **independent active update/deletion restriction** on the same tags,
   with no publisher/deploy-key bypass. Only then change the old rule to
   **creation only** and allow the authorized release team or publisher App
   to create those tags. Do not grant bypass on the old combined rule.
3. Verify the effective rules and publisher identity before resuming
   publication. Use a maintainer's GitHub session or an appropriately scoped
   GitHub App installation token with repository Contents write. A release
   published by a workflow's own `GITHUB_TOKEN` [does not trigger another
   release workflow](https://docs.github.com/en/actions/how-tos/write-workflows/choose-when-workflows-run/trigger-a-workflow#triggering-a-workflow-from-a-workflow).
   Retire the old write deploy key and `MAPGET_RELEASE_DEPLOY_KEY` secret.
   The wheel workflow needs only Contents read and its existing PyPI upload
   credential (`KE_PYPI_TOKEN`); the release publisher does not need that
   PyPI credential.

## Datasource initialization recovery

`DataSourceConfigService::subscribeWithReload` distinguishes explicit reloads
(`retryFailedSources=true`) from watched reconciliation. The latter retains
matching source identities and effective fingerprints in every lifecycle state,
including a failed constructor's retry attempt and deadline. Explicit reloads
retain only matching ready instances and retry failed ones. Constructor IDs are
independent of catalog indexes; a retained worker resolves its current row before
publishing progress or completion. Removal, changed inputs and shutdown cancel
obsolete workers. Default source IDs remain index-dependent; top-level shared
context participates in fingerprints.

Configuration observation caches the attempted path/content/schema fingerprint,
including invalid input. Accepted state remains separate, so restoring prior
valid bytes recovers. Schema/type registration invalidates observation; each
type's registration revision also participates in its source fingerprint.
Unavailable types pass generic validation and fail once in the factory, while
registered types keep strict schemas. Authorization mappings are validated
before reconciliation, including duplicate-key and regular-expression checks.

Config-created datasource constructors can set `DataSourceInitContext::retryAfter` to positive milliseconds before returning null or throwing. The catalog worker releases its construction permit, waits interruptibly, then creates a fresh context for the next attempt. Without a positive hint, construction failure is terminal. A failed row retains its source identity and remains `failed` during retries, so blocking `/sources` calls finish after the first failed attempt. Recovery publishes the ordinary `ready` transition. Removal, changed effective inputs, explicit forced reload and shutdown cancel affected pending waits and reject obsolete construction results; unrelated watched changes preserve them. Failed-source statistics count current rows, not attempts.

The fresh context includes a saturating `retryAttempt` index (zero for the first attempt), allowing producers to calculate backoff without a second retry loop. Catalog snapshots and interactive deltas publish `retrying` throughout eligible waits and attempts, clearing it on readiness or terminal failure. Runtime error tiles instead use ordinary TTL metadata, capped by `mapget.serve.error-tile-ttl` (default five seconds). The cache and filtered subsets preserve that lifetime; a failed source or dependency is represented in its dependent outputs rather than aborting a whole viewport. Query-definition errors remain request failures. Successful empty source layers use `mapget.serve.empty-tile-ttl` (default one hour); this is applied before add-on composition and filtering so empty dependencies retain their configured lifetime even when the final result is nonempty. Both runtime policies allow per-source overrides and explicit zero to disable expiry-based retries, overriding a positive producer TTL. Omission inherits the global setting; positive values cap producer lifetimes. Zero does not pin entries against eviction, reset or source replacement. Browser reconnection and datasource constructor backoff do not govern tile freshness.

Incoming inspection is implemented by `service-incoming.cpp` beside ordinary filter execution.
It uses request-local bounded state and the existing tile scheduler/cache. Schema metadata
selects eligible source families; it never scans every advertised layer. All child requests
are registered before submission, callback failures terminate the parent, and cancellation
suppresses later publication. Snapshot payloads precede typed manifests and successful status.
There is no global reverse-relation cache and no SIMFIL language or compiler extension.
