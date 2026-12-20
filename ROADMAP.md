# Roadmap: `taipan`

Roadmap of the modular zero-dependency C++26 web microframework built on C++20
coroutines and static reflection (`P2996` + `P3394`), designed around **DDD
(Ports & Adapters)**, **IDD** and **wave-driven TDD**.

## Current status: v0.1

`v0.1` is the first public snapshot of the sterile-core + adapters stack:

- **102/102 tests pass** under ASan + UBSan (`cmake --preset default`,
  `ctest --test-dir build --output-on-failure --timeout 10`): Wave 1 codec (25),
  Wave 2 web core + RealWorld domain (57), Wave 3 `taipan::http1` (65), Wave 4
  `http2_nghttp2` (70 active) and Wave 5.1/5.2 `EpollEngine` + `http2_raw`
  with **static HPACK** (`libs/transports/http2_raw/include/taipan/http2/hpack.hpp`),
  plus the Wave 5.3 thread-per-core acceptance suite `examples/techempower`
  (6 tests: live `/json` + `/plaintext` routes, mandatory headers, 404 path,
  one-write pipelining, SIGTERM graceful exit).
- The **sterile core** invariant is enforced: `libs/stream_codec/include`
  (`taipan::codec`) and `libs/web_core/include` (`taipan::core`) contain no
  `<sys/`, `<netinet/`, `<unistd.h>` includes — verified by the `core-sterility`
  job in [ci.yml](.github/workflows/ci.yml) on every push to `main` and every PR.
- Shipped surfaces: `taipan::codec`, `taipan::core`, `taipan::io::epoll`
  (`EpollEngine` behind the `IoEngine` port), `taipan::http1`,
  `taipan::http2_raw` (zero-dependency binary framer + HPACK, h2c E2E RealWorld),
  `examples/quickstart`, `examples/techempower` (thread-per-core TechEmpower
  benchmark server, `SO_REUSEPORT` + per-worker `EpollEngine`), `CMakePresets.json`
  (default / release / static-linux), MIT license and this documentation set.
- Public entry point: `taipan-cpp/taipan` on GitHub, consumable via
  `FetchContent` / `CPM.cmake` at `GIT_TAG v0.1` (see [README.md](README.md)).

---

## Dependency tree (Architecture & Execution DAG)

