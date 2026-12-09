# Mapget Configuration

Mapget uses a YAML configuration file to describe which datasources are available and, optionally, to persist HTTP‑related settings for data sources. This document explains the structure of that file, the supported datasource types and the most important environment variables.

!!! note "Share configuration files between tools"
    The same YAML configuration format is used by the standalone `mapget` server, embedded mapget deployments, and configuration UIs consuming `/config`. This makes it practical to reuse the same configuration file across local testing setups and containerised deployments.

## Configuration files and `--config`

All `mapget` subcommands accept a `--config` option that points to a YAML file. When you start the HTTP server with:

```bash
mapget --config path/to/service.yaml serve
```

the server remembers that path, subscribes to the file and watches it for changes. The same file is also used by the `/config` endpoint for reading and writing configuration.

Two top‑level keys are relevant for mapget itself:

- `mapget` (optional) - contains command‑line options.
- `sources` (required) - lists the datasources that should be attached to the service. This section is described in detail below.

For integration with configuration UIs there is an additional top‑level key:

- `http-settings` (optional) stores HTTP‑related settings used by frontends or tooling. Mapget itself does not interpret its contents. It is exposed through `/config.model` only when the active datasource schema includes `http-settings`, typically via a deployment-specific `--config-schema` patch.

Embedded applications can also register additional public top-level sections for `GET /config`. These sections are returned as siblings of `model`, not inside `model`, and are outside mapget's datasource schema. For example, an embedding application may register a frontend settings section for its own UI defaults. `POST /config` remains scoped to datasource-model keys and preserves unknown public sections in the YAML file. An embedding application may separately register exact opaque field paths for revision-guarded `PATCH /config`; this is not an arbitrary JSON/YAML patch facility.

Changes to the `sources` section take effect while the server is running. Changes to options under `mapget` only apply after the server is restarted.

Reloading reconciles individual datasource rows. An already-ready datasource
keeps its instance, string pool, cached tiles and in-flight requests when its
effective `sourceId` and complete constructor configuration are unchanged.
For example, disabling one source does not reconnect the other ready sources.
YAML key order, quoting and comments do not force reconstruction; scalar
spelling, explicit type tags and sequence order remain significant.

New or changed sources initialize asynchronously. Removed or disabled sources
are withdrawn, and their maps are invalidated. Failed sources are retried on a
reload; unfinished constructors are cancelled and restarted with the new
generation. Changing shared settings outside `sources`, or the config file
path, conservatively reconstructs all configured sources. To deliberately
reconnect an otherwise unchanged source, disable it, apply, then re-enable it.
Adding or removing an add-on invalidates its composed map's tiles even when
the primary datasource itself is retained.

The default source identity is `datasource-<configIndex>`. Moving a row changes
that default identity; an explicit unchanged `sourceId` permits instance reuse
across reordering while `configIndex` continues to reflect current YAML order.

Agent access is opt-in through `--mcp local` or `--mcp oauth`; the default is
`off`. All MCP options share the normal CLI11/YAML pipeline under `mapget.serve`,
with CLI values overriding YAML (including complete replacement of lists).
The [MCP guide](mapget-mcp.md) covers local defaults, the generated
`web-mcp-actions.json` catalog, provider-neutral OAuth/proxy settings, artifact
path resolution, and the full option reference. These restart-scoped settings
stay outside the browser-readable/writable `/config` model. Native embedders
set the typed `HttpServiceConfig::mcp` directly. Unknown options in the `mapget`
section now fail startup, just like unknown CLI options; unrelated top-level
YAML sections are unaffected.

## The `sources` section

The `sources` key must contain a YAML list. Each entry describes a datasource and must provide a `type` field. At runtime, mapget matches the type string to a registered constructor and passes the remaining fields in the entry as configuration.

By default, the HTTP service registers the following datasource types:

- `DataSourceHost` – connect to a remote `DataSourceServer` over HTTP.
- `DataSourceProcess` – spawn a datasource process locally and connect to it.
- `GridDataSource` – generate synthetic tiles on the fly for testing and benchmarking.
- `GeoJsonFolder` – serve features from local GeoJSON files.
- `GeoJsonEndpoint` – serve features from GeoJSON files fetched over HTTP.

Additional datasource types can be registered from C++ code using `DataSourceConfigService`, but those are outside the scope of this guide.

Every datasource entry accepts these generic fields in addition to type-specific fields:

- `enabled` (optional, default `true`): when set to `false`, the entry is skipped before its type-specific constructor is called.
- `ttl` (optional): cache time-to-live override in seconds. `0` means infinite.
- `auth-header` (optional): header-to-regular-expression map as described below.
- `auth-claims` (optional): JSON-pointer-to-string requirements on the verified identity. Every entry must match, in addition to `auth-header`.

