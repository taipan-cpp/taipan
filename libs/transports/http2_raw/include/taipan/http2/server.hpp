// SPDX-License-Identifier: MIT
// libs/transports/http2_raw — zero-dependency HTTP/2 (h2c) inbound transport.
//
// Http2Server binds 127.0.0.1:<port> (SO_REUSEADDR, port 0 supported via
// bound_port()), runs an EpollEngine reactor and adapts each accepted TCP
// connection to web_core's port contract with fully coroutine-driven I/O over
// taipan::core::IoEngine:
//   - client connection preface `PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n` verified,
//     then the mandatory SETTINGS / SETTINGS ACK exchange;
//   - 9-byte binary frame parsing (frame.hpp) with strict bounds/size checks;
//   - HPACK header decoding/encoding (hpack.hpp) for HEADERS blocks;
//   - multiplexed streams: per-stream DATA chunk queues are fed lazily into a
//     pull-model web::ByteStream; router.dispatch (taipan::core) runs in a
//     background worker thread per stream;
//   - Fail-Fast invariant (INTENTS.md §2.3): on web::AbortSignal
//     (ValidationFailed / MalformedJson) fired BEFORE the client's END_STREAM,
//     the adapter sends the router's 422/400 HEADERS + DATA reply and an
//     RST_STREAM(CANCEL = 0x8) for that stream id — the TCP connection stays up
//     for the other parallel streams.
//
// Transport layer: POSIX networking headers (<sys/socket.h>, <netinet/in.h>,
// <unistd.h>) live ONLY in src/server.cpp — never in this header, never in
// taipan::core / taipan::codec (INTENTS.md §2).

#ifndef TAIPAN_HTTP2_SERVER_HPP
#define TAIPAN_HTTP2_SERVER_HPP

#include "taipan/core/io_engine.hpp"
#include "taipan/io/epoll/engine.hpp"
#include "taipan/web/ports.hpp"
#include "taipan/web/router.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>

namespace taipan::http2 {
namespace core = taipan::core;

// One-shot-per-bind server; mirrors the taipan::http1 adapter API so that
// examples/realworld and the acceptance tests switch with a rename.
class Http2Server {
  public:
    explicit Http2Server(core::Router& router) noexcept;
    ~Http2Server();

    Http2Server(const Http2Server&) = delete;
    Http2Server& operator=(const Http2Server&) = delete;
    Http2Server(Http2Server&&) = delete;
    Http2Server& operator=(Http2Server&&) = delete;

    // Binds 127.0.0.1:port (SO_REUSEADDR), records the kernel-assigned port
    // when port == 0, starts the EpollEngine reactor thread and the accept
    // coroutine. Throws std::runtime_error on bind/listen failure.
    void start(std::uint16_t port);

    // Asks the reactor to stop, closes the listening socket and tears down
    // every live connection (shutdown + close wakes their coroutine reads).
    void stop();

    // Joins the reactor thread (and every per-connection coroutine/worker it
    // owns). Idempotent.
    void join();

    // The bound port — meaningful after start(); for port 0 it is the
    // kernel-assigned port the tests dial.
    [[nodiscard]] auto bound_port() const noexcept -> std::uint16_t;

    // Async-signal-safe flag surface used by the SIGINT/SIGTERM plumbing
    // (the handler only flips this flag; stop()/join() do the teardown).
    [[nodiscard]] auto stop_requested_flag() noexcept -> std::atomic<bool>&;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    [[nodiscard]] static auto accept_loop(Impl* impl) -> core::Task<void>;
};

} // namespace taipan::http2

#endif // TAIPAN_HTTP2_SERVER_HPP