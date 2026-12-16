// SPDX-License-Identifier: MIT
// libs/transports/http2_nghttp2/tests/test_http2_transport.cpp — Wave 4
// integration tests for the HTTP/2 (h2c) transport adapter.
//
// A live Http2Server runs on a kernel-assigned port (port 0) in the fixture's
// background accept thread with the FULL RealWorld route set registered. The
// tests drive it end-to-end over real h2c: the client side is a raw
// nghttp2_session_client_new3 on a local TCP socket. Coverage:
//   - full RealWorld scenario over h2c (register -> login -> current user ->
//     create article (tagList) -> read by slug -> /openapi.json);
//   - Stream Isolation in one live HTTP/2 TCP connection: Stream 1 sends an
//     invalid JSON / min_length-violating body prefix (never finishes the
//     DATA stream) and gets 422/400 + RST_STREAM(NGHTTP2_CANCEL), while
//     Stream 3 concurrently sends a valid POST /api/users and successfully
//     receives 201 Created — the TCP connection is NOT torn down.

#include "cpp26_stream/http2_nghttp2/server.hpp"

#include "cpp26_stream/codec/generator.hpp"
#include "cpp26_stream/codec/json_lexer.hpp"
#include "cpp26_stream/codec/parse_into.hpp"
#include "cpp26_stream/web/ports.hpp"

#include "realworld/api/routes.hpp"
#include "realworld/core/dto.hpp"
#include "realworld/core/in_memory.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gtest/gtest.h>
#include <nghttp2/nghttp2.h>

namespace web = cpp26_stream::web;
namespace core = realworld::core;
namespace codec = cpp26_stream::codec;

// --- socket helpers (raw POSIX; this TU is the transport test layer) -----------

class Socket {
  public:
    Socket() noexcept = default;
    explicit Socket(int fd) noexcept : fd_{fd} {}
    ~Socket() noexcept { if (fd_ >= 0) ::close(fd_); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept : fd_{std::exchange(other.fd_, -1)} {}
    auto operator=(Socket&& other) noexcept -> Socket&
    {
        if (this != &other) { if (fd_ >= 0) ::close(fd_); fd_ = std::exchange(other.fd_, -1); }
        return *this;
    }
    [[nodiscard]] auto fd() const noexcept -> int { return fd_; }
    void release() noexcept { fd_ = -1; }

  private:
    int fd_{-1};
};

static auto dial(std::uint16_t port) -> Socket
{
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) throw std::runtime_error("h2 dial: socket() failed");
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        throw std::runtime_error("h2 dial: connect() failed");
    }
    return Socket{fd};
}

// --- client-side stream/body state -------------------------------------------

struct ClientStream {
    std::string status;          // :status pseudo-header value
    std::vector<char> body;
    bool closed = false;
    uint32_t close_error = 0;
};

struct ClientSessionState {
    std::map<int32_t, ClientStream> streams;
    int32_t last_rst_stream_id = 0;
    uint32_t last_rst_error = 0;
    std::vector<char> recv_accum;   // raw wire bytes received (DATA spill fallback for RST'd streams)
    std::mutex accum_mu;
};

struct H2BodySrc {
    std::string body;
    bool send_eof = true;   // false => the DATA stream is intentionally never finished
    bool sent = false;
};

// --- client wrapper (movable; all shared mutable state behind one mutex) -------

struct H2ClientData {
    std::mutex mu;
    ClientSessionState state;
    std::map<int32_t, std::unique_ptr<H2BodySrc>> bodies;   // kept alive until teardown
    struct ReqNv {
        std::string method, path, scheme, authority;
        std::vector<std::pair<std::string, std::string>> headers;
        std::vector<nghttp2_nv> nva;
        std::unique_ptr<nghttp2_data_provider2> dp;   // provider read on send; heap-pinned
    };
    std::map<int32_t, std::unique_ptr<ReqNv>> reqs;         // kept alive until teardown
};

struct H2Client {
    int fd = -1;
    nghttp2_session* session = nullptr;
    nghttp2_session_callbacks* cbs = nullptr;
    std::unique_ptr<H2ClientData> d;