~~~~text
taipan (Foundation)
├── [x] Wave 1: Streaming codec (taipan::codec)
├── [x] Wave 2: Web core and RealWorld domain (taipan::core)
├── [x] Wave 3: HTTP/1.1 transport (taipan::http1)
├── [x] Wave 4: HTTP/2 on libnghttp2 (intermediate bridge, 70/70 tests)
└── [x] Sync point: taipan rebrand + CMake export (FetchContent)
    │
    ├── BRANCH A: Zero-Dependency engine, Client and Highload (Steps 1.5 and 3)
    │   ├── Wave 5.1: IoEngine + EpollEngine (<sys/epoll.h>)
    │   │   └── [x] done: IoEngine port + EpollEngine reactor — libs/io/epoll (Wave 5.1, tests in libs/io/epoll/tests)
    │   │   └── [ ] Wave 5.3: IoUringEngine (liburing) under the same IoEngine port contract (help wanted)
    │   ├── Wave 5.2: Binary framer http2_raw (h2c + static HPACK)
    │   │   └── [x] done: h2c framer + static HPACK on top of EpollEngine — libs/transports/http2_raw (Wave 5.2, h2c E2E RealWorld)
    │   │   ├── [ ] Fuzz targets (fuzz_json_stream, fuzz_http2_frame) under libFuzzer
    │   │   └── [ ] Production hardening: Graceful Shutdown (SIGINT/SIGTERM, GOAWAY) + Slowloris timeouts
    │   │       └── [ ] Thread-per-core architecture (SO_REUSEPORT + chunk pools)
    │   │           └── [x] Benchmarks: HTTP Arena -> TechEmpower (examples/techempower)
    │   │               └── Step 5 [Post-release] (Enterprise & Shared-Nothing):
    │   │                   ├── Drogon branch: reflective ORM (taipan::sql), WebSockets, JWT/CORS, AWS-LC TLS 1.3
    │   │                   └── Seastar branch: Shared-Nothing (NUMA, SPSC/MPSC), io_uring Multishot, AF_XDP/DPDK
    │   ├── [ ] Wave 5.4: Embeddable C-ABI layer `libtenon` — exposes taipan::core routers and reflected
    │   │       DTOs to plain-C hosts (stable header set + shared-library ABI, no C++ toolchain required downstream)
    │   └── [ ] Wave 5.5: Symmetric client `taipan::client` (HTTP/1.1, multiplexed HTTP/2, streaming SSE) with
    │           the same Fail-Fast cut-off the transports enforce on the server side
    │
    ├── BRANCH B: Open Source, three delivery scales and Observability (Step 2)
    │   ├── [x] examples/quickstart (30 lines) + README.md — ready for v0.1 (examples/quickstart/, README.md)
    │   ├── [ ] Habr article with live g++-16 examples
    │   ├── [x] CMakePresets.json: default / release / static-linux (enterprise Linux) profiles — ready for v0.1
    │   ├── [ ] vcpkg / Conan recipes + Static Linux build (enterprise Linux)
    │   ├── [ ] Middleware: W3C traceparent + Prometheus /metrics
    │   └── [ ] Two-way OpenAPI 3.1: `components/schemas` with `$ref` (path templating for shared DTO schemas),
    │           polymorphic `std::variant` DTOs (`oneOf` + `discriminator` mapping), extended `format`/`pattern`
    │           annotations on P3394 structural constraints, and C++26 DTO import from a foreign `openapi.json`
    │           (TS/Python client generator from P2996 stays the outbound half of the two-way bridge)
    │
    ├── BRANCH C: C++26 MCP SDK and AI Harness (Step 4, repo taipan-harness)
    │   ├── [x] taipan-harness repo init + libs/taipan_mcp isolation (consume taipan via FetchContent,
    │   │       strict SDK isolation from harness logic) — public at taipan-cpp/taipan-harness v0.1
    │   ├── [x] C++26 MCP SDK (`taipan::mcp`): JSON-RPC 2.0 (Client + Server), `inputSchema` generation from
    │   │       P2996 + P3394, `StdioTransport` and `StreamableHttpTransport`, `examples/realworld_mcp_server`
    │   ├── [x] AI Harness (`taipan_harness` / `tpn`): streaming LLM SSE client (Fail-Fast), tool sandbox
    │   │       (Linux namespaces/seccomp), Loop Watchdog (`taipan::watchdog`) — Waves 1–4.3 done, 87/87 tests
    │   ├── [ ] split `taipan-cpp/taipan-mcp` into its own Open Source repo (git subtree split of libs/taipan_mcp)
    │   └── [ ] Wave 4.4–5: libclang indexer + Multi-Agent mode (post-release)
    │
    └── BRANCH D: Cross-platform IoEngine adapters (post-v0.1, same port contract as EpollEngine)
        ├── [ ] `taipan::io::kqueue` — macOS / iOS / FreeBSD / NetBSD (kevent EVFILT_READ|EVFILT_WRITE)
        └── [ ] `taipan::io::iocp`   — Windows (GetQueuedCompletionStatusEx, thread-per-core)
~~~~

---

## Step-by-step detail

### Step 1. Foundational core and network transports (Waves 1–5)
- [x] **Wave 1 (`libs/stream_codec` / `taipan::codec`):** Streaming JSON lexer (1–3 bytes), recursive
      `parse_into<T>`, bitmask of required fields, Fail-Fast P3394 validation and `to_json<T>`
      serializer (25/25 tests).
- [x] **Wave 2 (`libs/web_core` + `examples/realworld`):** Port contracts (`RequestHead`, `ByteStream`,
      `AbortSignal`, `RawResponse`), `Router`, `Middleware`, `/openapi.json` and the RealWorld domain
      (57/57 tests).
- [x] **Wave 3 (`libs/transports/http1` / `taipan::http1`):** POSIX TCP server with lazy body reads and
      instant socket close on `AbortSignal` (65/65 tests).
- [x] **Wave 4 (`libs/transports/http2_nghttp2`):** Multiplexed HTTP/2 (`h2c`), stream isolation and the
      intermediate RealWorld check (70/70 active tests).