Disabled entries are counted separately in service diagnostics and are not treated as construction failures.

### Unavailable datasource types and reloads

A nonempty `type` that this build has not registered is allowed in the file.
An enabled entry becomes one terminal failed catalog row; it does not prevent
supported sources from starting and receives no automatic retry. A disabled
unavailable entry is skipped. Registered types still undergo their full schema
validation, and generic fields and authorization rules remain validated even
for unavailable types. Check spelling or install a build providing the type;
disable or remove entries that this deployment should not use.

The file watcher reports unchanged invalid content once, keeps the last accepted
catalog, and clears the error when valid content is restored, including the exact
previous file. Changing the file path or available schema triggers revalidation.
Automatic reloads retain a source's instance or pending initialization/retry
when both its `sourceId` and effective configuration fingerprint match. Default identities depend on their index, so reordering can restart a source.
For types whose registered schema admits `sourceId`, an explicit identity also
allows reuse across reordering. Shared top-level context changes can also invalidate fingerprints.
An explicit forced reload retries failed entries, while retaining unchanged ready
instances. Changing an affected source or restarting the service starts a new
initialization lifetime.

<!-- mcp:
title: "Datasource header access restrictions"
keywords: ["datasource permissions", "auth-header", "access denied", "source visibility", "proxy"]
hint: "Header alternatives are ORed, not ANDed. Authenticate at a trusted proxy, strip client-supplied identity headers, and keep the backend private."
-->
### Restricting access with `auth-header`

<!-- --8<-- [start:restrict-access] -->

For all datasources you can restrict visibility by adding an `auth-header` field. It must be a mapping from header names to regular expressions. A datasource will only serve data if at least one of the required headers in the incoming request matches the configured regular expression.

Example:

```yaml
sources:
  - type: DataSourceHost
    url: https://example.com/mapget
    auth-header:
      X-User-Role: privileged
```

<!-- --8<-- [end:restrict-access] -->

With this configuration the datasource is only visible to clients that send an `X-User-Role` header whose value matches the `privileged` pattern.

Header names are case-insensitive and values must match the entire regular
expression. Multiple entries are alternatives: matching **one** is sufficient.
For identity-based access, the proxy must remove client-supplied copies and
replace them with authenticated values; keep the backend listener private.
A header gate alone does not authenticate its sender. Use `auth-claims` below
when every configured identity requirement must match; both gates apply when
both are configured.

<!-- mcp:
title: "Datasource claim access restrictions"
keywords: ["datasource permissions", "auth-claims", "groups", "verified identity", "proxy", "access token"]
-->
### Restricting access with `auth-claims`

Use `auth-claims` for identity-based datasource permissions shared by browser,
REST, WebSocket and native MCP data access:

```yaml
sources:
  - type: DataSourceHost
    url: https://example.com/mapget
    auth-header:
      X-MapViewer-Supplier: "^(here|mcp)$"
    auth-claims:
      /groups: SMS_users
```

Keys are JSON pointers into verified identity claims. Values are strings matched
exactly against a string claim or a member of an array; they are not regular
expressions. All configured requirements must match. Missing claims, wrong types
and unverified identities fail a configured requirement. Header alternatives keep
their existing OR behavior, but the header gate and the claim gate are combined
with AND. Static MCP header grants therefore cannot bypass claim requirements.

The same policy applies to source discovery (including initializing/failed rows),
schema inventory and retrieval, tiles, filters, locate, attachments and object
discovery. Cached data does not bypass authorization. Add-on and indirect source
loads retain the caller's authorization. MCP read/control permissions remain
separate: group membership does not grant tool permissions, and an MCP reader
without a required group cannot access that datasource. There is no global MCP
group requirement; other unrestricted datasources remain available.
Global `/status` and `/status-data` remain global diagnostics, and configuration
endpoints retain their separate administrative policies. These are not
per-datasource projections.

OAuth MCP uses the verified access token's claims. Ensure the identity provider
actually includes the required claim in **access tokens**; a browser's ID token
or user-info claim alone is not enough. Local MCP has no verified identity and
cannot satisfy an `auth-claims` restriction.

For ordinary browser requests, configure an authenticating reverse proxy to
export its verified claims as one UTF-8 JSON object, encoded with unpadded base64url:

```yaml
mapget:
  serve:
    auth-trusted-proxy-addresses: [127.0.0.1]
    auth-claims-header: x-mapviewer-claims
```

