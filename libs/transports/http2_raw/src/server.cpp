// SPDX-License-Identifier: MIT
// libs/transports/http2_raw/src/server.cpp — h2c server over taipan::core::IoEngine.
//
// The ONLY translation unit in this module with POSIX networking headers
// (<sys/socket.h>, <netinet/in.h>, <unistd.h>, <signal.h>). The frame/HPACK
// protocol layer and the public server header stay sterile (INTENTS.md §2).

#include "taipan/http2/frame.hpp"
#include "taipan/http2/hpack.hpp"
#include "taipan/http2/server.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdint>
#include <cstring>
#include <deque>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

namespace taipan::http2 {
namespace {

inline std::atomic<void*> active_server{nullptr};

} // namespace

namespace core = taipan::core;

// ---------------------------------------------------------------------------
// per-stream state (mirrors the former nghttp2 adapter's StreamState)
// ---------------------------------------------------------------------------
struct StreamState final {
    ~StreamState()
    {
        if (worker.joinable()) {
            wake();
            try { worker.join(); } catch (...) { /* best-effort */ }
        }
    }

    std::mutex mu;
    std::condition_variable cv;

    core::RequestHead head;
    std::deque<std::string> chunks;          // inbound DATA payload (pull queue)
    std::string body_accum;                  // stable body backing for yielded spans
    bool data_end = false;                   // END_STREAM seen (or RST on stream)
    bool aborted = false;                    // web::AbortSignal fired by router
    bool headers_done = false;
    std::atomic<bool> response_ready{false};
    std::atomic<bool> response_submitted{false};
    bool needs_rst = false;                  // RST_STREAM(CANCEL) after response flush
    taipan::core::RawResponse response;
    std::string response_body;               // kept alive until stream teardown
    std::thread worker;

    void wake() noexcept { cv.notify_all(); }
};

// ---------------------------------------------------------------------------
// per-connection state
// ---------------------------------------------------------------------------
struct ConnState final {
    explicit ConnState(taipan::core::Router& r, core::IoEngine& e, int fd) noexcept
        : router{r}, engine{e}, fd{fd} {}

    taipan::core::Router& router;
    core::IoEngine& engine;
    int fd = -1;
    core::Task<void> task;                   // keeps the connection coroutine frame alive

    std::string recv_buf;                    // bytes off the wire awaiting framing
    std::mutex out_mu;
    std::vector<std::string> out;            // queued wire frames (conn thread only)
    std::mutex mu;
    std::map<int32_t, std::shared_ptr<StreamState>> streams;
    std::map<int32_t, std::string> pending_header_block;   // HEADERS w/o END_HEADERS
    std::vector<std::thread> workers;        // joined at teardown
    HpackDecoder hpack;
    std::atomic<bool> stop_requested{false}; // flipped by Http2Server::stop()

    void queue(std::string frame) noexcept
    {
        std::lock_guard lk{out_mu};
        out.push_back(std::move(frame));
    }

