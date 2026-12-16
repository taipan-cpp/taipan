# taipan

**`taipan`** is a modular, zero-dependency web microframework for C++26: streaming JSON parsing on C++20
coroutines, static reflection (`P2996`) and structural annotations (`P3394`) for declarative DTO mapping,
Fail-Fast validation, and automatic `/openapi.json` generation — built around **DDD (Ports & Adapters)**
and **IDD (Intent-Driven & Interface-Driven Development)** so one codebase runs at three scales, **Local → Enterprise → Cloud**.

The sterile core (`taipan::codec`, `taipan::core`) knows nothing about OS sockets, epoll/io_uring or any
particular HTTP version; concrete adapters (`EpollEngine`/`IoUringEngine`, `taipan::http1`,
`taipan::http2` (zero-dependency binary framer), `taipan::client`, `StdioTransport` for MCP) plug into its
port contracts. Incoming bytes are pulled lazily through the coroutine lexer — no intermediate DOM on the
hot path — and the first annotation violation fires `AbortSignal`, so the transport cuts the stream
(`RST_STREAM` in HTTP/2, socket close in HTTP/1.1) without reading the rest of the body.

## Quickstart (30 lines)

`POST /echo` with a typed DTO: the router streams the body through `parse_into<EchoRequest>` itself, the
`min_length`/`max_length` annotations are checked Fail-Fast (a `""` or a 200-char message replies `422`
before the handler runs), and `GET /openapi.json` is generated from the registered routes.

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

The same route runs unchanged on `taipan::http2` (h2c, multiplexed streams, per-stream `RST_STREAM` on
Fail-Fast) — only the server class in `main.cpp` changes.

## Architecture: one codebase, three scales

| Dimension | 1. Local (`Local / Edge`) | 2. Enterprise (`Enterprise / On-Premise`) | 3. Online (`Cloud / Highload`) |
| --- | --- | --- | --- |
| **Entry point** | `cmd/main_local.cpp` | `cmd/main_enterprise.cpp` | `cmd/main_cloud.cpp` |
| **Transport & I/O** | `StdioTransport` (MCP) or `taipan::http1` on `localhost` | `taipan::http2` + `EpollEngine` | thread-per-core (`SO_REUSEPORT` + `io_uring`), native TLS 1.3 (`ALPN h2`) |
| **Storage** | `InMemoryRepository` (`std::shared_mutex`) or SQLite | PostgreSQL with connection pool and transactions | sharded non-blocking `libpq` + caching |
| **Middleware** | minimal pipeline (logging) | corporate JWT / mTLS, W3C `traceparent`, `/metrics` | rate limiter, Slowloris timeouts, frame quotas |
| **Delivery** | single binary for CLI / desktop | static build (`-static-libstdc++ -static-libgcc`) for Astra Linux | multi-stage Docker (`distroless`, `-O3 -flto -march=x86-64-v3`) |

The full rationale, the dependency-inversion diagram and the safety guarantees are in
[ARCHITECTURE.md](ARCHITECTURE.md); the per-bounded-context invariants in [INTENTS.md](INTENTS.md).

## Build

Requires **g++-16** (C++26 reflection, `-freflection`) and CMake 3.30+. Three ready-made presets live in
[CMakePresets.json](CMakePresets.json):

```sh
cmake --preset default     # Debug, g++-16, -std=c++26 -freflection -fsanitize=address,undefined
cmake --preset release     # Release, -std=c++26 -freflection -O3 -flto
cmake --preset static-linux # Release, static libstdc++/libgcc for canned OS (Astra Linux)
cmake --build build -j
ctest --test-dir build --output-on-failure --timeout 10
```

Every test suite compiles and runs under ASan + UBSan (see `CTestCustom.cmake` for the LSAN exit-code
policy); parser coverage is extended by `libFuzzer` targets in Wave 5.2.

## Consume via FetchContent

```cmake
include(FetchContent)
FetchContent_Declare(
    taipan
    GIT_REPOSITORY https://github.com/taipan-cpp/taipan.git
    GIT_TAG v0.1
)
FetchContent_MakeAvailable(taipan)

target_link_libraries(my_app PRIVATE taipan::http1 taipan::core)   # taipan::codec / taipan::http2 / taipan::io::epoll as needed
```

`taipan::codec` propagates `-freflection` INTERFACE, so the reflected rungs (`parse_into<T>`,
`to_json<T>`, OpenAPI schema snippets) come alive exactly in the TUs that register concrete DTOs — the
library itself stays buildable with any toolchain.

## Contributing

The Wave-5 I/O story is **half done on purpose**: `libs/io/epoll` (`EpollEngine`) is implemented and
wired, but the `IoUringEngine` adapter (`liburing`, same `taipan::core::IoEngine` port contract) is a
**`help wanted`** community slot — see `ROADMAP.md` (Branch A, Wave 5.1). If you have written an
io_uring reactor before, that is the highest-leverage contribution right now: the coroutine awaitable
surface, the HTTP/2 framer and the router are already in place and tested behind the port. Good first
issues also include fuzz targets (`fuzz_json_stream`, `fuzz_http2_frame`) and the TS/Python client
generator from `P2996` DTOs (Branch B).

## License

[MIT](LICENSE) — Copyright (c) 2026 taipan-cpp.