Both options are required together and take effect on restart. Peer addresses
are exact canonical IP addresses, not CIDRs or forwarded addresses. The proxy
must remove client-supplied `X-MapViewer-Claims` and replace it only after
authentication. Mapget accepts the header only from a configured socket peer;
`X-Forwarded-For` does not establish trust. The decoded header must be a JSON object of
at most 16 KiB and depth 16, without duplicate keys. Only the base64url alphabet
(`A-Z`, `a-z`, `0-9`, `-`, `_`) is accepted, without padding; raw JSON and complete
JWTs are not accepted. Encoding keeps non-ASCII claims intact across HTTP proxies.
Missing, malformed or
untrusted headers supply no verified claims. No bearer token or private signing
key needs to be forwarded from the browser.

The proxy must authenticate **every** ordinary data route, not only MCP. This
export is independent of MCP read/control roles, so browser users do not need
an MCP role to use a map. Native `/mcp` takes claims only from its verified bearer
token; `/mcp/browser` additionally requires its existing trusted browser identity
and permission headers. Keep the direct backend listener private to the trusted
proxy. Interactive connections retain their opening authorization until
disconnect; changed group membership is not pushed into existing sockets.

Native embedders pass `ClientAuthorization` to service operations. Header-only
values have no verified claims. Omitting the optional authorization is explicit
trusted in-process access, not anonymous network access; HTTP and MCP adapters
always supply an authorization value. Extraction cursors reject changed
authorization, including changed claims; start a new extraction after a token
refresh changes that identity snapshot.

<!-- mcp:
title: "Mapget tile TTL"
keywords: ["TTL", "tile expiry", "expiration", "refresh interval"]
-->
### Tile TTL

<!-- --8<-- [start:ttl] -->

TTL controls how long a converted source payload remains valid, measured from
its production `timestamp`. The same settings apply to tile and object payloads,
and to feature and SourceData layers.

| YAML key | CLI option | Default | Allowed values (whole seconds) | Applies to |
| --- | --- | --- | --- | --- |
| `mapget.serve.ttl` | `--ttl` | `0` | Nonnegative; `0` means no expiry | Fallback for successful nonempty source payloads |
| `sources[].ttl` | None | Inherit `mapget.serve.ttl` | Nonnegative; `0` means no expiry | Per-datasource override of the nonempty fallback |
| `mapget.serve.error-tile-ttl` | `--error-tile-ttl` | `5` | Nonnegative; `0` disables expiry-based retries | Lifetime policy for a payload carrying a fatal error |
| `sources[].error-tile-ttl` | None | Inherit `mapget.serve.error-tile-ttl` | Nonnegative; `0` disables expiry-based retries | Per-datasource error policy |
| `mapget.serve.empty-tile-ttl` | `--empty-tile-ttl` | `3600` | Nonnegative; `0` disables expiry-based retries | Lifetime policy for a successful source layer with no root nodes (no features or SourceData roots) |
| `sources[].empty-tile-ttl` | None | Inherit `mapget.serve.empty-tile-ttl` | Nonnegative; `0` disables expiry-based retries | Per-datasource empty policy |

Error/empty durations must fit a signed 64-bit millisecond value after conversion from seconds.
Negative values and overflowing conversions are rejected.

```yaml
mapget:
  serve:
    ttl: 86400          # Nonempty fallback: one day; 0 disables expiry.
    error-tile-ttl: 5   # Retry failed payloads after at most five seconds.
    empty-tile-ttl: 3600 # Recheck missing/empty payloads after at most one hour.
sources:
  - type: GeoJsonFolder
    folder: /maps/my-geojson-tiles
    ttl: 60          # Nonempty fallback for this datasource: one minute.
    empty-tile-ttl: 0 # Keep empty values until eviction, reset or source replacement.
    # error-tile-ttl omitted: inherit the global five-second error policy.
```

**Precedence:** Nonempty success uses the explicit payload TTL, then the
datasource `ttl`, then the service `ttl`. Errors instead use `error-tile-ttl`;
empty successes use `empty-tile-ttl`. Each policy uses the per-source override
when present, otherwise the corresponding global setting. A **positive** policy
preserves a shorter positive **explicit payload TTL**, but replaces missing,
zero, negative or longer payload TTLs. An explicit **zero** policy instead sets
the payload TTL to zero, even if the producer supplied a positive lifetime:
expiry cannot cause repeated requests for this cached result. Neither policy
inherits the ordinary datasource/service fallback. An empty payload with an error
uses the error policy, not the empty policy. Omission and explicit zero are distinct.