    [[nodiscard]] auto take_wire() -> std::string
    {
        std::string wire;
        {
            std::lock_guard lk{out_mu};
            for (auto& f : out) wire.append(f);
            out.clear();
        }
        return wire;
    }
};

// ---------------------------------------------------------------------------
// response framing helpers (RFC 7540 §6)
// ---------------------------------------------------------------------------
[[nodiscard]] static auto make_frame(FrameType type, std::uint8_t flags, std::uint32_t stream_id,
                                     std::span<const std::byte> payload) -> std::string
{
    return frame_bytes(type, flags, stream_id, payload);
}

[[nodiscard]] static auto data_frames(std::uint32_t sid, std::string_view body, bool end_stream)
    -> std::vector<std::string>
{
    std::vector<std::string> out;
    constexpr std::size_t k_chunk = 16384;
    while (body.size() > k_chunk) {
        out.push_back(make_frame(FrameType::Data, 0, sid,
                                 std::span<const std::byte>{reinterpret_cast<const std::byte*>(body.data()), k_chunk}));
        body.remove_prefix(k_chunk);
    }
    out.push_back(make_frame(FrameType::Data, end_stream ? kFlagEndStream : std::uint8_t{0}, sid,
                             std::span<const std::byte>{reinterpret_cast<const std::byte*>(body.data()), body.size()}));
    return out;
}

static void send_response(ConnState& cs, std::uint32_t sid, std::shared_ptr<StreamState> st)
{
    const bool failfast = st->aborted && !st->data_end;
    const std::string ct = [&] {
        auto it = st->response.headers.find("Content-Type");
        return it != st->response.headers.end() ? it->second : std::string{"application/json"};
    }();
    HpackEncoder enc;
    const std::string hpack_block = enc.encode_response_headers(st->response.status, ct);
    const bool body_empty = st->response_body.empty();
    const std::uint8_t hdr_flags =
        kFlagEndHeaders | (body_empty && !failfast ? kFlagEndStream : std::uint8_t{0});
    cs.queue(make_frame(FrameType::Headers, hdr_flags, sid,
                        std::span<const std::byte>{reinterpret_cast<const std::byte*>(hpack_block.data()),
                                                   hpack_block.size()}));
    if (!body_empty) {
        for (auto& f : data_frames(sid, st->response_body, !failfast)) cs.queue(std::move(f));
    }
    if (failfast) cs.queue(rst_stream_frame(sid, kCancelErrorCode));
    st->response_submitted.store(true, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// lazy pull-model request body (mirrors the http1 / nghttp2 body_stream)
// ---------------------------------------------------------------------------
[[nodiscard]] static auto body_stream(std::shared_ptr<StreamState> st) -> core::ByteStream
{
    for (;;) {
        std::string chunk;
        {
            std::unique_lock lk{st->mu};
            if (st->chunks.empty() && !st->data_end && !st->aborted) {
                // No body bytes buffered and the client has not closed the
                // stream (no END_STREAM yet). Don't block the worker on a
                // stream the router is about to respond to/abort: ending the
                // generator lets the codec finalize from the bytes already
                // delivered (Fail-Fast must fire before the client END_STREAM).
                if (!st->body_accum.empty()) break;
                st->cv.wait(lk, [&] { return !st->chunks.empty() || st->data_end || st->aborted; });
            }
            if (st->aborted) break;
            if (st->chunks.empty()) {
                if (st->data_end) break;
                continue;
            }
            chunk = st->chunks.front();
            st->chunks.pop_front();
        }
        st->body_accum.append(chunk);
        co_yield std::span<const char>{st->body_accum.data() + st->body_accum.size() - chunk.size(), chunk.size()};
    }
}

// ---------------------------------------------------------------------------
// worker: taipan::core::Router::dispatch() runs off the connection's I/O thread
// ---------------------------------------------------------------------------
static void dispatch_stream(ConnState* cs, std::shared_ptr<StreamState> st)
{
    try {
        core::RequestHead head;
        {
            std::unique_lock lk{st->mu};
            st->cv.wait(lk, [&] { return !st->chunks.empty() || st->data_end || st->aborted; });
            head = st->head;
        }
        bool aborted = false;
        core::AbortSignal signal{[st, &aborted](core::AbortReason /*reason*/) noexcept {
            std::lock_guard lk{st->mu};
            st->aborted = true;
            aborted = true;
        }};
        auto stream = body_stream(st);
        taipan::core::RawResponse resp = cs->router.dispatch(std::move(head), stream, std::move(signal));
        {
            std::lock_guard lk{st->mu};
            st->response = std::move(resp);
            st->response_body = st->response.body;
            st->aborted = true;   // Fail-Fast marker: published BEFORE response_ready
            st->response_ready.store(true, std::memory_order_release);
        }
        cs->engine.cancel_fd(cs->fd);   // wake the connection coroutine to flush now
    } catch (...) {
        std::lock_guard lk{st->mu};
        if (!st->response_ready.load(std::memory_order_acquire)) {
            st->response = core::text_response(500, "Internal Server Error");
            st->response_body = st->response.body;
            st->aborted = true;
            st->response_ready.store(true, std::memory_order_release);
        }
        cs->engine.cancel_fd(cs->fd);
    }
}

// ---------------------------------------------------------------------------
// per-connection coroutine (reactor thread of the connection's EpollEngine)
// ---------------------------------------------------------------------------
[[nodiscard]] static auto run_connection(ConnState* cs) -> core::Task<void>
{
    const int fd = cs->fd;

    // 1) client connection preface — exactly 24 magic octets (RFC 7540 §3.5)
    {
        std::array<std::byte, 4096> tmp{};
        while (cs->recv_buf.size() < kConnectionPreface.size()) {
            auto r = co_await cs->engine.async_read(fd, std::span<std::byte>{tmp});
            if (!r || *r == 0) co_return;
            cs->recv_buf.append(reinterpret_cast<const char*>(tmp.data()), *r);
        }
        if (cs->recv_buf.substr(0, kConnectionPreface.size()) != kConnectionPreface) co_return;
        cs->recv_buf.erase(0, kConnectionPreface.size());
    }

    // 2) server preface — an empty SETTINGS frame (must be the first frame out)
    cs->queue(settings_frame());

    auto pump_out = [&]() -> core::Task<void> {
        while (true) {
            auto wire = cs->take_wire();
            if (wire.empty()) break;
            auto w = co_await cs->engine.async_write(
                fd, std::span<const std::byte>{reinterpret_cast<const std::byte*>(wire.data()), wire.size()});
            if (!w) break;
        }
    };

    for (;;) {
        if (cs->stop_requested.load(std::memory_order_acquire)) co_return;

        // (1) flush outbound
        co_await pump_out();

        // (2) submit whatever the workers produced
        {
            std::vector<std::pair<std::uint32_t, std::shared_ptr<StreamState>>> ready;
            {
                std::lock_guard lk{cs->mu};
                for (auto& [id, st] : cs->streams)
                    if (st->response_ready.load(std::memory_order_acquire) &&
                        !st->response_submitted.load(std::memory_order_acquire))
                        ready.emplace_back(static_cast<std::uint32_t>(id), st);
            }
            for (auto& [sid, st] : ready) send_response(*cs, sid, st);
        }
        co_await pump_out();

        // (3) inbound bytes
        std::array<std::byte, 16384> buf{};
        auto r = co_await cs->engine.async_read(fd, std::span<std::byte>{buf});
        if (!r) {
            if (r.error().value() == ECANCELED) continue;   // worker wake-up: pump + re-read
            break;
        }
        if (*r == 0) break;
        cs->recv_buf.append(reinterpret_cast<const char*>(buf.data()), *r);

        // (4) drain complete frames from recv_buf
        for (;;) {
            const auto left = std::string_view{cs->recv_buf};
            auto hdr_or =
                FrameHeader::parse(std::span<const std::byte>{reinterpret_cast<const std::byte*>(left.data()),
                                                             left.size()});
            if (!hdr_or) {
                if (hdr_or.error() == FramerError::NeedMoreData) break;
                cs->queue(goaway_frame(0, kProtocolErrorCode));
                co_await pump_out();
                co_return;
            }
            if (left.size() < kFrameHeaderSize + hdr_or->length) break;   // payload not fully buffered
            const std::string payload = std::string{left.substr(kFrameHeaderSize, hdr_or->length)};
            cs->recv_buf.erase(0, kFrameHeaderSize + hdr_or->length);
            const auto& hdr = *hdr_or;

            switch (hdr.type) {
            case FrameType::Settings: {
                if (!hdr.ack()) {
                    cs->queue(settings_ack_frame());
                    for (std::size_t i = 0; i + 6 <= payload.size(); i += 6) {
                        const std::uint16_t id = (static_cast<std::uint8_t>(payload[i]) << 8) |
                                                 static_cast<std::uint8_t>(payload[i + 1]);
                        const std::uint32_t val =
                            (static_cast<std::uint8_t>(payload[i + 2]) << 24) |
                            (static_cast<std::uint8_t>(payload[i + 3]) << 16) |
                            (static_cast<std::uint8_t>(payload[i + 4]) << 8) | static_cast<std::uint8_t>(payload[i + 5]);
                        if (id == 1) cs->hpack.set_dynamic_max(val);   // SETTINGS_HEADER_TABLE_SIZE
                    }
                }
                break;
            }
            case FrameType::WindowUpdate:
                break;
            case FrameType::Ping: {
                if (!hdr.ack()) {
                    std::array<std::byte, 8> echo{};
                    const auto n = std::min<std::size_t>(payload.size(), 8);
                    for (std::size_t i = 0; i < n; ++i) echo[i] = static_cast<std::byte>(payload[i]);
                    cs->queue(ping_frame(std::span<const std::byte>{echo}, true));
                }
                break;
            }
            case FrameType::GoAway:
                co_return;
            case FrameType::Priority:
                break;
            case FrameType::RstStream: {
                std::lock_guard lk{cs->mu};
                auto it = cs->streams.find(static_cast<int32_t>(hdr.stream_id));
                if (it != cs->streams.end()) {
                    auto st = it->second;
                    {
                        std::lock_guard slk{st->mu};
                        st->aborted = true;
                        st->data_end = true;
                    }
                    st->wake();
                }
                break;
            }
            case FrameType::Headers: {
                std::string_view hb = payload;
                if ((hdr.flags & kFlagPadded) != 0 && !hb.empty()) {
                    const std::uint8_t padlen = static_cast<std::uint8_t>(hb[0]);
                    if (hb.size() < 1 + padlen) break;
                    hb = hb.substr(1, hb.size() - 1 - padlen);
                }
                if ((hdr.flags & kFlagPriority) != 0 && hb.size() >= 5) hb = hb.substr(5);
                auto& pending = cs->pending_header_block[hdr.stream_id];
                pending.append(hb.data(), hb.size());
                if (!hdr.end_headers()) break;
                auto decoded = cs->hpack.decode(std::span<const std::byte>{
                    reinterpret_cast<const std::byte*>(pending.data()), pending.size()});
                pending.clear();
                if (!decoded) {
                    cs->queue(rst_stream_frame(hdr.stream_id, kProtocolErrorCode));
                    break;
                }
                auto st = std::make_shared<StreamState>();
                for (const auto& hf : *decoded) {
                    if (hf.name == ":method") st->head.method = core::http_method_from_string(hf.value);
                    else if (hf.name == ":path") st->head.path = hf.value;
                    else if (!hf.name.empty() && hf.name.front() != ':') st->head.headers.emplace(hf.name, hf.value);
                }
                st->headers_done = true;
                if (hdr.end_stream()) st->data_end = true;
                {
                    std::lock_guard lk{cs->mu};
                    cs->streams.emplace(static_cast<int32_t>(hdr.stream_id), st);
                }
                st->worker = std::thread{dispatch_stream, cs, st};
                cs->workers.push_back(std::move(st->worker));
                break;
            }
            case FrameType::Continuation: {
                auto& pending = cs->pending_header_block[hdr.stream_id];
                pending.append(payload.data(), payload.size());
                if (!hdr.end_headers()) break;
                auto decoded = cs->hpack.decode(std::span<const std::byte>{
                    reinterpret_cast<const std::byte*>(pending.data()), pending.size()});
                pending.clear();
                if (!decoded) {
                    cs->queue(rst_stream_frame(hdr.stream_id, kProtocolErrorCode));
                    break;
                }
                auto st = std::make_shared<StreamState>();
                for (const auto& hf : *decoded) {
                    if (hf.name == ":method") st->head.method = core::http_method_from_string(hf.value);
                    else if (hf.name == ":path") st->head.path = hf.value;
                    else if (!hf.name.empty() && hf.name.front() != ':')
                        st->head.headers.emplace(hf.name, hf.value);
                }
                st->headers_done = true;
                if (hdr.end_stream()) st->data_end = true;
                {
                    std::lock_guard lk{cs->mu};
                    cs->streams.emplace(static_cast<int32_t>(hdr.stream_id), st);
                }
                st->worker = std::thread{dispatch_stream, cs, st};
                cs->workers.push_back(std::move(st->worker));
                break;
            }
            case FrameType::Data: {
                std::string_view db = payload;
                if ((hdr.flags & kFlagPadded) != 0 && !db.empty()) {
                    const std::uint8_t padlen = static_cast<std::uint8_t>(db[0]);
                    if (db.size() < 1 + padlen) break;
                    db = db.substr(1, db.size() - 1 - padlen);
                }
                const std::uint32_t consumed = static_cast<std::uint32_t>(db.size());
                if (consumed > 0) {
                    cs->queue(window_update_frame(0, consumed));
                    cs->queue(window_update_frame(hdr.stream_id, consumed));
                }
                std::lock_guard lk{cs->mu};
                auto it = cs->streams.find(static_cast<int32_t>(hdr.stream_id));
                if (it != cs->streams.end()) {
                    auto st = it->second;
                    {
                        std::lock_guard slk{st->mu};
                        if (!db.empty()) st->chunks.emplace_back(db.data(), db.size());
                        if (hdr.end_stream()) st->data_end = true;
                    }
                    st->wake();
                }
                break;
            }
            default:
                break;
            }
        }
    }
    co_return;
}

// ---------------------------------------------------------------------------
// server lifecycle
// ---------------------------------------------------------------------------
struct Http2Server::Impl final {
    explicit Impl(taipan::core::Router& router) noexcept : router_{router} {}
    ~Impl() = default;

    taipan::core::Router& router_;
    taipan::io::epoll::EpollEngine engine_;
    std::atomic<int> listen_fd_{-1};
    std::atomic<bool> stop_requested_{false};
    std::uint16_t bound_port_{0};
    std::thread reactor_;
    core::Task<void> accept_task_;
    mutable std::mutex conns_mu_;
    std::vector<std::shared_ptr<ConnState>> conns_;
};


Http2Server::Http2Server(taipan::core::Router& router) noexcept : impl_{std::make_unique<Impl>(router)} {}
Http2Server::~Http2Server() { stop(); join(); }

// accept coroutine as a free function (heap-allocated coroutine frame; a
// lambda coroutine can be stack-elided by the compiler and would dangle once
// start() returns — the engine resumes it later on the reactor thread).
[[nodiscard]] auto Http2Server::accept_loop(Impl* impl) -> core::Task<void>
{
    const int listen_fd = impl->listen_fd_.load(std::memory_order_acquire);
    while (!impl->stop_requested_.load(std::memory_order_acquire)) {
        auto ares = co_await impl->engine_.async_accept(listen_fd);
        if (!ares) {
            if (ares.error().value() == ECANCELED) break;
            if (impl->stop_requested_.load(std::memory_order_acquire)) break;
            continue;
        }
        auto cs = std::make_shared<ConnState>(impl->router_, impl->engine_, ares.value());
        {
            std::lock_guard lk{impl->conns_mu_};
            impl->conns_.push_back(cs);
        }
        cs->task = run_connection(cs.get());
        impl->engine_.schedule(cs->task.native_handle());
    }
    co_return;
}

void Http2Server::start(std::uint16_t port)
{
    if (impl_->reactor_.joinable()) throw std::runtime_error("http2_raw: server already started");

    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) throw std::runtime_error("http2_raw: socket() failed");

    const int on = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0) {
        ::close(fd);
        throw std::runtime_error("http2_raw: setsockopt(SO_REUSEADDR) failed");
    }
    struct timeval tv {};
    tv.tv_usec = 200'000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        throw std::runtime_error("http2_raw: bind(127.0.0.1:" + std::to_string(port) + ") failed");
    }
    if (::listen(fd, 128) < 0) {
        ::close(fd);
        throw std::runtime_error("http2_raw: listen() failed");
    }
    struct sockaddr_in bound {};
    socklen_t bound_len = sizeof(bound);
    if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&bound), &bound_len) < 0) {
        ::close(fd);
        throw std::runtime_error("http2_raw: getsockname() failed");
    }
    impl_->bound_port_ = static_cast<std::uint16_t>(::ntohs(bound.sin_port));
    impl_->listen_fd_.store(fd, std::memory_order_release);
    impl_->stop_requested_.store(false, std::memory_order_release);

    // process-global SIGINT/SIGTERM plumbing (async-signal-safe store only).
    static std::once_flag signal_flag;
    std::call_once(signal_flag, [] {
        struct sigaction sa {};
        sa.sa_handler = [](int /*signo*/) noexcept {
            auto* server = static_cast<Http2Server*>(active_server.load(std::memory_order_relaxed));
            if (server) server->stop_requested_flag().store(true, std::memory_order_relaxed);
        };
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        ::sigaction(SIGINT, &sa, nullptr);
        ::sigaction(SIGTERM, &sa, nullptr);
    });
    active_server.store(this, std::memory_order_release);

    // reactor thread first, then schedule the accept coroutine (frame is heap
    // allocated because accept_loop is a free function).
    impl_->reactor_ = std::thread{[this] { impl_->engine_.run(); }};
    impl_->accept_task_ = accept_loop(impl_.get());
    impl_->engine_.schedule(impl_->accept_task_.native_handle());
    static_cast<void>(impl_->accept_task_.native_handle());
}