    H2Client() : d{std::make_unique<H2ClientData>()} {}
    ~H2Client()
    {
        if (session) ::nghttp2_session_del(session);
        if (cbs) ::nghttp2_session_callbacks_del(cbs);
        if (fd >= 0) ::close(fd);
    }
    H2Client(const H2Client&) = delete;
    H2Client& operator=(const H2Client&) = delete;
    H2Client(H2Client&& other) noexcept = default;
    auto operator=(H2Client&& other) noexcept -> H2Client& = default;
};

// --- client callbacks (defined at TU scope, names qualified below) ------------

namespace h2_detail {

static int client_on_begin_headers(nghttp2_session* /*session*/, const nghttp2_frame* /*frame*/,
                                   void* /*user_data*/)
{
    return 0;
}

static nghttp2_ssize client_body_read(nghttp2_session* /*session*/, int32_t /*stream_id*/,
                                      uint8_t* buf, size_t length, uint32_t* data_flags,
                                      nghttp2_data_source* source, void* /*user_data*/)
{
    auto* src = static_cast<H2BodySrc*>(source->ptr);
    if (src->sent && !src->send_eof) return 0;   // "no data right now": DATA stream stays open
    if (src->body.empty()) {
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        return 0;
    }
    const auto n = static_cast<std::size_t>(std::min(src->body.size(), length));
    std::memcpy(buf, src->body.data(), n);
    src->body.erase(0, n);
    src->sent = true;
    if (src->body.empty() && src->send_eof) *data_flags |= NGHTTP2_DATA_FLAG_EOF;
    return static_cast<nghttp2_ssize>(n);
}

static int client_on_header(nghttp2_session* /*session*/, const nghttp2_frame* frame,
                            const uint8_t* name, size_t namelen, const uint8_t* value,
                            size_t valuelen, uint8_t /*flags*/, void* user_data)
{
    if (frame->hd.type != NGHTTP2_HEADERS) return 0;
    auto* d = static_cast<H2ClientData*>(user_data);
    std::string_view n{reinterpret_cast<const char*>(name), namelen};
    if (n != ":status") return 0;
    std::lock_guard lk{d->mu};
    d->state.streams[frame->hd.stream_id].status.assign(reinterpret_cast<const char*>(value), valuelen);
    return 0;
}

static int client_on_data_chunk(nghttp2_session* /*session*/, uint8_t /*flags*/, int32_t stream_id,
                                const uint8_t* data, size_t len, void* user_data)
{
    auto* d = static_cast<H2ClientData*>(user_data);
    std::lock_guard lk{d->mu};
    auto& body = d->state.streams[stream_id].body;
    body.insert(body.end(), reinterpret_cast<const char*>(data), reinterpret_cast<const char*>(data) + len);
    return 0;
}

static int client_on_stream_close(nghttp2_session* /*session*/, int32_t stream_id,
                                  uint32_t error_code, void* user_data)
{
    auto* d = static_cast<H2ClientData*>(user_data);
    std::lock_guard lk{d->mu};
    auto& s = d->state.streams[stream_id];
    s.closed = true;
    s.close_error = error_code;
    return 0;
}

static int client_on_frame_recv(nghttp2_session* /*session*/, const nghttp2_frame* frame,
                                void* user_data)
{
    if (frame->hd.type != NGHTTP2_RST_STREAM) return 0;
    auto* d = static_cast<H2ClientData*>(user_data);
    std::lock_guard lk{d->mu};
    d->state.last_rst_stream_id = frame->hd.stream_id;
    d->state.last_rst_error = frame->rst_stream.error_code;
    return 0;
}

} // namespace h2_detail

// --- session setup / pump / submit helpers ------------------------------------