- [x] **Rebrand and modular packaging (`taipan` / `taipan::*`):** Monorepo and namespace rename, CMake
      export for `FetchContent` / `CPM.cmake`.
- [x] **Wave 5.1 (`libs/io/epoll`):** `IoEngine` port + `EpollEngine` reactor on `<sys/epoll.h>`
      (coroutine awaitable operations, tests in `libs/io/epoll/tests`).
- [x] **Wave 5.2 (`libs/transports/http2_raw` + HPACK):** Zero-dependency binary HTTP/2 framer (h2c) with
      static HPACK on top of `EpollEngine`; E2E RealWorld over h2c with per-stream `RST_STREAM (CANCEL)`
      on `AbortSignal::ValidationFailed`. Wave 5.1 + 5.2 plus the thread-per-core `examples/techempower`
      acceptance suite (6 tests, live loopback client against the `SO_REUSEPORT` server) bring the v0.1
      total to **102/102**.
- [ ] **Wave 5.3 — `IoUringEngine` (`liburing`):** Same `IoEngine` port contract, proactor completion
      model. Community (`help wanted`): GitHub issue tracking the adapter.
- [ ] **Wave 5.4 — embeddable C-ABI `libtenon`:** A stable C ABI shared library that exposes
      `taipan::core` routers, `ByteStream`/`AbortSignal` ports and reflected DTOs to plain-C hosts
      (FFI bindings, wasm32 host runtimes, canned-OS images without a C++26 toolchain). No STL types
      cross the ABI boundary; ownership follows the `ByteStream` chunk discipline.
- [ ] **Wave 5.5 — symmetric client `taipan::client`:** HTTP/1.1, multiplexed HTTP/2 and streaming SSE
      client, Fail-Fast cut-off of malformed responses, usable from MCP transports and the AI harness.
- [ ] **Fuzzing (`libFuzzer`):** `fuzz_json_stream` (codec lexer / `parse_into<T>`) and
      `fuzz_http2_frame` (http2_raw framer + HPACK decoder), corpus under `fuzz/`, wired into CI as an
      optional nightly job.
- [ ] **Production hardening:** Graceful Shutdown (`SIGINT`/`SIGTERM`, `GOAWAY`), Slowloris timeouts,
      header-size / JSON-depth / HTTP/2 per-stream limits before allocation (see ARCHITECTURE.md §5).
- [ ] **Thread-per-core:** `SO_REUSEPORT` + one `EpollEngine` per core, chunk pools.
- [x] **Benchmarks `HTTP Arena` → `TechEmpower` (`examples/techempower`):** thread-per-core server
      (`SO_REUSEPORT` + one `EpollEngine` per worker, 8 workers on the measurement box), `/plaintext`
      and `/json` (body serialised dynamically through P2996 `to_json`, TFB-spec compliant) routes with
      per-reply `Server`/RFC-7231 `Date` headers and HTTP/1.1 keep-alive + pipelining. Local measurements
      on the v0.1 baseline: **~431k RPS (`/plaintext`)**, **~426k RPS (`/json`)**, median latency
      **p50 ~163 µs**, **p99 < 2 ms**. Next: non-blocking `libpq`, multi-stage `Dockerfile`, TechEmpower PR.
- [ ] **Step 5 [Post-release] Enterprise & Shared-Nothing (Drogon / Seastar level):**
      Drogon branch — reflective ORM (`taipan::sql` on P3394 for PostgreSQL/SQLite), WebSockets
      (RFC 6455), built-in JWT/CORS, `sendfile`; Seastar branch — Shared-Nothing with core pinning
      (`pthread_setaffinity_np`), NUMA allocators, lock-free SPSC/MPSC queues, `io_uring` Multishot,
      optional kernel bypass (`AF_XDP` / `DPDK`).

### Step 2. Open Source release, three delivery scales and community
- [x] **`taipan-cpp/taipan` release (quickstart + README done; article pending):** `examples/quickstart`
      (30 lines, POST /echo with Fail-Fast, `GET /openapi.json`), `README.md` (code sample,
      Local → Enterprise → Cloud table, `cmake --preset default`, FetchContent), `LICENSE` (MIT 2026),
      `CMakePresets.json` (default / release / static-linux) — all ready at v0.1. GitHub Actions CI
      (`.github/workflows/ci.yml`: `ubuntu:26.04`, `g++-16`, sterility check, build + `ctest`) and
      the Gemini-assisted PR review (`.github/workflows/ai-review.yml`) are live from this commit.
      Next: Habr article with live `g++-16` examples.