Emptiness is determined **before filtering**, not from the number of matches in
a search or inspection response. Such responses inherit the source lifetime.
Add-on source layers follow the same rules; their composed result inherits the
earliest contributor expiry, including an empty contributor that may gain data
later. Filter outputs likewise inherit the earliest dependency expiry.
**Composite-cache limitation:** add-on compositions are cached as a whole. A zero
policy contributes no expiry deadline, but another contributor's positive lifetime
still expires the composition and reloads all its contributors. Zero does not
independently retain one contributor across a composite refresh.

All three `mapget.serve` settings are startup-only; restart to change them. CLI
options override YAML values. Per-datasource `ttl`, `error-tile-ttl` and
`empty-tile-ttl` follow datasource config reload; changed source configuration
replaces the source and invalidates the map cache. These settings affect newly
loaded payloads, not already serialized cache
entries; use `--clear-cache` at startup if old persistent lifetimes must be discarded.

Expiry is ordinary cache freshness, **not a separate request retry loop** or
periodic background fetch. On a request that encounters an expired cached
payload, mapget invokes `DataSource::onCacheExpired` before reloading it. A
browser may request still-visible expired values again. Ordinary FIFO eviction
and TTL expiry are distinct; only the latter carries an expiry notification.
Zero does not pin a cache entry: eviction, manual cache reset and source
replacement can all lead to a new load. Configure both error and empty policies
as zero to disable expiry-based retries for both outcomes. Startup initialization
retries (`DataSourceInitContext::retryAfter`) are independent and unchanged.
Datasource-internal caches remain the datasource's responsibility: LiveSource
purges its SmartClient partition, including negative entries, on this callback.
SmartClient's byte-bounded LRU controls retention, not freshness, and has no
independent negative-cache TTL.

For embedded C++, use `HttpServiceConfig::{defaultTtl,errorTileTtl,emptyTileTtl}`
or the `Service` constructor's corresponding arguments, in **milliseconds**.
Python exposes `Service(error_tile_ttl_ms=5000, empty_tile_ttl_ms=3600000)`; both
arguments accept zero to disable expiry-based retries and reject negatives.
Before registering an embedded C++ datasource, use `setErrorTileTtl(...)` and
`setEmptyTileTtl(...)` with optional milliseconds; `std::nullopt` restores global
inheritance and `0ms` disables that outcome's expiry. YAML source overrides work
for remote/process datasources too, including Python producers.
Transport payloads also carry TTLs in milliseconds,
not the whole seconds used by YAML/CLI configuration.

<!-- --8<-- [end:ttl] -->

## Built-in datasource types

### `DataSourceHost`

<!-- --8<-- [start:dshost] -->

`DataSourceHost` connects the service to an external HTTP datasource server.

Required fields:

- `type`: must be `DataSourceHost`.
- `url`: host and port of the remote datasource server, for example `localhost:9000`.

Optional fields:

- `auth-header`: header‑to‑regex mapping as described above.

Example:

```yaml
sources:
  - type: DataSourceHost
    url: localhost:9000
```

<!-- --8<-- [end:dshost] -->

### `DataSourceProcess`

<!-- --8<-- [start:dsprocess] -->

`DataSourceProcess` starts a datasource server process locally, monitors its lifetime and connects to it over HTTP. This is convenient for datasources implemented in other languages or built as separate executables.

Required fields:

- `type`: must be `DataSourceProcess`.
- `cmd`: command line used to start the datasource process.

Optional fields:

- `auth-header`: header‑to‑regex mapping as described above.

Example:

```yaml
sources:
  - type: DataSourceProcess
    cmd: cpp-sample-http-datasource
```

The process is expected to log a line indicating the port it is listening on, which mapget parses to connect the HTTP client.

<!-- --8<-- [end:dsprocess] -->

### `GridDataSource`

<!-- --8<-- [start:grid] -->

`GridDataSource` is a procedural generator for synthetic map data. It is useful for load testing, demos and automated tests where no real map data is available. Configuration is fully contained in the YAML entry and follows a flexible schema.

Required fields:

- `type`: must be `GridDataSource`.

Optional top‑level fields:

- `enabled`: boolean flag to switch the datasource on or off without removing it from the file. If set to `false`, the entry is ignored.
- `mapId`: string ID of the map. Defaults to `GridDataSource`.
- `spatialCoherence`: boolean switch controlling whether generated features take neighbouring tiles into account.
- `collisionGridSize`: numeric grid size used for spatial distribution of features.
- `layers`: list of layer configurations.

Each layer configuration can specify:

- `name`: layer name.
- `featureType`: feature type identifier.
- `kind`: `auto` (the legacy geometry-driven generator, default) or `traffic`.
- `geometry`: structure describing geometry type and parameters such as density and curvature.
- `attributes`: optional description of top‑level and layered attributes.
- `relations`: optional relation definitions between features in different layers.

