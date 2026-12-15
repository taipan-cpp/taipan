// SPDX-License-Identifier: MIT
// libs/transports/http1/tests/test_http1_transport.cpp — Wave 3 integration
// tests for the HTTP/1.1 transport adapter.
//
// A live Http1Server runs on a kernel-assigned port (port 0) in the fixture's
// background accept thread with the FULL RealWorld route set registered. The
// tests drive it end-to-end over real TCP sockets (raw sys/socket.h — the
// transport layer itself, so this is the one place these headers belong),
// then assert router-level behaviour through the wire: full RealWorld
// scenario (register -> login -> current user -> create article with tagList
// -> read by slug -> /openapi.json), Fail-Fast early abort on a large
// announced body (422/400 + Connection: close without draining the rest) and
// signal/stop() teardown.

#include "cpp26_stream/http1/server.hpp"

#include "cpp26_stream/codec/generator.hpp"
#include "cpp26_stream/codec/json_lexer.hpp"
#include "cpp26_stream/codec/parse_into.hpp"
#include "cpp26_stream/web/ports.hpp"

#include "realworld/api/routes.hpp"
#include "realworld/core/dto.hpp"
#include "realworld/core/in_memory.hpp"

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gtest/gtest.h>

namespace web = cpp26_stream::web;
namespace core = realworld::core;
namespace codec = cpp26_stream::codec;

// --- socket helpers (raw POSIX; this TU is the transport test layer) ---------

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

  private:
    int fd_{-1};
};

static auto dial(std::uint16_t port) -> Socket
{
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) throw std::runtime_error("dial: socket() failed");
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        throw std::runtime_error("dial: connect() failed");
    }
    return Socket{fd};
}

static void send_bytes(int fd, std::string_view data) noexcept
{
    while (!data.empty()) {
        const ssize_t r = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            return;
        }
        data.remove_prefix(static_cast<std::size_t>(r));
    }
}

// Reads until EOF (server closes after each response) or the safety timeout
// (a hung server must never stall ctest: SO_RCVTIMEO turns a blocked test into
// a short, empty-response failure instead of a hang).
[[nodiscard]] static auto recv_until_eof(int fd, std::chrono::milliseconds timeout) -> std::string
{
    struct timeval tv {};
    tv.tv_sec = static_cast<time_t>(timeout.count() / 1000);
    tv.tv_usec = static_cast<suseconds_t>((timeout.count() % 1000) * 1000);
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string out;
    char buf[4096];
    for (;;) {
        const ssize_t r = ::recv(fd, buf, sizeof(buf), 0);
        if (r < 0) break;   // timeout or error: end of observed data
        if (r == 0) break;  // EOF: the server closed its side
        out.append(buf, static_cast<std::size_t>(r));
    }
    return out;
}

// Builds a minimal HTTP/1.1 request (adds Content-Length unless supplied),
// sends it and collects the full response (server closes after replying).
[[nodiscard]] static auto http_request(std::uint16_t port, std::string_view method, std::string_view path,
                                       std::vector<std::pair<std::string, std::string>> headers,
                                       std::string_view body,
                                       std::chrono::milliseconds timeout = std::chrono::seconds(3)) -> std::string
{
    Socket s = dial(port);
    std::string req;
    req.reserve(512 + body.size());
    req.append(method).append(" ").append(path).append(" HTTP/1.1\r\n");
    req.append("Host: 127.0.0.1\r\n");
    bool has_content_length = false;
    for (const auto& [key, value] : headers) {
        if (key == "Content-Length") has_content_length = true;
        req.append(key).append(": ").append(value).append("\r\n");
    }
    if (!has_content_length && !body.empty()) {
        req.append("Content-Length: ").append(std::to_string(body.size())).append("\r\n");
    }
    req.append("\r\n").append(body);
    send_bytes(s.fd(), req);
    return recv_until_eof(s.fd(), timeout);   // Socket dtor closes after the read
}

// Sends a request whose announced body is intentionally left incomplete, then
// reads the response. This is how the Fail-Fast path is proven: the server
// must answer from the already-received prefix and must NOT block trying to
// drain the announced remainder.
[[nodiscard]] static auto send_prefix_and_read_response(std::uint16_t port, std::string_view request_line_and_headers,
                                                        std::string_view body_prefix,
                                                        std::chrono::milliseconds timeout = std::chrono::seconds(3))
    -> std::string
{
    Socket s = dial(port);
    send_bytes(s.fd(), request_line_and_headers);
    send_bytes(s.fd(), body_prefix);
    return recv_until_eof(s.fd(), timeout);   // Socket dtor closes after the read
}

// --- response parsing (test-side; codec parses JSON, never by hand) -----------

[[nodiscard]] static auto status_code_of(std::string_view response) -> int
{
    const auto first = response.find(' ');
    if (first == std::string_view::npos) return 0;
    const auto second = response.find(' ', first + 1);
    if (second == std::string_view::npos) return 0;
    return std::stoi(std::string{response.substr(first + 1, second - first - 1)});
}

