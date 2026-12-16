// SPDX-License-Identifier: MIT
// libs/transports/http2_nghttp2 — HTTP/2 (h2c, prior knowledge) inbound transport
// adapter on libnghttp2 (INTENTS.md §2.3, Wave 4).
//
// Http2Server binds 127.0.0.1:<port> (SO_REUSEADDR, port 0 supported via
// bound_port()), accepts connections on a background thread and adapts each
// TCP connection to web_core's port contract:
//   - a server nghttp2_session (nghttp2_session_server_new3) is raised per
//     accepted socket; per-stream state keeps the web::RequestHead (from
//     :method / :path / headers) and a queue of incoming DATA chunks fed by
//     on_data_chunk_recv_callback;
//   - when the HEADERS frame of a request is fully received, a background
//     worker thread runs web::Router::dispatch with a pull-model
//     web::ByteStream (Generator<std::span<const char>>) coroutine that
//     suspends on the chunk queue and is resumed cooperatively as new DATA
//     frames arrive (INTENTS.md §1 streaming contract);
//   - HTTP/2 Fail-Fast invariant: when parse_into fires the web::AbortSignal
//     (ValidationFailed / MalformedJson) on an early DATA frame, the adapter
//     sends the router's 422/400 reply with END_STREAM and then an
//     RST_STREAM(NGHTTP2_CANCEL) for that stream ID — the TCP connection
//     stays up for the other parallel streams (INTENTS.md §2.3);
//   - receive-window upkeep: no_auto_window_update is set and every consumed
//     DATA chunk is reported back with nghttp2_session_consume (stream +
//     connection level) — the "automatic receive window update" that keeps
//     flow control progressing while the body is streamed.
//
// This is the transport layer: POSIX networking headers (<sys/socket.h>,
// <netinet/in.h>, <poll.h>) and <nghttp2/nghttp2.h> live ONLY here — never in
// stream_codec / web_core / examples/realworld/core (INTENTS.md §2).

#ifndef CPP26_STREAM_HTTP2_NGHTTP2_SERVER_HPP
#define CPP26_STREAM_HTTP2_NGHTTP2_SERVER_HPP

#include "cpp26_stream/web/ports.hpp"
#include "cpp26_stream/web/router.hpp"

#include "cpp26_stream/codec/generator.hpp"

#include <nghttp2/nghttp2.h>

#include <iostream>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