A minimal example that creates a single synthetic layer could look like this:

```yaml
sources:
  - type: GridDataSource
    mapId: DemoGrid
    spatialCoherence: true
    collisionGridSize: 20.0
    layers:
      - name: Roads
        featureType: Road
        geometry:
          type: line
          density: 0.05
        attributes:
          top:
            - name: speedLimit
              type: int
              generator: random
              min: 30
              max: 130
```

The generator will produce deterministic but varied features for any requested tile ID. The full set of fields is defined in the `gridsource` library and can be explored by looking at example configurations or the header file.

Building layers configured with `geometry.type: polygon` emit one polygon
footprint per building; `geometry.type: mesh` retains the legacy pair of flat
triangles. A generated numeric attribute such as `height` can therefore drive
Erdblick's `polygon-height-expression` without coupling the datasource to a
particular visualization style.

#### Road-backed live traffic

A `kind: traffic` layer is a separate Grid-specific overlay over one enabled line
road layer. It emits stable road geometry and IDs while traffic flow and speed values
change on aligned time buckets:

```yaml
sources:
  - type: GridDataSource
    mapId: TrafficGrid
    layers:
      - name: DevSrc-RoadLayer
        featureType: DevSrc-Road
        geometry: {type: line}
      - name: DevSrc-TrafficLayer
        featureType: DevSrc-Traffic
        kind: traffic
        geometry: {type: line}
        traffic:
          roadLayer: DevSrc-RoadLayer
          tileLevel: 13
          updateIntervalSeconds: 5
          seed: 0
```

`roadLayer` is required and must uniquely name an enabled, non-traffic line layer.
`tileLevel` accepts 13–15 (default 13), `updateIntervalSeconds` accepts 1–60
(default 5), and `seed` is an unsigned 32-bit value (default 0). Traffic layers do
not accept generic attributes, relations, or geometry tuning because their feature
contract is fixed. The timestamp is aligned to the current update bucket and the
tile TTL equals the update interval, so normal cache expiry and sparse subscription
renewal pull a new snapshot. This interval is not the datasource's generic `ttl`.

<!-- --8<-- [end:grid] -->

### `GeoJsonFolder`

<!-- --8<-- [start:geojson] -->

`GeoJsonFolder` serves tiles from a directory containing GeoJSON files. It accepts the usual GeoJSON geometry families, including `Point`, `MultiPoint`, `LineString`, `MultiLineString`, `Polygon`, `MultiPolygon`, and `GeometryCollection`.

Required fields:

- `type`: must be `GeoJsonFolder`.
- `folder`: filesystem path to a directory containing `.geojson` files.

Optional fields:

- `mapId`: optional map ID override. If omitted, mapget derives a display name from the input directory.
- `withAttrLayers` (default: `true`): boolean flag. If `true`, nested objects in the GeoJSON `properties` are converted to mapget attribute layers; if `false`, only scalar top‑level properties are emitted and nested objects are silently dropped.
- `dataSourceInfo`: inline datasource info object, local YAML/JSON file path, or HTTP(S) URL.
- `tilePathTemplate`: relative path template used when `dataSourceInfo` is configured. Supported placeholders are `{tileId}` and `{layerId}`.

Example:

```yaml
sources:
  - type: GeoJsonFolder
    folder: /data/tiles
    mapId: Road Test Data
    withAttrLayers: true
```

Example with explicit layer metadata and template-based file lookup:

```yaml
sources:
  - type: GeoJsonFolder
    folder: /data/tiles
    dataSourceInfo: /data/tiles/info.yaml
    tilePathTemplate: "{layerId}/{tileId}.geojson"
```

If `dataSourceInfo` is omitted, mapget falls back to legacy discovery:

- first it looks for a legacy `manifest.json`
- if no manifest exists, it scans the folder for files named `<tileId>.geojson`

In that fallback mode, metadata is synthesized as a single `GeoJsonAny` layer and conversion is best-effort.

#### Manifest Mode (Legacy)

If no explicit `dataSourceInfo` is configured and a `manifest.json` file exists in the input directory, it is used to map filenames to tile IDs and layers. This allows arbitrary filenames and multi‑layer support.

**Manifest Structure:**

