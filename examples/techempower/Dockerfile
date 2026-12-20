# examples/techempower/Dockerfile — TechEmpower Framework Benchmarks image.
#
# Multi-stage build on ubuntu:26.04 with g++-16:
#   * builder stage — configures with the "release" preset (C++26, -freflection)
#     and builds ONLY taipan_techempower in Release with -O3 -march=native
#     -DNDEBUG; no sanitizers anywhere in the final binary (AGENTS.md: the
#     sanitizer flags belong to the Debug development build, never to the
#     benchmark image);
#   * runtime stage — distroless-ish minimal ubuntu:26.04 scratch carrying just
#     the binary (static C++ runtime via the release preset's -static-libstdc++
#     -static-libgcc would be ideal, but the default release preset already
#     links dynamically; the runtime stage therefore keeps libc/libstdc++ by
#     copying the built binary and its needed libs is left to the host image —
#     the benchmark harness runs on the same ubuntu:26.04 base).
#
# Build:  docker build -t taipan-techempower -f examples/techempower/Dockerfile .
# Run:    docker run --rm -p 8080:8080 taipan-techempower
# Smoke:  curl http://127.0.0.1:8080/json  /  http://127.0.0.1:8080/plaintext

FROM ubuntu:26.04 AS builder

RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        g++-16 cmake ninja-build ca-certificates && \
    rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . /src

# Release optimisation flags pinned by the TFB requirement: -O3 -march=native
# -DNDEBUG. The project's own CMAKE_CXX_FLAGS_RELEASE already contains
# -O3 -DNDEBUG; the toolset line below adds -march=native and the Release-only
# compile options on the taipan_techempower target add the same set.
RUN cmake -S /src -B /src/build -G Ninja \
        -DCMAKE_CXX_COMPILER=g++-16 \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CXX_FLAGS="-std=c++26 -freflection -O3 -march=native -DNDEBUG" \
        -DTAIPAN_BUILD_TESTS=OFF \
        -DTAIPAN_BUILD_EXAMPLES=ON && \
    cmake --build /src/build -j "$(nproc)" --target taipan_techempower

FROM ubuntu:26.04 AS runtime

RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        libstdc++6 ca-certificates && \
    rm -rf /var/lib/apt/lists/*

COPY --from=builder /src/build/examples/techempower/taipan_techempower /usr/local/bin/taipan_techempower

EXPOSE 8080
ENV PORT=8080

ENTRYPOINT ["/usr/local/bin/taipan_techempower"]
CMD ["--port", "8080"]