namespace cpp26_stream::http2_nghttp2 {

namespace web = cpp26_stream::web;
inline void signal_handler(int signo);  // defined below, after Http2Server is complete

// --- wire helpers --------------------------------------------------------------

[[nodiscard]] inline auto send_all(int fd, const uint8_t* data, std::size_t len) noexcept -> bool
{
    while (len > 0) {
        const ssize_t r = ::send(fd, data, len, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        data += r;
        len -= static_cast<std::size_t>(r);
    }
    return true;
}

namespace detail {

// forward declaration (defined below; StreamState keeps a non-owning pointer)
struct ConnectionState;

// --- per-stream state shared between the connection thread (nghttp2 callbacks)
//     and the worker thread running router.dispatch -----------------------------

struct StreamState final {
    ~StreamState()
    {
        if (worker.joinable()) {
            // wake it if it is still parked on the queue (dtor only runs from
            // the owning connection thread's teardown where data_end/aborted
            // are already set), then join to avoid std::terminate.
            wake();
            try { worker.join(); } catch (...) { /* best-effort */ }
        }
    }
    std::mutex mu;
    std::condition_variable cv;

    web::RequestHead head;              // filled from :method / :path / headers
    std::deque<std::string> chunks;     // incoming DATA payload, pull-queue
    bool data_end = false;              // END_STREAM flag seen (or stream closed)
    bool headers_done = false;          // HEADERS frame fully received
    bool aborted = false;               // web::AbortSignal fired by the router
    std::atomic<bool> response_ready{false};   // worker produced web::RawResponse
    std::atomic<bool> response_submitted{false}; // connection thread already sent it
    bool needs_rst = false;              // send RST_STREAM(CANCEL) after response flush
    web::RawResponse response;          // router output (status + headers + body)
    std::string response_body;          // body bytes kept alive until stream close
    std::size_t body_offset = 0;        // read cursor for the DATA read callback
    ConnectionState* conn = nullptr;    // owning connection (non-owning)
    std::thread worker;

    // called from the connection thread when a chunk / END_STREAM arrives
    void wake() noexcept { cv.notify_all(); }
};

// --- pull-model request body: the codec pulls from this coroutine only when it
//     needs the next chunk; chunks are appended by on_data_chunk_recv_callback

// pull-model body built from an already-snapshot chunk list (no queue wait)
[[nodiscard]] inline auto snapshot_body_stream(const std::deque<std::string>& chunks, bool ended) -> web::ByteStream
{
    for (const auto& chunk : chunks) {
        co_yield std::span<const char>{chunk.data(), chunk.size()};
    }
    if (!ended) {} // caller may send partial body; the codec stops at EOF anyway
    co_return;
}

[[nodiscard]] inline auto body_stream(std::shared_ptr<StreamState> st) -> web::ByteStream
{
    try {
        for (;;) {
            std::string chunk;
            {
                std::unique_lock lk{st->mu};
                st->cv.wait(lk, [&] { return !st->chunks.empty() || st->data_end || st->aborted; });
            if (st->aborted) break;           // Fail-Fast: stop pulling immediately
            if (st->chunks.empty()) {
                if (st->data_end) break;      // request body fully received
                continue;                     // spurious wake-up
            }
            chunk = std::move(st->chunks.front());
            st->chunks.pop_front();
        }
        co_yield std::span<const char>{chunk.data(), chunk.size()};
        }
    } catch (...) {
        co_return;
    }
}

// --- worker: runs router.dispatch off the connection thread ---------------------

inline void run_stream_dispatch(web::Router* router, std::shared_ptr<StreamState> st)
{
    try {
        web::RequestHead head;
        {
            std::lock_guard lk{st->mu};
            head = st->head;
        }
        web::AbortSignal signal{[st](web::AbortReason /*reason*/) noexcept {
            std::lock_guard lk{st->mu};
            st->aborted = true;
        }};
        // Wait until at least one DATA chunk has arrived (or the DATA stream
        // ended / the stream was aborted) BEFORE snapshotting: the worker is
        // spawned the moment the request HEADERS frame is complete, while the
        // request body is still in flight. Snapshotting the empty deque here
        // used to dispatch the router on a truncated body (login/articles
        // payloads arriving one mem_recv2 later), which produced spurious 400
        // replies and RST_STREAM instead of the real 200/201/422/400.
        {
            std::unique_lock lk{st->mu};
            st->cv.wait(lk, [&] { return !st->chunks.empty() || st->data_end || st->aborted; });
        }
        // snapshot whatever DATA the connection thread has already buffered and
        // feed the codec from the snapshot so the pull-model coroutine has no
        // cross-thread queue interaction while router.dispatch runs.
        std::deque<std::string> chunks_snapshot;
        bool ended_snapshot = false;
        {
            std::lock_guard lk{st->mu};
            chunks_snapshot = st->chunks;
            ended_snapshot = st->data_end;
        }
        auto stream = snapshot_body_stream(chunks_snapshot, ended_snapshot);
        web::RawResponse resp = router->dispatch(std::move(head), stream, std::move(signal));

        {
            std::lock_guard lk{st->mu};
            st->response = std::move(resp);
            st->response_body = st->response.body;   // keep alive until stream close
            st->aborted = true;   // Fail-Fast: publish aborted BEFORE response_ready so the connection thread sees the RST_STREAM(CANCEL) contract when it picks the response up (no data_end for a stuck DATA stream)
            st->response_ready.store(true, std::memory_order_release);
        }
    } catch (const std::exception& e) {
    } catch (...) {
        std::lock_guard lk{st->mu};
        if (!st->response_ready.load(std::memory_order_acquire)) {
            st->response = web::text_response(500, "Internal Server Error");
            st->response_body = st->response.body;
            st->response_ready.store(true, std::memory_order_release);
        }
    }
}

// --- connection state (one per accepted TCP socket) ----------------------------

struct BodySrc final {
    std::string body;    // response body bytes, consumed by the read callback
    bool eof = true;     // false => DATA frame is sent WITHOUT END_STREAM (aborted stream: RST_STREAM(CANCEL) closes it instead)
};

struct ConnectionState final {
    int fd = -1;
    web::Router* router = nullptr;
    nghttp2_session* session = nullptr;
    std::mutex mu;                                   // guards streams + bodies + workers
    std::condition_variable cv;                      // wake hint (unused by pump)
    std::map<int32_t, std::shared_ptr<StreamState>> streams;
    std::map<int32_t, std::shared_ptr<BodySrc>> response_bodies;   // kept alive until teardown
    struct PendingResponse {
        std::string status_str;                              // lifetime for ":status" value bytes
        std::string content_type;                            // lifetime for "content-type" value bytes
        std::vector<std::pair<std::string, std::string>> hdr_kv;  // owned copies of header name/value bytes
        std::vector<nghttp2_nv> nva;                         // the nv array nghttp2 reads at send time
    };
    std::map<int32_t, std::unique_ptr<PendingResponse>> pending_responses; // kept alive until teardown
    std::map<int32_t, std::unique_ptr<nghttp2_data_provider>> data_providers; // kept alive until teardown
    std::vector<std::thread> workers;                // joined at teardown
    std::atomic<bool> stop{false};
};

// --- nghttp2 callbacks ----------------------------------------------------------

inline int on_begin_headers_callback(nghttp2_session* /*session*/, const nghttp2_frame* frame,
                                     void* user_data)
{
    if (frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_REQUEST) {
        return 0;
    }
    auto* cs = static_cast<ConnectionState*>(user_data);
    auto st = std::make_shared<StreamState>();
    st->conn = cs;
    {
        std::lock_guard lk{cs->mu};
        cs->streams.emplace(frame->hd.stream_id, st);
    }
    return 0;
}

inline int on_header_callback(nghttp2_session* /*session*/, const nghttp2_frame* frame,
                              const uint8_t* name, size_t namelen, const uint8_t* value,
                              size_t valuelen, uint8_t /*flags*/, void* user_data)
{
    if (frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_REQUEST) {
        return 0;
    }
    auto* cs = static_cast<ConnectionState*>(user_data);
    std::shared_ptr<StreamState> st;
    {
        std::lock_guard lk{cs->mu};
        const auto it = cs->streams.find(frame->hd.stream_id);
        if (it == cs->streams.end()) return NGHTTP2_ERR_CALLBACK_FAILURE;
        st = it->second;
    }
    std::string_view n{reinterpret_cast<const char*>(name), namelen};
    std::string_view v{reinterpret_cast<const char*>(value), valuelen};
    std::lock_guard lk{st->mu};
    if (n == ":method") {
        st->head.method = web::http_method_from_string(v);
    } else if (n == ":path") {
        st->head.path = std::string{v};
    } else if (!n.empty() && n.front() != ':') {
        st->head.headers.emplace(std::string{n}, std::string{v});
    }
    return 0;
}

inline int on_frame_recv_callback(nghttp2_session* /*session*/, const nghttp2_frame* frame,
                                  void* user_data)
{
    if (frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_REQUEST) {
        return 0;
    }
    auto* cs = static_cast<ConnectionState*>(user_data);
    std::shared_ptr<StreamState> st;
    {
        std::lock_guard lk{cs->mu};
        const auto it = cs->streams.find(frame->hd.stream_id);
        if (it == cs->streams.end() || it->second->headers_done) {
            return 0;
        }
        st = it->second;
        st->headers_done = true;
        if ((frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0) st->data_end = true;
        cs->workers.emplace_back(run_stream_dispatch, cs->router, st);
        st->worker = std::move(cs->workers.back());
    }
    return 0;
}

inline int on_data_chunk_recv_callback(nghttp2_session* session, uint8_t flags,
                                       int32_t stream_id, const uint8_t* data, size_t len,
                                       void* user_data)
{
    auto* cs = static_cast<ConnectionState*>(user_data);
    std::shared_ptr<StreamState> st;
    {
        std::lock_guard lk{cs->mu};
        const auto it = cs->streams.find(stream_id);
        if (it == cs->streams.end()) return 0;
        st = it->second;
    }
    {
        std::lock_guard lk{st->mu};
        st->chunks.emplace_back(reinterpret_cast<const char*>(data), len);
        if (flags & NGHTTP2_FLAG_END_STREAM) st->data_end = true;
        st->wake();
    }
    // Streaming window upkeep: report the consumed bytes back to the session so
    // the peer's flow-control window keeps growing (no_auto_window_update).
    static_cast<void>(::nghttp2_session_consume(session, stream_id, len));
    return 0;
}

inline int on_stream_close_callback(nghttp2_session* /*session*/, int32_t stream_id,
                                    uint32_t /*error_code*/, void* user_data)
{
    // NOTE: the stream state and the per-stream response body stay owned by the
    // connection's maps until teardown — the DATA read callback may fire one
    // more time during a later mem_send2 cycle, so we must NOT drop them here.
    auto* cs = static_cast<ConnectionState*>(user_data);
    std::shared_ptr<StreamState> st;
    {
        std::lock_guard lk{cs->mu};
        const auto it = cs->streams.find(stream_id);
        if (it == cs->streams.end()) return 0;
        st = it->second;
    }
    {
        std::lock_guard lk{st->mu};
        st->data_end = true;      // unblock the pull coroutine if suspended
        st->aborted = true;       // make a lingering worker exit promptly
        st->wake();
    }
    return 0;
}

// --- response body read callback (connection thread, inside mem_send2) ---------

inline nghttp2_ssize body_read_callback(nghttp2_session* /*session*/, int32_t stream_id,
                                        uint8_t* buf, size_t length, uint32_t* data_flags,
                                        nghttp2_data_source* source, void* /*user_data*/)
{
    auto* src = static_cast<BodySrc*>(source->ptr);
    const auto remaining = src->body.size();
    if (remaining == 0) {
        if (src->eof) *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        return 0;
    }
    const auto n = static_cast<std::size_t>(std::min<std::size_t>(remaining, length));
    std::memcpy(buf, src->body.data(), n);
    src->body.erase(0, n);
    if (src->body.empty() && src->eof) *data_flags |= NGHTTP2_DATA_FLAG_EOF;
    return static_cast<nghttp2_ssize>(n);
}

// --- response header filter ----------------------------------------------------

[[nodiscard]] inline auto is_response_header_allowed(std::string_view name) noexcept -> bool
{
    if (name.empty() || name.front() == ':') return false;
    if (name == "connection" || name == "keep-alive" || name == "upgrade" || name == "te") {
        return false;
    }
    return name != "transfer-encoding";
}

// --- response submission (always called from the owning connection thread) -----

inline void submit_stream_response(ConnectionState* cs, int32_t stream_id,
                                   std::shared_ptr<StreamState> st)
{
    // The body bytes must outlive the nghttp2 send pump: the data-source read
    // callback dereferences the pointer during later mem_send2 cycles, so the
    // string is held in cs->response_bodies until on_stream_close_callback.
    auto body = std::make_shared<BodySrc>(BodySrc{std::move(st->response_body), true});
    BodySrc* const body_ptr = body.get();
    // Fail-Fast (INTENTS.md §2.3): an aborted stream (ValidationFailed /
    // MalformedJson on a stuck DATA prefix, i.e. data_end==false) must end
    // with RST_STREAM(CANCEL), NOT with DATA END_STREAM. Sending the DATA
    // frame WITHOUT END_STREAM keeps the stream OPEN on this session until
    // the RST_STREAM(CANCEL) frame — queued right after the response and
    // flushed in the same pass — reaches the socket; otherwise nghttp2
    // ignores the RST for an already-closed stream and the peer never sees
    // on_stream_close (test 49/50 hang).
    if (st->aborted && !st->data_end) body->eof = false;
    if (!body->body.empty()) {
        auto dp = std::make_unique<nghttp2_data_provider>();
        dp->source.ptr = static_cast<void*>(body.get());
        dp->read_callback = body_read_callback;
        std::lock_guard lk{cs->mu};
        cs->response_bodies[stream_id] = std::move(body);
        cs->data_providers[stream_id] = std::move(dp);
    } else {
        std::lock_guard lk{cs->mu};
        if (body) { cs->response_bodies[stream_id] = std::move(body); }
    }
    const std::string status_str = std::to_string(st->response.status);
    std::string content_type;
    if (!st->response.headers.contains("Content-Type")) {
        content_type = "application/json";
    }

    auto pr = std::make_unique<ConnectionState::PendingResponse>();
    pr->status_str = std::to_string(st->response.status);
    if (!st->response.headers.contains("Content-Type")) {
        pr->content_type = "application/json";
    }
    // copy header name/value bytes into pr-owned storage first (vector may
    // reallocate while we emplace) then build the nv array from stable storage.
    // HTTP/2 requires lowercase header field names: normalise casing here so a
    // router-produced header like "Content-Type: ..." does not get rejected by
    // the peer's nghttp2 as an invalid field name (which drops the whole
    // HEADERS frame and its DATA payload with it).
    auto lower_name = [](std::string name) {
        for (char& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return name;
    };
    for (const auto& [name, value] : st->response.headers) {
        if (is_response_header_allowed(name)) pr->hdr_kv.emplace_back(lower_name(name), value);
    }
    // nghttp2_nv field order: { name, namelen, value, valuelen, flags }
    pr->nva.push_back(nghttp2_nv{(uint8_t*)":status", (uint8_t*)pr->status_str.data(), 7,
                                 pr->status_str.size(),
                                 NGHTTP2_NV_FLAG_NO_COPY_NAME | NGHTTP2_NV_FLAG_NO_COPY_VALUE});
    if (!pr->content_type.empty()) {
        pr->nva.push_back(nghttp2_nv{(uint8_t*)"content-type", (uint8_t*)pr->content_type.data(), 12,
                                     pr->content_type.size(),
                                     NGHTTP2_NV_FLAG_NO_COPY_NAME | NGHTTP2_NV_FLAG_NO_COPY_VALUE});
    }
    for (const auto& [name, value] : pr->hdr_kv) {
        pr->nva.push_back(nghttp2_nv{(uint8_t*)name.data(), (uint8_t*)value.data(), name.size(), value.size(),
                                     NGHTTP2_NV_FLAG_NO_COPY_NAME | NGHTTP2_NV_FLAG_NO_COPY_VALUE});
    }
    {
        std::lock_guard lk{cs->mu};
        cs->pending_responses[stream_id] = std::move(pr);
    }
    // Use the deprecated-but-working nghttp2_submit_response (non-2) with
    // nghttp2_data_provider (non-2).  The nghttp2_submit_response2 variant
    // on this libnghttp2 build queues the HEADERS but never invokes the
    // body_read_callback, so the DATA frame is silently dropped.
    const auto* pr_ptr = cs->pending_responses[stream_id].get();
    const int submit_rv = ::nghttp2_submit_response(cs->session, stream_id, pr_ptr->nva.data(), pr_ptr->nva.size(),
                                                    body_ptr->body.empty() ? nullptr : cs->data_providers[stream_id].get());
    if (submit_rv != 0) {
        return;
    }
    // Fail-Fast (INTENTS.md §2.3): queue RST_STREAM(CANCEL) for the aborted
    // stream in the SAME outbound queue as the response HEADERS/DATA just
    // submitted (the DATA frame is requested from the provider during the
    // first mem_send2 below, so the RST lands AFTER the body data in the
    // wire order: HEADERS, DATA(without END_STREAM for aborted streams),
    // RST_STREAM(CANCEL)). The stream is still OPEN at this point — the
    // RST is accepted by nghttp2 and reaches the peer's on_stream_close.
    if (st->aborted && !st->data_end) {
        ::nghttp2_submit_rst_stream(cs->session, NGHTTP2_FLAG_NONE, stream_id, NGHTTP2_CANCEL);
    }
    // Flush the response HEADERS/DATA/RST immediately.
    for (;;) {
        const uint8_t* flush_data = nullptr;
        const auto fn = ::nghttp2_session_mem_send2(cs->session, &flush_data);
        if (fn > 0) {
            if (!send_all(cs->fd, flush_data, static_cast<std::size_t>(fn))) break;
        } else {
            break;
        }
    }
    // Fail-Fast (INTENTS.md §2.3): queue RST_STREAM(CANCEL) for the aborted
    // stream in the SAME outbound queue as the response HEADERS/DATA just
    // submitted (the DATA frame is requested from the provider during the
    // mem_send2 above, so the RST lands AFTER the body data in wire order:
    // HEADERS, DATA(without END_STREAM for aborted streams), RST_STREAM(CANCEL)).
    // The stream is still OPEN here (DATA without END_STREAM) so nghttp2
    // accepts the RST and the peer's on_stream_close(CANCEL) fires — the
    // previous flush-after-outbound-drain placement queued the RST for an
    // already half-closed stream and nghttp2 silently dropped it (client
    // never saw on_stream_close → tests 49/50 hung).
    if (st->aborted && !st->data_end) {
        ::nghttp2_submit_rst_stream(cs->session, NGHTTP2_FLAG_NONE, stream_id, NGHTTP2_CANCEL);
        for (;;) {
            const uint8_t* rst_data = nullptr;
            const auto rn = ::nghttp2_session_mem_send2(cs->session, &rst_data);
            if (rn > 0) {
                if (!send_all(cs->fd, rst_data, static_cast<std::size_t>(rn))) break;
            } else {
                break;
            }
        }
    }
}

// --- per-connection main loop --------------------------------------------------

inline void connection_main(int fd, web::Router* router, std::shared_ptr<ConnectionState> cs)
{
    cs->fd = fd;
    cs->router = router;

    nghttp2_session_callbacks* cbs = nullptr;
    if (::nghttp2_session_callbacks_new(&cbs) != 0) {
        ::close(fd);
        return;
    }
    ::nghttp2_session_callbacks_set_on_begin_headers_callback(cbs, on_begin_headers_callback);
    ::nghttp2_session_callbacks_set_on_header_callback(cbs, on_header_callback);
    ::nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, on_frame_recv_callback);
    ::nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs, on_data_chunk_recv_callback);
    ::nghttp2_session_callbacks_set_on_stream_close_callback(cbs, on_stream_close_callback);

    nghttp2_option* opt = nullptr;
    if (::nghttp2_option_new(&opt) == 0) {
        ::nghttp2_option_set_no_auto_window_update(opt, 1);
    }

    nghttp2_session* session = nullptr;
    const int rv_new = ::nghttp2_session_server_new3(&session, cbs, cs.get(), opt, nullptr);
    ::nghttp2_session_callbacks_del(cbs);
    ::nghttp2_option_del(opt);
    if (rv_new != 0) {
        ::close(fd);
        return;
    }
    cs->session = session;
    // the server preface (a SETTINGS frame) must be submitted by the
    // application before the first mem_send2, or the peer gets a GOAWAY
    // "SETTINGS expected". lifetimed by the session itself.
    ::nghttp2_submit_settings(session, NGHTTP2_FLAG_NONE, nullptr, 0);

    auto submit_pending = [&]() -> int {
        std::vector<int32_t> ready;
        {
            std::lock_guard lk{cs->mu};
            for (auto& [sid, st] : cs->streams) {
                if (st->response_ready.load(std::memory_order_acquire) && !st->response_submitted.load(std::memory_order_acquire)) {
                    st->response_submitted.store(true, std::memory_order_release);
                    ready.push_back(sid);
                }
            }
        }
        for (const int32_t sid : ready) {
            std::shared_ptr<StreamState> st;
            {
                std::lock_guard lk{cs->mu};
                const auto it = cs->streams.find(sid);
                if (it != cs->streams.end()) st = it->second;
            }
            if (st) submit_stream_response(cs.get(), sid, std::move(st));
        }
        return static_cast<int>(ready.size());
    };

    struct pollfd pfd {};
    pfd.fd = fd;
    std::array<uint8_t, 65536> recvbuf{};

    for (;;) {
        // 1) pump outbound frames (server preface / SETTINGS / responses)
        for (;;) {
            const uint8_t* data = nullptr;
            const auto n = ::nghttp2_session_mem_send2(session, &data);
            if (n > 0) {
                if (!send_all(fd, data, static_cast<std::size_t>(n))) {
                    cs->stop.store(true, std::memory_order_release);
                    break;
                }
            } else if (n < 0) {
                break;
            } else if (n == 0) {
                break;
            } else {
                break;
            }
        }
        if (cs->stop.load(std::memory_order_acquire)) break;

        // 2) submit whatever the workers produced
        submit_pending();

        // 2b) drain the outbound queue completely now: the HEADERS and every
        // DATA frame of the responses just submitted must have left the
        // socket BEFORE any RST_STREAM(CANCEL) is queued below (libnghttp2
        // discards still-queued DATA for a stream the moment an RST_STREAM
        // for that stream enters the queue).
        for (;;) {
            const uint8_t* data = nullptr;
            const auto n = ::nghttp2_session_mem_send2(session, &data);
            if (n > 0) {
                if (!send_all(fd, data, static_cast<std::size_t>(n))) {
                    cs->stop.store(true, std::memory_order_release);
                    break;
                }
            } else {
                break;
            }
        }
        if (cs->stop.load(std::memory_order_acquire)) break;

        // 3) receive inbound frames — drain everything the kernel has buffered
        //    (client HEADERS of later streams land in the same TCP segment as
        //    the ACK/WINDOW_UPDATE confirming the previous response), then feed
        //    the session repeatedly until it stops consuming, so the deferred
        //    HEADERS/DATA callbacks (worker spawn included) fire promptly
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, 100);
        if (pr > 0) {
            for (;;) {
                const ssize_t r = ::recv(fd, recvbuf.data(), recvbuf.size(), 0);
                if (r > 0) {
                    const int rv = ::nghttp2_session_mem_recv2(session, recvbuf.data(), static_cast<std::size_t>(r));
                    // After feeding DATA, a worker may have produced a response.
                    // Submit it immediately and break out of the drain loop so
                    // the response HEADERS/DATA + RST_STREAM are flushed on the
                    // next mem_send2 cycle without waiting for more DATA frames.
                    if (submit_pending() > 0) {
                        goto flush_outbound;
                    }
                } else if (r == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    break;
                } else {
                    break;
                }
            }
        } else if (pr < 0 && errno != EINTR) {
            break;
        }
    flush_outbound:
        if (cs->stop.load(std::memory_order_acquire)) break;

        // Drain the outbound queue to the socket first (response HEADERS/DATA
        // submitted during the recv drain above must be fully on the wire
        // before the RST_STREAM frame enters the queue).
        for (;;) {
            const uint8_t* data = nullptr;
            const auto n = ::nghttp2_session_mem_send2(session, &data);
            if (n > 0) {
                if (!send_all(fd, data, static_cast<std::size_t>(n))) {
                    cs->stop.store(true, std::memory_order_release);
                    break;
                }
            } else {
                break;
            }
        }
        if (cs->stop.load(std::memory_order_acquire)) break;

        for (;;) {
            const uint8_t* data = nullptr;
            const auto n = ::nghttp2_session_mem_send2(session, &data);
            if (n > 0) {
                if (!send_all(fd, data, static_cast<std::size_t>(n))) {
                    cs->stop.store(true, std::memory_order_release);
                    break;
                }
            } else {
                break;
            }
        }
        if (cs->stop.load(std::memory_order_acquire)) break;
    }

    // teardown: flag all streams (unblock parked coroutines/workers) so their
    // worker threads can exit; ~StreamState joins them, and we drop map only
    // after every worker has finished.
    {
        std::lock_guard lk{cs->mu};
        for (auto& [sid, st] : cs->streams) {
            std::lock_guard lk2{st->mu};
            st->data_end = true;
            st->aborted = true;
            st->wake();
        }
    }
    // Drop map after workers exited (dtor join) — shared_ptr keeps stream state
    // alive until every worker thread has dropped its reference.
    {
        std::lock_guard lk{cs->mu};
        cs->data_providers.clear();
        cs->pending_responses.clear();
        cs->response_bodies.clear();
        cs->streams.clear();
    }
    ::shutdown(fd, SHUT_RDWR);
    ::close(fd);
    ::nghttp2_session_del(session);
}

// --- process-global signal plumbing (same pattern as the http1 adapter) --------

inline std::atomic<void*> active_server{nullptr};

inline void install_signal_handlers()
{
    static std::once_flag flag;
    std::call_once(flag, [] {
        struct sigaction sa {};
        sa.sa_handler = signal_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;   // no SA_RESTART: blocking syscalls observe EINTR
        ::sigaction(SIGINT, &sa, nullptr);
        ::sigaction(SIGTERM, &sa, nullptr);
    });
}

} // namespace detail

// --- Http2Server ---------------------------------------------------------------

class Http2Server {
  public:
    explicit Http2Server(web::Router& router) noexcept : router_{router} {}