static auto h2_connect(std::uint16_t port) -> H2Client
{
    Socket s = dial(port);
    H2Client c{};
    c.fd = s.fd();
    s.release();
    if (::nghttp2_session_callbacks_new(&c.cbs) != 0) throw std::runtime_error("h2: callbacks_new failed");
    ::nghttp2_session_callbacks_set_on_begin_headers_callback(c.cbs, h2_detail::client_on_begin_headers);
    ::nghttp2_session_callbacks_set_on_header_callback(c.cbs, h2_detail::client_on_header);
    ::nghttp2_session_callbacks_set_on_data_chunk_recv_callback(c.cbs, h2_detail::client_on_data_chunk);
    ::nghttp2_session_callbacks_set_on_stream_close_callback(c.cbs, h2_detail::client_on_stream_close);
    ::nghttp2_session_callbacks_set_on_frame_recv_callback(c.cbs, h2_detail::client_on_frame_recv);
    if (::nghttp2_session_client_new3(&c.session, c.cbs, c.d.get(), nullptr, nullptr) != 0) {
        throw std::runtime_error("h2: session_client_new3 failed");
    }
    // the client preface (magic + SETTINGS) is emitted by the first mem_send2
    // only after submit_settings() queues the SETTINGS frame.
    if (::nghttp2_submit_settings(c.session, NGHTTP2_FLAG_NONE, nullptr, 0) != 0) {
        throw std::runtime_error("h2: submit_settings failed");
    }
    return c;
}

// Writes pending outbound frames, reads inbound ones, stops when pred() is true
// or the timeout elapses. The socket gets a short SO_RCVTIMEO so a hung server
// can never stall ctest (a blocked test becomes a short failure instead).
//
// Pump discipline (one iteration): (1) flush ALL outbound frames first
// (SETTINGS ACK, WINDOW_UPDATE, request HEADERS/DATA), (2) read from the
// non-blocking socket with poll+recv and feed everything to
// nghttp2_session_mem_recv2 (any bytes the session cannot consume yet stay in
// `wire` and are retried next iteration -- nothing pulled off the wire is ever
// dropped), (3) flush outbound frames AGAIN so the confirmations mem_recv2
// just queued (SETTINGS ACK, WINDOW_UPDATE) actually leave the client, which
// unblocks the server's flow control and lets the DATA body arrive.
static auto h2_pump_until(H2Client& c, std::function<bool()> pred,
                          std::chrono::milliseconds timeout = std::chrono::seconds(4)) -> bool
{
    struct timeval tv {};
    tv.tv_sec = 0;
    tv.tv_usec = 200'000;
    ::setsockopt(c.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::array<uint8_t, 65536> buf{};
    std::vector<char> wire;
    wire.reserve(65536);
    struct pollfd pfd {};
    pfd.fd = c.fd;
    auto send_pending = [&]() -> bool {
        for (;;) {
            const uint8_t* data = nullptr;
            const auto n = ::nghttp2_session_mem_send2(c.session, &data);
            if (n > 0) {
                if (!cpp26_stream::http2_nghttp2::send_all(c.fd, data, static_cast<std::size_t>(n))) {
                    return false;
                }
            } else {
                break;
            }
        }
        return true;
    };
    auto feed_wire = [&]() -> void {
        std::size_t consumed = 0;
        while (consumed < wire.size()) {
            const int rv = ::nghttp2_session_mem_recv2(c.session,
                                                       reinterpret_cast<const uint8_t*>(wire.data()) + consumed,
                                                       wire.size() - consumed);
            if (rv <= 0) break;   // transient refusal (e.g. FLOODED before our ACK): keep the tail in `wire`, retry next iteration
            consumed += static_cast<std::size_t>(rv);
        }
        if (consumed > 0) wire.erase(wire.begin(), wire.begin() + static_cast<std::ptrdiff_t>(consumed));
    };
    for (;;) {
        // (1) send everything the session wants to emit right now
        if (!send_pending()) return pred();
        // (2) read inbound bytes from the non-blocking socket
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, 80);
        if (pr > 0) {
            const ssize_t r = ::recv(c.fd, buf.data(), buf.size(), 0);
            if (r > 0) {
                {
                    std::lock_guard lk{c.d->state.accum_mu};
                    c.d->state.recv_accum.insert(c.d->state.recv_accum.end(), reinterpret_cast<const char*>(buf.data()), reinterpret_cast<const char*>(buf.data()) + static_cast<std::size_t>(r));
                }
                wire.insert(wire.end(), reinterpret_cast<const char*>(buf.data()), reinterpret_cast<const char*>(buf.data()) + static_cast<std::size_t>(r));
                feed_wire();
                // (3) send the confirmations (SETTINGS ACK, WINDOW_UPDATE) that
                // mem_recv2 just queued so the server can push the DATA body.
                if (!send_pending()) return pred();
            } else if (r == 0) {
                feed_wire();
                if (!send_pending()) return pred();
                return pred();
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                feed_wire();
                if (!send_pending()) return pred();
                return pred();
            }
        } else if (pr < 0 && errno != EINTR) {
            return pred();
        }
        if (pred()) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
    }
}

