# Mapget User Guide

Mapget is a small server–client stack for cached map feature retrieval. It can be run as a standalone HTTP service, embedded into C++ applications or used from Python. This user guide links to the individual chapters that describe how to install mapget, how to call its REST API and how the underlying data model is structured.

Most readers will only need the setup and API chapters. The model and configuration sections are useful when you design datasources, integrate mapget into a larger system or debug performance and caching behaviour.

## Chapters

The guide is split into several focused documents:

- [**Setup Guide**](mapget-setup.md) explains how to install mapget via `pip`, how to build the native executable from source, and how to start a server or use the built‑in `fetch` client for quick experiments.
- [**Configuration Guide**](mapget-config.md) documents the YAML configuration file used with `--config`, the supported datasource types (`DataSourceHost`, `DataSourceProcess`, `GridDataSource`, `GeoJsonFolder`, `GeoJsonEndpoint`), generic datasource fields such as `enabled`, and optional UI-facing sections such as `http-settings`.
- [**HTTP / WebSocket API Guide**](mapget-api.md) describes the endpoints exposed by `mapget serve`, including `/sources`, `/filter`, `/tiles`, `/attachment`, `/interactive`, `/interactive/payload`, `/status`, `/status-data`, the explicit cache report, `/locate` and `/config`, along with their request and response formats and examples.
- [**MCP Viewer Actions**](mapget-mcp.md) describes opt-in agent access, trusted action catalogs, explicit viewer targeting, local mode, hosted OAuth, and cancellation/timeout behavior.
- [**Caching Guide**](mapget-cache.md) covers the available cache modes (`memory`, `persistent`, `none`), explains how to configure cache size and location, and shows how to inspect cache statistics via the status endpoint.
- [**Offline Place Lookup**](mapget-location.md) covers preparing a global or selected Who's On First gazetteer with multilingual names, country/state extents, optional polygons, and source attribution.
- [**Simfil Language Extensions**](mapget-simfil-extensions.md) introduces the feature model, tiling scheme, geometry and validity concepts, and the binary tile stream format. This chapter is especially relevant if you are writing datasources or low‑level clients.
- [**Layered Data Model**](mapget-model.md) introduces the feature model, tiling scheme, geometry and validity concepts, and the binary tile stream format. This chapter is especially relevant if you are writing datasources or low‑level clients.
- [**Measurements on Original Vertices**](shape-point-measurements.md) shows how to find a declared speed, slope or curvature series and follow a displayed reading back to its source records.

You can read the chapters independently. If you are new to mapget, a good starting sequence is the setup guide, the REST API guide and then the caching guide.