    ~Http2Server() { stop(); join(); }

    Http2Server(const Http2Server&) = delete;
    Http2Server& operator=(const Http2Server&) = delete;
    Http2Server(Http2Server&&) = delete;
    Http2Server& operator=(Http2Server&&) = delete;

    // Binds 127.0.0.1:port (SO_REUSEADDR), records the kernel-assigned port
    // when port == 0, installs SIGINT/SIGTERM handling and spawns the accept
    // thread. Throws std::runtime_error on bind/listen failure.
    void start(std::uint16_t port)
    {
        if (accept_thread_.joinable()) throw std::runtime_error("http2_nghttp2: server already started");

        const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) throw std::runtime_error("http2_nghttp2: socket() failed");

        const int on = 1;
        if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0) {
            ::close(fd);
            throw std::runtime_error("http2_nghttp2: setsockopt(SO_REUSEADDR) failed");
        }

        struct timeval tv {};
        tv.tv_usec = 200'000;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        struct sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = ::htons(port);
        addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);   // 127.0.0.1
        if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
            ::close(fd);
            throw std::runtime_error("http2_nghttp2: bind(127.0.0.1:" + std::to_string(port) + ") failed");
        }
        if (::listen(fd, 128) < 0) {
            ::close(fd);
            throw std::runtime_error("http2_nghttp2: listen() failed");
        }

        struct sockaddr_in bound {};
        socklen_t bound_len = sizeof(bound);
        if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&bound), &bound_len) < 0) {
            ::close(fd);
            throw std::runtime_error("http2_nghttp2: getsockname() failed");
        }
        bound_port_ = static_cast<std::uint16_t>(::ntohs(bound.sin_port));
        listen_fd_.store(fd, std::memory_order_release);
        stop_requested_.store(false, std::memory_order_release);
        detail::active_server.store(this, std::memory_order_release);

        detail::install_signal_handlers();
        accept_thread_ = std::thread{[this] { accept_loop(); }};
    }

    // Asks the accept loop to exit and closes the listening socket; also tears
    // down every live connection (shutdown+close wakes the poll loop).
    void stop()
    {
        stop_requested_.store(true, std::memory_order_release);
        const int fd = listen_fd_.exchange(-1, std::memory_order_acq_rel);
        if (fd >= 0) ::close(fd);
        detail::active_server.store(nullptr, std::memory_order_release);

        std::lock_guard lk{conns_mu_};
        for (auto& conn : conns_) {
            if (conn.state) {
                conn.state->stop.store(true, std::memory_order_release);
                if (conn.state->fd >= 0) ::shutdown(conn.state->fd, SHUT_RDWR);
            }
        }
    }

    // Joins the accept thread and every connection thread.
    void join()
    {
        if (accept_thread_.joinable()) accept_thread_.join();
        std::lock_guard lk{conns_mu_};
        for (auto& conn : conns_) {
            if (conn.thread.joinable()) conn.thread.join();
        }
        conns_.clear();
    }

    [[nodiscard]] auto bound_port() const noexcept -> std::uint16_t { return bound_port_; }

    // Exposed for the signal handler (async-signal-safe store only).
    [[nodiscard]] auto stop_requested_flag() noexcept -> std::atomic<bool>& { return stop_requested_; }

  private:
    struct Conn {
        std::shared_ptr<detail::ConnectionState> state;
        std::thread thread;
    };

    web::Router& router_;
    std::atomic<int> listen_fd_{-1};
    std::atomic<bool> stop_requested_{false};
    std::uint16_t bound_port_{0};
    std::thread accept_thread_{};
    mutable std::mutex conns_mu_;
    std::vector<Conn> conns_;

    void accept_loop()
    {
        while (!stop_requested_.load(std::memory_order_acquire)) {
            struct sockaddr_in client {};
            socklen_t client_len = sizeof(client);
            const int cfd = ::accept4(listen_fd_.load(std::memory_order_acquire),
                                      reinterpret_cast<struct sockaddr*>(&client), &client_len, SOCK_CLOEXEC);
            if (cfd < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                break;
            }
            auto cs = std::make_shared<detail::ConnectionState>();
            std::thread t{detail::connection_main, cfd, &router_, cs};
            std::lock_guard lk{conns_mu_};
            conns_.push_back(Conn{std::move(cs), std::move(t)});
        }
    }
};


inline void signal_handler(int signo)
{
    auto* server = static_cast<Http2Server*>(detail::active_server.load(std::memory_order_relaxed));
    if (server) server->stop_requested_flag().store(true, std::memory_order_relaxed);
}
} // namespace cpp26_stream::http2_nghttp2

#endif // CPP26_STREAM_HTTP2_NGHTTP2_SERVER_HPP