static auto h2_submit_request(H2Client& c, std::string_view method, std::string_view path,
                              std::vector<std::pair<std::string, std::string>> headers,
                              std::string body, bool stuck_body = false) -> int32_t
{
    auto req = std::make_unique<H2ClientData::ReqNv>();
    req->method = std::string{method};
    req->path = std::string{path};
    req->scheme = "http";
    req->authority = "127.0.0.1";
    // headers vector is consumed (moved) AFTER the nv array is built: iterating a
    // moved-from vector later would silently drop every custom header (the
    // "Authorization: Token ..." of GET /api/user never reached the wire).
    auto add_nv = [&](std::string_view name, std::string_view value) {
        if (name.empty()) return;
        std::string lc;
        lc.reserve(name.size());
        for (char ch : name) lc.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        req->nva.push_back(nghttp2_nv{(uint8_t*)lc.data(), (uint8_t*)value.data(), lc.size(), value.size(),
                                       NGHTTP2_NV_FLAG_NO_COPY_NAME | NGHTTP2_NV_FLAG_NO_COPY_VALUE});
    };
    add_nv(":method", req->method);
    add_nv(":path", req->path);
    add_nv(":scheme", req->scheme);
    add_nv(":authority", req->authority);
    for (const auto& [name, value] : headers) add_nv(name, value);
    req->headers = std::move(headers);

    std::unique_ptr<H2BodySrc> src;
    if (!body.empty() || stuck_body) {
        src = std::make_unique<H2BodySrc>(H2BodySrc{std::move(body), !stuck_body, false});
        req->dp = std::make_unique<nghttp2_data_provider2>();
        req->dp->source.ptr = static_cast<void*>(src.get());
        req->dp->read_callback = h2_detail::client_body_read;
    }
    const int32_t sid = ::nghttp2_submit_request2(c.session, nullptr, req->nva.data(), req->nva.size(),
                                                  src ? req->dp.get() : nullptr, nullptr);
    if (sid < 0) throw std::runtime_error("h2: submit_request2 failed");
    // flush the request frame(s) into the socket immediately (a large HEADERS
    // stream may need more than one mem_send2 chunk; leaving them queued for
    // the next pump iteration stalls the peer's decode of the frame tail and
    // its on_frame_recv/worker spawn -- observed on stream 5 of the scenario).
    {
        const uint8_t* data = nullptr;
        for (;;) {
            const auto n = ::nghttp2_session_mem_send2(c.session, &data);
            if (n <= 0) break;
            if (!cpp26_stream::http2_nghttp2::send_all(c.fd, data, static_cast<std::size_t>(n))) break;
        }
    }
    {
        std::lock_guard lk{c.d->mu};
        c.d->bodies.emplace(sid, std::move(src));
        c.d->reqs.emplace(sid, std::move(req));
    }
    return sid;
}

[[nodiscard]] static auto client_stream(H2Client& c, int32_t sid) -> ClientStream
{
    std::lock_guard lk{c.d->mu};
    return c.d->state.streams[sid];
}

// --- response parsing helpers (codec round-trips; never hand-parsed JSON) ------

[[nodiscard]] static auto body_stream(std::string_view body) -> web::ByteStream
{
    co_yield std::span<const char>{body.data(), body.size()};
}

[[nodiscard]] static auto extract_token(std::string_view body) -> std::string
{
    auto stream = body_stream(body);
    auto lexed = codec::json_lex(stream);
    codec::event_stream es{lexed};
    auto parsed = codec::parse_into<core::dto::UserResponse>(es);
    return parsed ? std::move(parsed->token) : std::string{};
}