[[nodiscard]] static auto body_of(std::string_view response) -> std::string_view
{
    const auto pos = response.find("\r\n\r\n");
    return pos == std::string_view::npos ? response : response.substr(pos + 4);
}

[[nodiscard]] static auto header_value_of(std::string_view response, std::string_view name) -> std::string
{
    const auto head_end = response.find("\r\n\r\n");
    std::string_view head = head_end == std::string_view::npos ? response : response.substr(0, head_end);
    auto lower = [](char c) noexcept -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
    };
    for (std::size_t line_start = 0; line_start < head.size(); ) {
        auto line_end = head.find("\r\n", line_start);
        if (line_end == std::string_view::npos) line_end = head.size();
        std::string_view line = head.substr(line_start, line_end - line_start);
        auto colon = line.find(':');
        if (colon != std::string_view::npos) {
            bool match = colon == name.size();
            if (match) {
                for (std::size_t i = 0; i < colon; ++i)
                    if (lower(line[i]) != lower(name[i])) { match = false; break; }
            }
            if (match) {
                std::string_view value = line.substr(colon + 1);
                value.remove_prefix(std::min(value.find_first_not_of(" \t"), value.size()));
                auto last = value.find_last_not_of(" \t");
                if (last != std::string_view::npos) value = value.substr(0, last + 1);
                return std::string{value};
            }
        }
        if (line_end + 2 > head.size()) break;
        line_start = line_end + 2;
    }
    return {};
}

[[nodiscard]] static auto contains(std::string_view haystack, std::string_view needle) -> bool
{
    return haystack.find(needle) != std::string_view::npos;
}

// codec round-trip to pull the token out of a JSON response body (the test
// never parses JSON by hand — INTENTS.md §2.4).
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

// --- fixture: live Http1Server with the full RealWorld route set --------------

class Http1RealWorld : public ::testing::Test {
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
    cpp26_stream::http1::Http1Server server_{router_};
};

// --- full RealWorld scenario over real TCP ------------------------------------

TEST_F(Http1RealWorld, FullScenarioRegisterLoginUserArticleAndReadBySlug)
{
    // 1. POST /api/users -> 201 with token
    auto resp = http_request(port_, "POST", "/api/users", {},
                             R"({"username":"alice","email":"alice@example.com","password":"secret"})");
    EXPECT_EQ(status_code_of(resp), 201);
    const auto token = extract_token(body_of(resp));
    ASSERT_FALSE(token.empty());

    // 2. POST /api/users/login -> 200 with a token
    resp = http_request(port_, "POST", "/api/users/login", {},
                        R"({"email":"alice@example.com","password":"secret"})");
    EXPECT_EQ(status_code_of(resp), 200);
    const auto login_token = extract_token(body_of(resp));
    ASSERT_FALSE(login_token.empty());

    // 3. GET /api/user with Authorization: Token <token> -> 200
    resp = http_request(port_, "GET", "/api/user", {{"Authorization", std::string{"Token "} + login_token}}, "");
    EXPECT_EQ(status_code_of(resp), 200);
    EXPECT_TRUE(contains(body_of(resp), R"("username":"alice")"));

    // 3b. GET /api/user without a header -> 401
    resp = http_request(port_, "GET", "/api/user", {}, "");
    EXPECT_EQ(status_code_of(resp), 401);
    EXPECT_TRUE(contains(body_of(resp), R"("error":"Unauthorized")"));

    // 4. POST /api/articles with token, title + tagList -> 201, slug generated
    resp = http_request(port_, "POST", "/api/articles", {{"Authorization", std::string{"Token "} + login_token}},
                        R"({"title":"Hello World","description":"short","body":"text","tagList":["c++26","coroutines"]})");
    EXPECT_EQ(status_code_of(resp), 201);
    EXPECT_TRUE(contains(body_of(resp), R"("slug":"hello-world")"));
    EXPECT_TRUE(contains(body_of(resp), R"("tagList":["c++26","coroutines"])"));

    // 5. GET /api/articles/hello-world -> 200 with slug + tags
    resp = http_request(port_, "GET", "/api/articles/hello-world", {}, "");
    EXPECT_EQ(status_code_of(resp), 200);
    EXPECT_TRUE(contains(body_of(resp), R"("slug":"hello-world")"));
    EXPECT_TRUE(contains(body_of(resp), R"("tagList":["c++26","coroutines"])"));

    // 6. GET /api/articles/does-not-exist -> 404
    resp = http_request(port_, "GET", "/api/articles/does-not-exist", {}, "");
    EXPECT_EQ(status_code_of(resp), 404);

    // 7. GET /openapi.json -> 200, spec lists every RealWorld route
    resp = http_request(port_, "GET", "/openapi.json", {}, "");
    EXPECT_EQ(status_code_of(resp), 200);
    EXPECT_EQ(header_value_of(resp, "Content-Type"), "application/json");
    const auto spec = body_of(resp);
    EXPECT_TRUE(contains(spec, R"("openapi":"3.1.0")"));
    EXPECT_TRUE(contains(spec, R"("/api/users")"));
    EXPECT_TRUE(contains(spec, R"("/api/users/login")"));
    EXPECT_TRUE(contains(spec, R"("/api/user")"));
    EXPECT_TRUE(contains(spec, R"("/api/articles")"));
    EXPECT_TRUE(contains(spec, R"("/api/articles/:slug")"));
    EXPECT_TRUE(contains(spec, R"("operationId":)"));
}

