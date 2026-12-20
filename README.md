<!-- Badges: CI status, C++26 (P2996) language badge, MIT license (see LICENSE) -->
[![CI](https://github.com/taipan-cpp/taipan/actions/workflows/ci.yml/badge.svg)](https://github.com/taipan-cpp/taipan/actions/workflows/ci.yml)
[![C++26 (P2996 Reflection)](https://img.shields.io/badge/C%2B%2B26-P2996%20Reflection-blue?logo=cplusplus)](https://github.com/taipan-cpp/taipan)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

# taipan

**Язык / Language:** [English](README.md) | [Русский](README.ru.md)

**`taipan` v0.1** — a modular, zero-dependency web microframework for C++26:
streaming JSON parsing on C++20 coroutines, static reflection (`P2996`) and
structural annotations (`P3394`) for declarative DTO mapping, Fail-Fast
validation and automatic `/openapi.json` generation — built around **DDD
(Ports & Adapters)** and **IDD (Intent-Driven & Interface-Driven Development)**
so one codebase runs at three scales, **Local → Enterprise → Cloud**.

```cpp
#include "taipan/codec/annotations.hpp"   // P3394 structural annotations — no macros, no codegen
#include "taipan/web/router.hpp"          // body bytes are streamed through the lexer — no DOM
#include "taipan/http1/server.hpp"
struct EchoRequest {
    [[=taipan::openapi::min_length{1}]] [[=taipan::openapi::max_length{128}]] std::string message;
};
struct EchoResponse { std::string message; };
int main(int argc, char* argv[]) {
    taipan::core::Router router;
    // parse_into<EchoRequest> pulls body bytes lazily — no intermediate DOM;
    // the first annotation violation is rejected Fail-Fast with 422 before the handler runs.
    router.post<EchoRequest, EchoResponse>("/echo",
        [](const taipan::core::RequestHead&, const EchoRequest& req) -> taipan::core::HandlerResult<EchoResponse> {
            return EchoResponse{std::string{"echo: "} + req.message};
        }, 200);
    taipan::http1::Http1Server server{router};
    server.start(8080);                       // GET /openapi.json is generated from the routes, no macros
    server.join();
}
```

The **v0.1** baseline passes **102/102 tests under ASan + UBSan**
(`cmake --preset default` then `ctest --test-dir build --output-on-failure --timeout 10`):
`taipan::codec` (Wave 1), `taipan::core` + RealWorld domain (Wave 2),
`taipan::http1` (Wave 3), `http2_nghttp2` (Wave 4), and — on top of the
`IoEngine` port — the **`EpollEngine`** reactor (Wave 5.1) with the
zero-dependency binary **`taipan::http2_raw`** framer and its **static HPACK**
table (Wave 5.2, h2c E2E RealWorld, per-stream `RST_STREAM` on Fail-Fast), plus
the **`examples/techempower`** thread-per-core TechEmpower acceptance suite
(Wave 5.3 thread-per-core: 6 live-socket tests, 102/102 total).

The sterile core (`taipan::codec`, `taipan::core`) knows nothing about OS
sockets, epoll/io_uring or any particular HTTP version; concrete adapters
(`EpollEngine`/`IoUringEngine`, `taipan::http1`, `taipan::http2_raw`,
`taipan::client`, `StdioTransport` for MCP) plug into its port contracts.
Incoming bytes are pulled lazily through the coroutine lexer — no intermediate
DOM on the hot path — and the first annotation violation fires `AbortSignal`,
so the transport cuts the stream (`RST_STREAM` in HTTP/2, socket close in
HTTP/1.1) without reading the rest of the body.

Every push to `main` and every pull request runs
[.github/workflows/ci.yml](.github/workflows/ci.yml) in an `ubuntu:26.04`
container with `g++-16`: a **sterile-core check** (`libs/stream_codec/include`
and `libs/web_core/include` must contain no `<sys/`, `<netinet/`, `<unistd.h>`
includes), `cmake --preset default && cmake --build build -j 4`, then
`ctest --test-dir build --output-on-failure --timeout 10`.
PRs also get an automated architectural review from Gemini
([ai-review.yml](.github/workflows/ai-review.yml)) — soft-skipped when
`secrets.GEMINI_API_KEY` is absent or the endpoint returns HTTP 429.

## Quickstart (30 lines)

`POST /echo` with a typed DTO: the router streams the body through
`parse_into<EchoRequest>` itself, the `min_length`/`max_length` annotations are
checked Fail-Fast (a `""` or a 200-char message replies `422` before the
handler runs), and `GET /openapi.json` is generated from the registered routes.

```cpp
#include "taipan/http1/server.hpp"
#include "taipan/web/router.hpp"
#include "taipan/codec/annotations.hpp"

struct EchoRequest {
    [[=taipan::openapi::min_length{1}]] [[=taipan::openapi::max_length{128}]] std::string message;
};
struct EchoResponse { std::string message; };

int main(int argc, char* argv[])
{
    std::uint16_t port = 8080;
    for (int i = 1; i < argc; ++i)
        if (std::string{argv[i]} == "--port" && i + 1 < argc)
            port = static_cast<std::uint16_t>(std::stoi(argv[++i]));

    taipan::core::Router router;
    router.post<EchoRequest, EchoResponse>(
        "/echo",
        [](const taipan::core::RequestHead&, const EchoRequest& req) -> taipan::core::HandlerResult<EchoResponse> {
            return EchoResponse{std::string{"echo: "} + req.message};
        },
        200);

    taipan::http1::Http1Server server{router};
    server.start(port);
    std::cout << "quickstart: listening on 127.0.0.1:" << server.bound_port() << " (POST /echo, GET /openapi.json)\n";
    server.join();
    return 0;
}
```

```sh
cmake --preset default && cmake --build build --target quickstart_http1_server
./build/examples/quickstart/quickstart_http1_server --port 8080
curl -d '{"message":"hello"}' http://127.0.0.1:8080/echo        # 200 {"message":"echo: hello"}
curl -d '{"message":""}' http://127.0.0.1:8080/echo            # 422 Fail-Fast (min_length 1)
curl http://127.0.0.1:8080/openapi.json                        # generated OpenAPI 3.1 spec
```

The same route runs unchanged on `taipan::http2_raw` (h2c, multiplexed streams,
per-stream `RST_STREAM` on Fail-Fast, static HPACK) — only the server class in
`main.cpp` changes.

## Examples

- **`examples/quickstart`** — the 30-line `POST /echo` + `GET /openapi.json`
  walkthrough above (also runs unchanged on `taipan::http2_raw`).
- **`examples/realworld`** — the RealWorld domain suite (Wave 2): register/login,
  article CRUD with slug generation, Fail-Fast validation, chunked body round-trips
  and the generated `/openapi.json` — 57/57 tests.
- **`examples/techempower`** — thread-per-core TechEmpower benchmark server
  (`SO_REUSEPORT` + one `EpollEngine` per worker, HTTP/1.1 keep-alive + pipelining,
  dynamic `/json` body through P2996 `to_json`, literal `/plaintext` "Hello, World!",
  mandatory `Server`/RFC-7231 `Date` headers, graceful SIGTERM shutdown across all
  workers). Its acceptance suite spins the binary on a kernel-assigned port and drives
  it with a raw loopback client: `/json` and `/plaintext` routes, header checks, the
  `/nope` → 404 path, two pipelined GETs sliced out of one write by their
  `Content-Length` values, and SIGTERM → exit 0. Local measurements on the v0.1
  baseline (8 workers): **~431k RPS (`/plaintext`)**, **~426k RPS (`/json`)**,
  median latency **p50 ~163 µs**, **p99 < 2 ms**. See [ROADMAP.md](ROADMAP.md) Step 1.

## Architecture: one codebase, three scales

| Dimension | 1. Local (`Local / Edge`) | 2. Enterprise (`Enterprise / On-Premise`) | 3. Online (`Cloud / Highload`) |
| --- | --- | --- | --- |
| **Entry point** | `cmd/main_local.cpp` | `cmd/main_enterprise.cpp` | `cmd/main_cloud.cpp` |
| **Transport & I/O** | `StdioTransport` (MCP) or `taipan::http1` on `localhost` | `taipan::http2_raw` + `EpollEngine` | thread-per-core (`SO_REUSEPORT` + `io_uring`), native TLS 1.3 (`ALPN h2`) |
| **Storage** | `InMemoryRepository` (`std::shared_mutex`) or SQLite | PostgreSQL with connection pool and transactions | sharded non-blocking `libpq` + caching |
| **Middleware** | minimal pipeline (logging) | corporate JWT / mTLS, W3C `traceparent`, `/metrics` | rate limiter, Slowloris timeouts, frame quotas |
| **Delivery** | single binary for CLI / desktop | static build (`-static-libstdc++ -static-libgcc`) for enterprise / canned Linux distributions | multi-stage Docker (`distroless`, `-O3 -flto -march=x86-64-v3`) |

The full rationale, the dependency-inversion diagram and the safety guarantees
are in [ARCHITECTURE.md](ARCHITECTURE.md); the per-bounded-context invariants
(and the sterile-core rule) in [INTENTS.md](INTENTS.md).

## Build

Requires **g++-16** (C++26 reflection, `-freflection`) and CMake 3.30+. Three
ready-made presets live in [CMakePresets.json](CMakePresets.json):

```sh
cmake --preset default     # Debug, g++-16, -std=c++26 -freflection -fsanitize=address,undefined
cmake --preset release     # Release, -std=c++26 -freflection -O3 -flto
cmake --preset static-linux # Release, static libstdc++/libgcc for canned / enterprise Linux distributions
cmake --build build -j
ctest --test-dir build --output-on-failure --timeout 10   # 102/102 tests on the v0.1 baseline
```

Every test suite compiles and runs under ASan + UBSan (see `CTestCustom.cmake`
for the LSAN exit-code policy); parser coverage is extended by `libFuzzer`
targets (`fuzz_json_stream`, `fuzz_http2_frame`) tracked in Wave 5.

## Consume via FetchContent

```cmake
include(FetchContent)
FetchContent_Declare(
    taipan
    GIT_REPOSITORY https://github.com/taipan-cpp/taipan.git
    GIT_TAG v0.1
)
FetchContent_MakeAvailable(taipan)

target_link_libraries(my_app PRIVATE taipan::http1 taipan::core)   # taipan::codec / taipan::http2_raw / taipan::io::epoll as needed
```

`taipan::codec` propagates `-freflection` INTERFACE, so the reflected rungs
(`parse_into<T>`, `to_json<T>`, OpenAPI schema snippets) come alive exactly in
the TUs that register concrete DTOs — the library itself stays buildable with
any toolchain.

## Roadmap

Wave 5 completes the zero-dependency I/O story ([ROADMAP.md](ROADMAP.md),
Branch A). The shipped v0.1 part — `libs/io/epoll` (`EpollEngine` behind the
`taipan::core::IoEngine` port) and `http2_raw` + static HPACK (Wave 5.2) on top
of it, plus the `examples/techempower` thread-per-core TechEmpower server and its
6-test acceptance suite — is done and covered by the 102/102 suite. The remaining
Wave 5 steps, all tracked as GitHub issues (`help wanted` welcome):

- **Wave 5.3 — `IoUringEngine`** (`liburing`, same `IoEngine` port contract as `EpollEngine`);
- **Wave 5.4 — embeddable C-ABI `libtenon`** exposing `taipan::core` routers and reflected DTOs to plain-C hosts;
- **Wave 5.5 — symmetric client `taipan::client`** (HTTP/1.1, multiplexed HTTP/2, streaming SSE, Fail-Fast cut-off);
- **Fuzzing:** `fuzz_json_stream` and `fuzz_http2_frame` under `libFuzzer` as a nightly CI job;
- **Benchmarks:** `HTTP Arena` → `TechEmpower` — the `examples/techempower` acceptance suite
  (`/json`, `/plaintext`, headers, 404 path, one-write pipelining, SIGTERM exit 0) is done;
  non-blocking `libpq` and the TechEmpower PR are next;
- **Cross-platform `IoEngine` adapters:** `taipan::io::kqueue` (macOS/BSD) and `taipan::io::iocp` (Windows).

The `http2_nghttp2` intermediate bridge was removed in Wave 5.2 once the
zero-dependency `http2_raw` framer took over the h2c E2E RealWorld path; the
temporary `deps/` checkout went with it. Per-item status and the Branch B/C/D
trees live in `ROADMAP.md`.

## License

[MIT](LICENSE) — Copyright (c) 2026 taipan-cpp.