```json
{
  "version": 1,
  "metadata": {
    "name": "My Dataset",
    "description": "Optional description of the dataset",
    "source": "OpenStreetMap",
    "created": "2024-01-15",
    "author": "Your Name",
    "license": "CC-BY-4.0"
  },
  "index": {
    "defaultLayer": "GeoJsonAny",
    "files": {
      "roads.geojson": { "tileId": 121212121212, "layer": "Road" },
      "lanes.geojson": { "tileId": 121212121212, "layer": "Lane" },
      "other.geojson": { "tileId": 343434343434 },
      "simple.geojson": 565656565656
    }
  }
}
```

**Manifest Fields:**

| Field | Required | Description |
|-------|----------|-------------|
| `version` | No | Manifest format version (default: `1`). |
| `metadata` | No | Optional metadata about the dataset. All sub‑fields (`name`, `description`, `source`, `created`, `author`, `license`) are optional strings. |
| `index` | No | File‑to‑tile mapping configuration. |
| `index.defaultLayer` | No | Default layer name for files without explicit layer (default: `"GeoJsonAny"`). |
| `index.files` | No | Object mapping filenames to tile information. |

**File Entry Formats:**

Each entry in `index.files` maps a filename to tile information. Two formats are supported:

1. **Full format** (object): `{ "tileId": <number>, "layer": "<string>" }`
   - `tileId` (required): The mapget tile ID as a 64‑bit unsigned integer.
   - `layer` (optional): Layer name. If omitted, uses `defaultLayer`.

2. **Short format** (number): Just the tile ID as a number. Uses `defaultLayer` for the layer name.

This allows multiple GeoJSON files to contribute features to the same tile in different layers, enabling separation of feature types (e.g., roads, lanes, buildings) while sharing the same tile coordinate.

#### Legacy Mode (Deprecated)

!!! warning "Deprecation Notice"
    Legacy mode is deprecated and will be removed in a future release. Please migrate to manifest mode by adding a `manifest.json` file to your data directory. When legacy mode is used, a warning is logged to help identify directories that need migration.

If no `manifest.json` exists, the datasource falls back to scanning for files named `<packed-tile-id>.geojson` (e.g., `123456.geojson`). All files are served from a single `GeoJsonAny` layer.

<!-- --8<-- [end:geojson] -->

### `GeoJsonEndpoint`

`GeoJsonEndpoint` serves GeoJSON tiles from an HTTP(S) endpoint. It uses the same GeoJSON conversion logic as `GeoJsonFolder`, but fetches each tile body over the network.

Required fields:

- `type`: must be `GeoJsonEndpoint`.
- `baseUrl`: base HTTP(S) URL used to fetch GeoJSON tiles.

Optional fields:

- `mapId`: optional map ID override. If omitted, mapget derives a display name from the base URL.
- `withAttrLayers` (default: `true`): converts nested GeoJSON property objects to mapget attribute layers.
- `dataSourceInfo`: inline datasource info object, local YAML/JSON file path, or HTTP(S) URL.
- `tileUrlTemplate`: URL or relative path template used to fetch tiles. Supported placeholders are `{tileId}`, `{layerId}`, and `{baseUrl}`.

Example:

```yaml
sources:
  - type: GeoJsonEndpoint
    baseUrl: https://example.test/tiles
    dataSourceInfo: https://example.test/info.yaml
    tileUrlTemplate: "{layerId}/{tileId}.geojson"
```

If `dataSourceInfo` is omitted, mapget emits a strong warning and falls back to a synthesized single-layer `GeoJsonAny` datasource with empty coverage. In that fallback mode, conversion is still attempted, but service discovery remains intentionally limited.

### GeoJSON feature lookup

To make a road selectable through a relation or a hover link, declare an
integer `tileId` in its **primary ID composition**. `GeoJsonFolder` and
`GeoJsonEndpoint` use the ID parts to select candidate tiles in each matching
feature layer. The service then loads those candidates through its usual
cache and scheduler and verifies the feature before returning its location.

For a cross-map target, send the target map, type and **named** ID parts.
For example: `{"mapId":"Other","typeId":"Road","id":{"tileId":123,"roadId":"main"}}`.
If the input instead supplies `"id":"Road.123.main"`, the importer needs an
explicit Road identity declaration to recover the part names and types. A
reference-only declaration is sufficient.

If a relation is invalid, these datasource adapters include the owning
feature and relation in a tile warning and keep the feature, geometry and
remaining relations. A property pointing to the skipped relation becomes
`null`; surviving references still point to the same relations. A strict
model import raises an error for an invalid relation.

Declare the actual feature types and ID parts in `dataSourceInfo`, for example:

```yaml
layers:
  Roads:
    featureTypes:
      - name: Road
        uniqueIdCompositions:
          - - partId: tileId
              datatype: I64
            - partId: roadId
              datatype: STR
```