- [x] **One codebase, three scales (`Local → Enterprise → Cloud`):** `CMakePresets.json`
      profiles ready for v0.1; `examples/scalable_app` template shipped in this
      commit — one sterile domain `include/scalable_app/domain.hpp`
      (Fail-Fast annotated `OrderRequest` + `register_app_routes`) behind three
      thin input adapters (Local `main_local.cpp` = single `Http1Server`,
      Enterprise `main_enterprise.cpp` = `--host`/`--port` + SIGTERM/SIGINT
      sigwait() graceful shutdown, Cloud `main_cloud.cpp` = thread-per-core
      `SO_REUSEPORT` + one `EpollEngine` per worker), plus the
      `tests/test_scalable_app.cpp` matrix over all three binaries
      (201 / Fail-Fast 422 min_val-max_val-min_length-max_length / 200
      /openapi.json / 400 / 404 / SIGTERM exit 0) run by
      `ctest --test-dir build --output-on-failure --timeout 10`; vcpkg/Conan
      recipes are next.
- [ ] **Package managers, Observability and OpenAPI 3.1:** `vcpkg`/`Conan` recipes, W3C `traceparent`,
      Prometheus `/metrics`, TS/Python client generation from P2996, and the C++26 inbound half of
      the two-way OpenAPI bridge: `components/schemas` entries with `$ref` (shared DTO schemas instead
      of inline copies), polymorphic `std::variant` DTOs mapped to `oneOf` + `discriminator`,
      extended `format`/`pattern` annotations on the P3394 constraint set, and import of a foreign
      `openapi.json` into generated C++26 DTOs (`parse_into<T>` / `to_json<T>` on the imported shapes).
- [ ] **Community (`help wanted`):** GitHub issues for `IoUringEngine` (`liburing`), `taipan::io::kqueue`
      and `taipan::io::iocp` — all under the `IoEngine` port contract so the core stays untouched.

### Step 3. Production resilience, scaling and benchmarks
- [ ] **Resilience & thread-per-core:** Graceful Shutdown, Slowloris timeouts, `SO_REUSEPORT` + per-core
      `EpollEngine` and chunk pools.
- [ ] **`HTTP Arena` and `TechEmpower` benchmarks:** see Step 1 (Branch A) — the `examples/techempower`
      acceptance suite (6 tests, 102/102 total) covers the `/json` + `/plaintext` routes, headers,
      404 path, one-write pipelining and SIGTERM graceful exit; the local RPS/p50/p99 numbers are
      recorded in Step 1 (Branch A) above.

### Step 4. First C++26 MCP SDK (`taipan-mcp`) and `taipan-harness`
- [x] **Incubate `libs/taipan_mcp` inside `taipan-harness`:** consume `taipan` via FetchContent, strict
      SDK isolation from harness logic — shipped in the public `taipan-cpp/taipan-harness` repo (v0.1).
- [x] **C++26 MCP SDK (`taipan::mcp`):** JSON-RPC 2.0 (Client + Server), `inputSchema` generation from
      P2996 + P3394, `StdioTransport` and `StreamableHttpTransport`, `examples/realworld_mcp_server`.
- [x] **AI Harness (`taipan_harness` / `tpn`) and SDK release (Waves 1–4.3):** streaming LLM SSE client
      (Fail-Fast) `taipan::llm`, tool sandbox (Linux namespaces/seccomp), Loop Watchdog `taipan::watchdog`;
      87/87 tests under ASan + UBSan in the public repo. Still open: the `taipan-cpp/taipan-mcp` split
      of `libs/taipan_mcp` into its own Open Source repo (git subtree split) and Wave 4.4–5
      (libclang indexer + Multi-Agent mode, post-release).

### Step 5. [Post-release] Enterprise and Shared-Nothing (Drogon / Seastar level)
- [ ] **Lightweight native TLS 1.3 (`ALPN h2`) on `AWS-LC` and HTTP/3 (QUIC).**
- [ ] **Drogon branch:** see Step 1.
- [ ] **Seastar branch:** see Step 1.