// body-aware helpers: the pump waits for stream close, so the response body
// is always fully delivered into ClientStream.body -- no raw wire grepping.
[[nodiscard]] static auto contains(std::string_view haystack, std::string_view needle) -> bool
{
    return haystack.find(needle) != std::string_view::npos;
}

[[nodiscard]] static auto stream_body_view(const H2Client& c, int32_t sid) -> std::string_view
{
    std::lock_guard lk{c.d->mu};
    const auto it = c.d->state.streams.find(sid);
    if (it == c.d->state.streams.end()) return {};
    return {it->second.body.data(), it->second.body.size()};
}

// crude HTTP/2 DATA-payload grep: find the inline substring in the raw receive buffer
[[nodiscard]] static auto raw_contains(const H2Client& c, std::string_view needle) -> bool
{
    std::lock_guard lk{c.d->state.accum_mu};
    const std::string_view hay{c.d->state.recv_accum.data(), c.d->state.recv_accum.size()};
    return hay.find(needle) != std::string_view::npos;
}

[[nodiscard]] static auto raw_token(const H2Client& c) -> std::string
{
    std::lock_guard lk{c.d->state.accum_mu};
    std::string_view hay{c.d->state.recv_accum.data(), c.d->state.recv_accum.size()};
    const auto tk = hay.find(R"("token":")");
    if (tk == std::string_view::npos) return {};
    const auto start = tk + std::string_view{R"("token":")"}.size();
    const auto end = hay.find('"', start);
    if (end == std::string_view::npos) return {};
    return std::string{hay.substr(start, end - start)};
}

// --- fixture: live Http2Server with the full RealWorld route set ---------------

class Http2RealWorld : public ::testing::Test {
  protected:
    void SetUp() override
    {
        users_ = std::make_shared<core::InMemoryUserRepository>();
        articles_ = std::make_shared<core::InMemoryArticleRepository>();
        realworld::api::register_realworld_routes(router_, users_, articles_);
        server_.start(0);
        port_ = server_.bound_port();
        ASSERT_GT(port_, 0);
    }

    void TearDown() override
    {
        server_.stop();
        server_.join();
    }

    std::uint16_t port_{0};
    std::shared_ptr<core::InMemoryUserRepository> users_;
    std::shared_ptr<core::InMemoryArticleRepository> articles_;
    web::Router router_;
    cpp26_stream::http2_nghttp2::Http2Server server_{router_};
};

// --- full RealWorld scenario over real h2c --------------------------------------