// --- Fail-Fast early abort: large announced body, tiny prefix sent ------------
// The announced Content-Length is 5,000,000 but only a ~70-byte JSON prefix
// is ever sent. The Fail-Fast annotation (username min_length{3}) rejects on
// the first chunk: the adapter fires AbortSignal, sends 422 with
// Connection: close and closes — it must NOT block draining the remainder.

TEST_F(Http1RealWorld, FailFastValidationReturns422WithoutDrainingAnnouncedBody)
{
    const std::string prefix = R"({"username":"a","email":"a@b.com","password":"secret"})";
    const std::string head = "POST /api/users HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 5000000\r\n\r\n";

    const auto t0 = std::chrono::steady_clock::now();
    const auto resp = send_prefix_and_read_response(port_, head, prefix);
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    EXPECT_EQ(status_code_of(resp), 422);
    EXPECT_TRUE(contains(body_of(resp), "ValidationFailed"));
    EXPECT_TRUE(contains(resp, "Connection: close"));
    // Proof of "не вычитывая остаток потока": the reply arrived in well under
    // the time any 5MB drain over loopback would take.
    EXPECT_LT(elapsed, std::chrono::milliseconds(1500));
}

TEST_F(Http1RealWorld, FailFastMalformedJsonReturns400WithoutDrainingAnnouncedBody)
{
    // A prefix that is *structurally* malformed for the DTO (title must be a
    // string, the lexer yields IntValue 42 -> TypeMismatch) with a 5MB
    // announced body: the adapter must answer 400 from the prefix alone.
    const std::string prefix = R"({"title": 42)";
    const std::string head = "POST /api/articles HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 5000000\r\n\r\n";

    const auto t0 = std::chrono::steady_clock::now();
    const auto resp = send_prefix_and_read_response(port_, head, prefix);
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    EXPECT_EQ(status_code_of(resp), 400);
    EXPECT_TRUE(contains(body_of(resp), "TypeMismatch"));
    EXPECT_TRUE(contains(resp, "Connection: close"));
    EXPECT_LT(elapsed, std::chrono::milliseconds(1500));
}

// A fully-sent malformed body also yields 400 (small body, whole thing read).
TEST_F(Http1RealWorld, FullySentMalformedBodyReturns400)
{
    // Well-formed JSON shape for the lexer, wrong *type* for the DTO member
    // (title is a string): the codec fails with TypeMismatch -> 400.
    const auto resp = http_request(port_, "POST", "/api/articles",
                                   {{"Authorization", "Token tok"}}, R"({"title": 42, "description": "d", "body": "b"})");
    EXPECT_EQ(status_code_of(resp), 400);
    EXPECT_TRUE(contains(body_of(resp), "TypeMismatch"));
}

// --- transport-level behaviour -------------------------------------------------

TEST_F(Http1RealWorld, MalformedRequestLineYields400AndClose)
{
    Socket s = dial(port_);
    send_bytes(s.fd(), "GARBAGE\r\n\r\n");
    const auto resp = recv_until_eof(s.fd(), std::chrono::seconds(3));
    EXPECT_EQ(status_code_of(resp), 400);
    EXPECT_TRUE(contains(resp, "Connection: close"));
}

TEST_F(Http1RealWorld, PortZeroBindsKernelAssignedPortAndStopJoinsCleanly)
{
    // SetUp already did start(0) -> bound_port() > 0. stop()/join() are
    // idempotent (TearDown runs the same calls).
    EXPECT_GT(port_, 0);
    server_.stop();
    server_.join();
    server_.stop();
    server_.join();
}

TEST_F(Http1RealWorld, RepeatedStartThrowsOnAlreadyStartedServer)
{
    EXPECT_THROW(server_.start(0), std::runtime_error);
}

TEST_F(Http1RealWorld, SignalStopsAcceptLoop)
{
    // The fixture server was started in SetUp; SIGTERM flips its stop flag,
    // the accept loop wakes (SO_RCVTIMEO) and join() returns promptly.
    EXPECT_NO_THROW({
        std::raise(SIGTERM);
        server_.join();
    });
}