The first composition must describe the IDs stored in the GeoJSON, in their
original order. Use `I64` for `tileId` to accommodate negative packed tile IDs
and legacy mapget tile IDs. Canonical strings such as
`Road.-2147483648.main%2Estreet` and structured ID-part requests are supported.
Convertible legacy tile parts are translated for tile routing only; the feature
ID itself is preserved. Synthesized metadata already uses a primary composition
of `tileId` and `featureIndex`.

If the feature displays but its link fails, check the target map, feature
type and primary ID parts. The generic resolver routes by the primary
`tileId`. For an alternate ID such as a road code, provide the primary parts
in the link or implement a custom `locate()` that translates the code.
The GeoJSON resolver logs the requested reference and reason when it cannot
route a request.

## HTTP settings for tools and UIs

The optional `http-settings` top‑level key is reserved for HTTP‑related configuration used by tools and user interfaces. It is typically a list of objects that may contain fields such as `scope`, `api-key` or `password`.

Mapget itself treats this section as opaque data and does not interpret it when serving tiles. It is included in `/config.model` only when the active datasource schema contains an `http-settings` property, for example through a deployment-specific `--config-schema` patch. When returning the configuration, mapget replaces the values of any `api-key` or `password` fields with masked tokens. When a modified configuration is posted back, these tokens are resolved to the original secret values before the YAML file is updated.

<!-- mcp:
title: "Configuration environment variables"
keywords: ["environment", "env", "secret", "configuration interpolation"]
-->
## Environment variables

<!-- --8<-- [start:env] -->

Several environment variables control logging behaviour independently of the YAML configuration:

| Variable Name | Details                            | Value                                               |
| ------------- |------------------------------------|-----------------------------------------------------|
| `MAPGET_LOG_LEVEL` | Set the spdlog output level.       | "trace", "debug", "info", "warn", "err", "critical" |
| `MAPGET_LOG_FILE` | Optional file path to write the log. | string                                              |
| `MAPGET_LOG_FILE_MAXSIZE` | Max size for the logfile in bytes. | string with unsigned integer                        |

These settings apply to both the Python entry point (`python -m mapget`) and the native executable built from the CMake project.

<!-- --8<-- [end:env] -->

## Command-line options in YAML

<!-- --8<-- [start:yamlconf] -->

All of `mapget serve`’s command-line switches can be persisted in the same YAML file under a `mapget` key. Use the long option names without leading dashes; the server applies them on startup and then watches the rest of the file (`sources`, `http-settings`) for live changes.

```yaml
mapget:
  serve:
    host: 127.0.0.1             # --host (default 0.0.0.0, all IPv4 interfaces)
    port: 9000                  # --port
    wait-ms: 5000               # --wait-ms, listener startup timeout
    worker-count: 32            # --worker-count, global service job cap
    cache-type: persistent      # --cache-type [memory|persistent|none]
    cache-dir: /var/lib/mapget/cache.db   # --cache-dir (used with persistent cache)
    cache-max-tiles: 20000      # --cache-max-tiles (0 disables the limit)
    clear-cache: false          # --clear-cache
    allow-post-config: true     # --allow-post-config (enables POST/PATCH config writes)
    no-get-config: false        # --no-get-config (hides datasource model in GET /config)
    allow-cache-reset: true     # --allow-cache-reset (enables guarded POST /cache/reset)
    cache-reset-auth-header:    # repeatable --cache-reset-auth-header HEADER=REGEX
      - 'X-User-Role=^cache-admin$'
    webapp: /srv/my-ui          # --webapp, one application document root
    static-mount:               # --static-mount, additional static aliases
      - /assets:/srv/assets
    memory-trim-period-seconds: 10    # glibc fallback only; ignored with jemalloc

http-settings: ...
sources: ...
```

Adjust or omit fields as needed; unspecified options fall back to the same defaults as the CLI flags (for example, host `0.0.0.0`, port 0, a 5000 ms startup wait, in-memory cache, GET `/config` enabled, and configuration writes through `/config` disabled). Static mount entries use `[<url-scope>:]<filesystem-path>` syntax and are served as plain files; mapget does not attach application-specific meaning to those files.

`worker-count` bounds all concurrently executing tile-load and derived filter
jobs across the service. Every worker is homogeneous; an idle datasource does
not reserve threads. `DataSourceInfo.maxParallelJobs` remains a separate
per-primary-datasource permit limit; add-ons run inside their matching primary
tile job. The default is twice the detected hardware thread count, clamped to
the inclusive range 16 through 32.

When `cache-max-bytes` is omitted, the in-memory cache derives its byte budget
as `cache-max-tiles * 512 KiB`. The default `1024` tile limit therefore retains
at most `512 MiB` of serialized tile payloads. Index and allocator overhead are
reported separately and are not part of that payload budget.