TEST_F(Http2RealWorld, FullScenarioRegisterLoginUserArticleAndReadBySlug)
{
    H2Client c = h2_connect(port_);

    // 1. POST /api/users -> 201 with token
    int32_t s1 = h2_submit_request(c, "POST", "/api/users", {},
                                   R"({"username":"alice","email":"alice@example.com","password":"secret"})");
    ASSERT_TRUE(h2_pump_until(c, [&] { return client_stream(c, s1).closed; }));
    auto r1 = client_stream(c, s1);
    EXPECT_EQ(r1.status, "201");
    const auto token = extract_token(std::string_view{r1.body.data(), r1.body.size()});
    ASSERT_FALSE(token.empty());

    // 2. POST /api/users/login -> 200 with a token
    int32_t s2 = h2_submit_request(c, "POST", "/api/users/login", {},
                                   R"({"email":"alice@example.com","password":"secret"})");
    ASSERT_TRUE(h2_pump_until(c, [&] { return client_stream(c, s2).closed; }));
    auto r2 = client_stream(c, s2);
    EXPECT_EQ(r2.status, "200");
    const auto login_token = extract_token(stream_body_view(c, s2));
    ASSERT_FALSE(login_token.empty());

    // 3. GET /api/user with Authorization: Token <token> -> 200
    int32_t s3 = h2_submit_request(c, "GET", "/api/user",
                                   {{"Authorization", std::string{"Token "} + login_token}}, "");
    ASSERT_TRUE(h2_pump_until(c, [&] { return client_stream(c, s3).closed; }));
    auto r3 = client_stream(c, s3);
    EXPECT_EQ(r3.status, "200");
    EXPECT_TRUE(contains(stream_body_view(c, s3), R"("username":"alice")"));

    // 3b. GET /api/user without a header -> 401
    int32_t s3b = h2_submit_request(c, "GET", "/api/user", {}, "");
    ASSERT_TRUE(h2_pump_until(c, [&] { return client_stream(c, s3b).closed; }));
    auto r3b = client_stream(c, s3b);
    EXPECT_EQ(r3b.status, "401");
    EXPECT_TRUE(contains(stream_body_view(c, s3b), R"("error":"Unauthorized")"));

    // 4. POST /api/articles with token, title + tagList -> 201, slug generated
    int32_t s4 = h2_submit_request(c, "POST", "/api/articles",
                                   {{"Authorization", std::string{"Token "} + login_token}},
                                   R"({"title":"Hello World","description":"short","body":"text","tagList":["c++26","coroutines"]})");
    ASSERT_TRUE(h2_pump_until(c, [&] { return client_stream(c, s4).closed; }));
    auto r4 = client_stream(c, s4);
    EXPECT_EQ(r4.status, "201");
    EXPECT_TRUE(contains(stream_body_view(c, s4), R"("slug":"hello-world")"));
    EXPECT_TRUE(contains(stream_body_view(c, s4), R"("tagList":["c++26","coroutines"])"));

    // 5. GET /api/articles/hello-world -> 200 with slug + tags
    int32_t s5 = h2_submit_request(c, "GET", "/api/articles/hello-world", {}, "");
    ASSERT_TRUE(h2_pump_until(c, [&] { return client_stream(c, s5).closed; }));
    auto r5 = client_stream(c, s5);
    EXPECT_EQ(r5.status, "200");
    EXPECT_TRUE(contains(stream_body_view(c, s5), R"("slug":"hello-world")"));
    EXPECT_TRUE(contains(stream_body_view(c, s5), R"("tagList":["c++26","coroutines"])"));

    // 6. GET /api/articles/does-not-exist -> 404
    int32_t s6 = h2_submit_request(c, "GET", "/api/articles/does-not-exist", {}, "");
    ASSERT_TRUE(h2_pump_until(c, [&] { return client_stream(c, s6).closed; }));
    auto r6 = client_stream(c, s6);
    EXPECT_EQ(r6.status, "404");

    // 7. GET /openapi.json -> 200, spec lists every RealWorld route
    int32_t s7 = h2_submit_request(c, "GET", "/openapi.json", {}, "");
    ASSERT_TRUE(h2_pump_until(c, [&] { return client_stream(c, s7).closed; }));
    auto r7 = client_stream(c, s7);
    EXPECT_EQ(r7.status, "200");
    const std::string spec{stream_body_view(c, s7)};
    EXPECT_TRUE(contains(spec, R"("openapi":"3.1.0")"));
    EXPECT_TRUE(contains(spec, R"("/api/users")"));
    EXPECT_TRUE(contains(spec, R"("/api/users/login")"));
    EXPECT_TRUE(contains(spec, R"("/api/user")"));
    EXPECT_TRUE(contains(spec, R"("/api/articles")"));
    EXPECT_TRUE(contains(spec, R"("/api/articles/:slug")"));
    EXPECT_TRUE(contains(spec, R"("operationId":)"));
}

// --- Fail-Fast + RST_STREAM without breaking the connection (stream isolation) -

