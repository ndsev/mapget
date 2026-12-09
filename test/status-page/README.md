# Status Page Tests

These browser tests exercise mapget's actual embedded status-page HTML with
controlled schema responses. They cover navigation, lazy requests, filtered
discovery, readable metadata, authorization-driven removal, failed requests,
stale completions and narrow-screen layout without an erdblick build.

```sh
cd test/status-page
npm ci
npx playwright install chromium
npm test
```

The isolated fixture server binds loopback port 18982 and refuses to reuse an
existing process. It is not a substitute for native endpoint tests:
`test/unit/test-http-schema.cpp` and the schema finder tests validate the real
authorization, metadata and shared MCP/REST search contracts. Browser smoke
testing against a built server with a real large schema remains useful too.

For a native end-to-end pass, start a **private** loopback mapget with an
authorized artifact that declares a point series. The optional spec follows
the real inventory and inspector (no mocked responses), verifies use-site
navigation, exercises an empty feature if present, captures the expanded
declaration and checks that no tile/locate/filter endpoint is called:

```sh
MAPGET_STATUS_REAL_URL=http://127.0.0.1:19387 \
  MAPGET_STATUS_REAL_MAP='Provider/Sample Munich' MAPGET_STATUS_REAL_LAYER=Road \
  npx playwright test schema-live.spec.js
```

The map ID and layer selectors are optional; any matching artifact works.