// Join every stream worker of every listed connection. The joinable handle
// lives in ConnState::workers (StreamState only holds the moved-from handle
// and therefore joins nothing); this runs after the reactor drained the
// cancel resumes and before the connection shared_ptrs are released, or
// still-joinable workers hit std::terminate at process exit. Sets aborted +
// data_end under lock and wakes workers so dispatch_stream can exit first.
static void drain_stream_workers(std::vector<std::shared_ptr<ConnState>> snapshot)
{
    for (auto& cs : snapshot) {
        {
            std::lock_guard lk{cs->mu};
            for (auto& [id, st] : cs->streams) {
                std::lock_guard slk{st->mu};
                st->aborted = true;
                st->data_end = true;
                st->wake();
            }
        }
        for (auto& t : cs->workers)
            if (t.joinable()) t.join();
        const int cfd = cs->fd;
        cs->fd = -1;
        if (cfd >= 0) {
            ::shutdown(cfd, SHUT_RDWR);
            ::close(cfd);
        }
    }
    snapshot.clear();
}

void Http2Server::stop()
{
    impl_->stop_requested_.store(true, std::memory_order_release);
    active_server.store(nullptr, std::memory_order_release);

    // Cancel every pending wait (accept loop + per-connection reads) BEFORE
    // stopping the reactor so the suspended coroutine frames actually run to
    // completion and are reclaimed (otherwise LeakSanitizer flags them).
    {
        const int listen_fd = impl_->listen_fd_.exchange(-1, std::memory_order_acq_rel);
        if (listen_fd >= 0) impl_->engine_.cancel_fd(listen_fd);

        std::vector<std::shared_ptr<ConnState>> snapshot;
        {
            std::lock_guard lk{impl_->conns_mu_};
            snapshot = impl_->conns_;
        }
        for (auto& cs : snapshot) {
            cs->stop_requested.store(true, std::memory_order_release);
            // Wake every stream worker blocked on the stream's condition
            // variable so dispatch_stream can run to its co_return BEFORE the
            // reactor drains and the descriptor is closed; otherwise the
            // worker thread outlives teardown and its stranded frame/stack
            // gets reported as an LSan leak / std::terminate at process exit.
            {
                std::lock_guard lk{cs->mu};
                for (auto& [id, st] : cs->streams) {
                    std::lock_guard slk{st->mu};
                    st->aborted = true;
                    st->data_end = true;
                    st->wake();
                }
            }
            const int cfd = cs->fd;
            if (cfd >= 0) impl_->engine_.cancel_fd(cfd);
        }
    }

    impl_->engine_.stop();

    {
        const int listen_fd = impl_->listen_fd_.load(std::memory_order_acquire);
        if (listen_fd >= 0) ::close(listen_fd);
        impl_->listen_fd_.store(-1, std::memory_order_release);
    }
}

void Http2Server::join()
{
    impl_->engine_.stop();
    if (impl_->reactor_.joinable()) impl_->reactor_.join();
    std::vector<std::shared_ptr<ConnState>> snapshot;
    {
        std::lock_guard lk{impl_->conns_mu_};
        snapshot = std::move(impl_->conns_);
        impl_->conns_.clear();
    }
    drain_stream_workers(std::move(snapshot));
}

auto Http2Server::bound_port() const noexcept -> std::uint16_t { return impl_->bound_port_; }

auto Http2Server::stop_requested_flag() noexcept -> std::atomic<bool>& { return impl_->stop_requested_; }

} // namespace taipan::http2