Native Linux server executables use jemalloc by default, including MapViewer.
Its background workers purge unused pages even when traffic has stopped. The
bundled allocator enables `background_thread:true` with a default dirty-page
decay setting of 10 seconds. This is gradual reclamation, not a deadline or a hard RSS limit:
live allocations, partially occupied pages and thread caches can still hold
memory. It does not change datasource cache budgets.

Set jemalloc options through `MALLOC_CONF` **before starting the process**,
for example `MALLOC_CONF=dirty_decay_ms:5000,muzzy_decay_ms:0 mapget serve`.
`background_thread:false` disables its background workers. These options are
allocator startup settings, not hot-reloaded YAML/CLI settings. See the
[jemalloc manual](https://jemalloc.net/jemalloc.3.html) for their tradeoffs.
`/status-data` identifies the active allocator and reports background-worker
state. `memory-trim-period-seconds` has no effect on jemalloc.

Python imports do not replace the interpreter's allocator. Without jemalloc
(including builds with `MAPGET_WITH_JEMALLOC=OFF`), Linux/glibc servers retain
the dedicated `malloc_trim` maintenance worker, every 10 seconds by default.
`memory-trim-period-seconds: 0` disables that fallback. Other allocators and
platforms do not run the glibc trim worker. A process that deliberately preloads
jemalloc before startup is detected and reported as jemalloc, not glibc.

Cache reset is disabled by default. Enabling it without at least one valid
`cache-reset-auth-header` entry fails startup. Each entry is split at the first
`=` into an HTTP header name and regular expression, so expressions may contain
additional equals signs. Header names are case-insensitive, values use full
regular-expression matching, and alternatives are ORed. The reset request must
also satisfy the selected map's normal datasource `auth-header` and `auth-claims` restrictions.

Use this gate only behind a trusted authentication proxy. The proxy must strip
client-supplied copies of the identity header, inject its authenticated value,
and forward the same identity context to `/config`, `/sources`,
`/cache/reset`, and the tile endpoints.

Datasource editor visibility is controlled by `allow-post-config` and `no-get-config`:

| `allow-post-config` | `no-get-config` | `/config` datasource model | Editor behaviour |
| --- | --- | --- | --- |
| `false` | `false` | Current model is returned. | Read-only. |
| `true` | `false` | Current model is returned. | Editable. |
| `false` | `true` | Model and schema are empty. | Disabled. |
| `true` | `true` | Model is empty, schema is returned. | Empty editor; applying overwrites datasource config. |

<!-- --8<-- [end:yamlconf] -->


## Map and layer display labels

Each datasource accepts an optional `labels` array. Labels change presentation metadata;
`mapId`, `layerId`, slash-based map groups, schema IDs and tile keys remain unchanged.

```yaml
sources:
  - type: GeoJsonFolder
    folder: ./validation-results
    mapId: Results/SMap/2026-09-24
    labels:
      - mapId: 'Results/SMap/*'
        mapLabel: September validation
      - layerId: '05.12.06.*'
        layerLabel: Connectivity checks
      - layerId: '05.12.06.37'
        layerLabel: Road connectivity
```

A map rule contains `mapLabel` and an optional `mapId` selector. A layer rule
contains `layerId`, `layerLabel` and an optional `mapId` selector. Rules apply only
to the containing datasource, including layers supplied by its addons. Matching
uses the full ID, is case-sensitive, and supports `*` for zero or more characters,
including `/`. Escape a literal asterisk as `\*` and a backslash as `\\` in a
single-quoted YAML selector. Other glob syntax and regular expressions are not
supported. Labels are literal plain text, without capture substitutions.

An entirely exact target takes precedence over a target containing any wildcard;
otherwise the last matching rule wins. Duplicate target patterns are rejected,
including equivalent repeated stars. Rules require nonblank labels; at most 512
rules and 4096 UTF-8 bytes per selector or label are accepted. Numeric-looking
YAML labels and selectors remain text. Configured labels override producer
metadata; erdblick's personal label preferences can override them for one browser.
Removing a mapping restores the next available label or the original ID.
Changing these YAML rules follows normal datasource configuration reload and can
reconstruct the source. Editing browser preferences only updates presentation.

The ready source catalog exposes optional `mapLabel` and per-layer `layerLabel`.
The primary source owns its map and predeclared layer captions. A new addon-only
layer inherits a unique contributed label; conflicting labels are omitted with a
warning, independently of registration order. Primary datasource rules can supply
an explicit label for that composed layer.
