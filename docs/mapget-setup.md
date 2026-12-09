# Mapget Setup Guide

Mapget is a small server–client stack for retrieving cached map features over HTTP or directly from C++ and Python. This guide shows how to install it, start a server, and run a first request.

## Installing mapget

Install mapget in a virtual environment using 64-bit CPython 3.10 through
3.14 on Linux (x86_64 or aarch64), macOS (Intel or Apple Silicon), or
Windows (x64):

```bash
python -m pip install mapget
python -m mapget --help
```

This installs the Python module and the equivalent `mapget` command. On each
platform and architecture one mapget wheel (`cp310-abi3`) serves all supported
interpreters. Its `nanobind-backend` dependency is specific to the interpreter.

For a Python datasource connecting to MapViewer, use the wheel built for the
host's native mapget revision. Its tile-stream major and minor must match the
server's, even if a different wheel imports successfully in Python.

For an offline host, download the complete set of wheels in an environment
matching the target's operating system, architecture and Python version:

```bash
python -m pip download --only-binary=:all: --dest wheels mapget
```

Transfer the directory and run `python -m pip install --no-index --find-links wheels mapget`
on the target. For a preview, use a separate environment and
`python -m pip install --pre mapget` when a newer candidate is available.
If a newly announced stable version is missing from PyPI, check the GitHub
Release's **CI and Deploy** run: it builds and uploads the wheels after publication.

If you are working from the source tree, you can also build a native executable. In a clean checkout:

```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release -G Ninja
cmake --build .
```

The resulting `mapget` binary offers the same subcommands as the Python entry point.

## Starting a server

Mapget exposes its functionality through the `serve` subcommand, which binds an HTTP server and wires it to one or more datasources.

- `mapget serve` starts a server.
- `mapget fetch` connects to a server and prints returned tiles as JSON.

Run `--help` to see available options:

```bash
mapget --help
mapget serve --help
mapget fetch --help
```

A minimal example that serves data from a local datasource executable might look like this:

```bash
mapget serve \
  --host 127.0.0.1 \
  --port 8080 \
  --datasource-exe cpp-sample-http-datasource
```

`--host` selects the local address on which the HTTP server listens. It defaults to `0.0.0.0`, which exposes the server on every IPv4 interface. Use `--host 127.0.0.1` for a loopback-only service, or provide a specific local IPv4 or IPv6 address to restrict the listener to that interface.

Mapget waits up to 5000 milliseconds for the HTTP listener to become ready. On unusually slow systems, `--wait-ms` can increase this startup-only timeout; it does not affect request timeouts.

In most setups you will instead point mapget at a YAML configuration file which describes your datasources. The `--config` option is shared between all subcommands and accepts the path to such a file:

```bash
mapget --config examples/config/sample-service.yaml serve
```

When `--config` is used, the HTTP service subscribes to the referenced YAML file. Any changes to its `sources` section are picked up while the server is running. Details of that file format are described in `mapget-config.md`.

## Serving static files

`mapget serve` can expose static filesystem directories in addition to datasource endpoints:

```bash
mapget serve \
  --host 127.0.0.1 \
  --port 8080 \
  --webapp /srv/my-ui \
  --static-mount /assets:/srv/assets
```

`--webapp` is the single application document root, usually mounted at `/`. `--static-mount` is for additional static aliases and can be specified multiple times. Both options use `[<url-scope>:]<filesystem-path>` syntax; if the URL scope is omitted, the directory is mounted at `/`.

Static mounts are generic HTTP serving functionality. Mapget does not interpret or validate the files beyond requiring the filesystem path to exist and be a directory. Embedded applications may use static mounts for their own assets, but application-specific configuration semantics live in those applications, not in mapget. Embedded applications that discover static roots after startup can call `mapget::ensureStaticMount()` instead of synthesizing command-line options.

## Using the fetch client

The `fetch` subcommand is a simple HTTP client for `/tiles`. It requests one map layer for a set of tiles and prints each tile as a JSON feature collection.

Example:

```bash
mapget fetch \
  --server localhost:8080 \
  --map Tropico \
  --layer WayLayer \
  --tile 1 --tile 2 --tile 3
```

Internally this translates to a POST request against `/tiles` with a JSON body containing `mapId`, `layerId` and a list of `tileIds`. The HTTP protocol and response formats are documented in `mapget-api.md`.

## Logging and diagnostics

For local experimentation it is often useful to increase log verbosity. You can either pass a command-line option or use environment variables:

- `MAPGET_LOG_LEVEL` controls the log level (`trace`, `debug`, `info`, `warn`, `err`, `critical`).
- `MAPGET_LOG_FILE` optionally directs logs into a file instead of standard error.
- `MAPGET_LOG_FILE_MAXSIZE` limits the size of a log file before it is rotated.

These settings apply to both the Python entry point and the native executable and are especially handy when debugging datasources or cache behaviour.