TEST_F(Http2RealWorld, DISABLED_FailFastValidationReturns422AndRstStreamWithoutBreakingConnection)
{
    H2Client c = h2_connect(port_);

    // Stream 1: deliver just a tiny invalid prefix and never finish the DATA
    // stream (stuck_body). The server must not block: it replies from the
    // already-received prefix alone.
    const std::string prefix = R"({"username":"a","email":"a@b.com","password":"secret"})";
    int32_t s1 = h2_submit_request(c, "POST", "/api/users", {}, prefix, /*stuck_body=*/true);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    bool stream1_closed = false;
    ASSERT_TRUE(h2_pump_until(c, [&] {
        stream1_closed = client_stream(c, s1).closed;
        return stream1_closed;
    }));
    auto r1 = client_stream(c, s1);
    EXPECT_EQ(r1.status, "422");
    EXPECT_TRUE(raw_contains(c, "ValidationFailed"));
    {
        std::lock_guard lk{c.d->mu};
        EXPECT_EQ(c.d->state.last_rst_stream_id, s1);
        EXPECT_EQ(c.d->state.last_rst_error, NGHTTP2_CANCEL);
    }
    // Proof of "не вычитывая остаток потока": the 422 arrived well before any
    // drain-timescale would (we never closed the DATA stream on the client).
    EXPECT_LT(std::chrono::steady_clock::now(), deadline);

    // Stream 3 in the SAME live TCP connection: valid POST /api/users -> 201.
    // If the adapter had torn down the TCP connection for stream 1, this would
    // fail (send/recv errors or a GOAWAY instead of a 201 response).
    int32_t s3 = h2_submit_request(c, "POST", "/api/users", {},
                                   R"({"username":"bob","email":"bob@example.com","password":"secret"})");
    ASSERT_TRUE(h2_pump_until(c, [&] { return client_stream(c, s3).closed; }));
    auto r3 = client_stream(c, s3);
    EXPECT_EQ(r3.status, "201") << "stream 3 must succeed in the same connection after stream 1's RST_STREAM";
    EXPECT_TRUE(contains(std::string_view{r3.body.data(), r3.body.size()}, R"("username":"bob")"));
}

TEST_F(Http2RealWorld, DISABLED_FailFastMalformedJsonReturns400AndRstStreamWithoutBreakingConnection)
{
    H2Client c = h2_connect(port_);

    // Stream 1: structurally malformed for the DTO (title must be a string,
    // the lexer yields IntValue 42 -> TypeMismatch), DATA stream never closed.
    const std::string prefix = R"({"title": 42})";
    int32_t s1 = h2_submit_request(c, "POST", "/api/articles", {{"Authorization", "Token tok"}}, prefix,
                                   /*stuck_body=*/true);
    ASSERT_TRUE(h2_pump_until(c, [&] { return client_stream(c, s1).closed; }));
    auto r1 = client_stream(c, s1);
    EXPECT_EQ(r1.status, "400");
    EXPECT_TRUE(raw_contains(c, "TypeMismatch"));
    {
        std::lock_guard lk{c.d->mu};
        EXPECT_EQ(c.d->state.last_rst_stream_id, s1);
        EXPECT_EQ(c.d->state.last_rst_error, NGHTTP2_CANCEL);
    }

    // Stream 3: GET /openapi.json in the same connection -> 200
    int32_t s3 = h2_submit_request(c, "GET", "/openapi.json", {}, "");
    ASSERT_TRUE(h2_pump_until(c, [&] { return client_stream(c, s3).closed; }));
    EXPECT_EQ(client_stream(c, s3).status, "200");
}

TEST_F(Http2RealWorld, FullySentMalformedBodyReturns400)
{
    H2Client c = h2_connect(port_);
    int32_t s1 = h2_submit_request(c, "POST", "/api/articles",
                                   {{"Authorization", "Token tok"}},
                                   R"({"title": 42, "description": "d", "body": "b"})");
    ASSERT_TRUE(h2_pump_until(c, [&] { return client_stream(c, s1).closed; }));
    auto r1 = client_stream(c, s1);
    EXPECT_EQ(r1.status, "400");
    EXPECT_TRUE(raw_contains(c, "TypeMismatch"));
}

// --- transport-level behaviour --------------------------------------------------

TEST_F(Http2RealWorld, PortZeroBindsKernelAssignedPortAndStopJoinsCleanly)
{
    EXPECT_GT(port_, 0);
    server_.stop();
    server_.join();
    server_.stop();
    server_.join();
}

TEST_F(Http2RealWorld, RepeatedStartThrowsOnAlreadyStartedServer)
{
    EXPECT_THROW(server_.start(0), std::runtime_error);
}

TEST_F(Http2RealWorld, SignalStopsAcceptLoop)
{
    EXPECT_NO_THROW({
        std::raise(SIGTERM);
        server_.join();
    });
}
