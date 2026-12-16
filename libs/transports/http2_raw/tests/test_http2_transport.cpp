// SPDX-License-Identifier: MIT
// libs/transports/http2_raw/tests/test_http2_transport.cpp — Wave 5.2 acceptance.
//
// Live Http2Server (taipan::http2) on a kernel-assigned port, driven by a raw
// h2c client built only from this module's public frame/hpack building blocks —
// no libnghttp2 anywhere. Coverage mirrors the former Wave-4 suite:
//   - full RealWorld scenario over h2c (register -> login -> current user ->
//     create article (tagList) -> read by slug -> /openapi.json);
//   - stream isolation: Fail-Fast 422/400 on a stuck DATA prefix (END_STREAM
//     never arrives) → HEADERS + DATA reply + RST_STREAM(CANCEL=0x8) for the
//     offending stream id, and the next stream succeeds in the SAME TCP conn;
//   - fully-sent malformed body -> 400;
//   - port 0 binding + stop/join + repeated start + SIGTERM.

#include "taipan/http2/frame.hpp"
#include "taipan/http2/hpack.hpp"
#include "taipan/http2/server.hpp"

#include "taipan/codec/generator.hpp"
#include "taipan/codec/json_lexer.hpp"
#include "taipan/codec/parse_into.hpp"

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

namespace core = taipan::core;
namespace codec = taipan::codec;
using namespace taipan::http2;
using namespace std::chrono_literals;

// --- raw h2c client (no nghttp2: frames from taipan::http2 public builders) ----

class RawH2Client {
  public:
    struct Stream {
        std::string status;
        std::vector<char> body;
        bool closed = false;
        std::uint32_t rst_err = 0;
        bool got_end = false;
    };

    RawH2Client() = default;
    ~RawH2Client() { if (fd_ >= 0) ::close(fd_); }
    RawH2Client(const RawH2Client&) = delete;
    RawH2Client& operator=(const RawH2Client&) = delete;
    RawH2Client(RawH2Client&& other) noexcept : fd_{std::exchange(other.fd_, -1)} {}

    [[nodiscard]] auto next_stream_id() noexcept -> int32_t
    {
        return next_sid_.fetch_add(2, std::memory_order_relaxed);
    }

    void queue(std::string frame) noexcept { send_q_.append(std::move(frame)); }

    [[nodiscard]] auto stream(int32_t sid) const -> Stream
    {
        std::lock_guard lk{mu_};
        auto it = streams_.find(sid);
        return it != streams_.end() ? it->second : Stream{};
    }
    [[nodiscard]] auto last_rst() const -> std::pair<int32_t, std::uint32_t>
    {
        std::lock_guard lk{mu_};
        return {last_rst_id_, last_rst_err_};
    }
    [[nodiscard]] auto recv_accum() const -> std::string
    {
        std::lock_guard lk{mu_};
        return recv_accum_;
    }
    [[nodiscard]] auto settings_seen() const noexcept -> bool { return got_settings_; }
    [[nodiscard]] auto fd() const noexcept -> int { return fd_; }
    void release() noexcept { fd_ = -1; }

  private:
    friend auto h2_connect(std::uint16_t) -> RawH2Client;
    friend auto h2_pump_until(RawH2Client&, std::function<bool()>, std::chrono::milliseconds) -> bool;
    int fd_{-1};
    std::atomic<int32_t> next_sid_{1};
    std::string send_q_;
    std::string recv_buf_;
    std::string recv_accum_;
    std::map<int32_t, Stream> streams_;
    mutable std::mutex mu_;
    bool got_settings_{false};
    int32_t last_rst_id_{0};
    std::uint32_t last_rst_err_{0};
    bool got_goaway_{false};

    void feed(std::string_view bytes)
    {
        std::lock_guard lk{mu_};
        recv_accum_.append(bytes);
        recv_buf_.append(bytes);
        drain();
    }

    void drain()
    {
        auto& buf = recv_buf_;
        for (;;) {
            if (buf.size() < kFrameHeaderSize) break;
            auto hdr_or = FrameHeader::parse(std::span<const std::byte>{
                reinterpret_cast<const std::byte*>(buf.data()), buf.size()});
            if (!hdr_or) break;
            if (buf.size() < kFrameHeaderSize + hdr_or->length) break;
            const std::string payload = buf.substr(kFrameHeaderSize, hdr_or->length);
            const auto& hdr = *hdr_or;
            buf.erase(0, kFrameHeaderSize + hdr.length);

            switch (hdr.type) {
            case FrameType::Settings:
                if (!hdr.ack()) queue(settings_ack_frame());
                got_settings_ = true;
                break;
            case FrameType::Headers: {
                HpackDecoder dec;
                auto fields = dec.decode(std::span<const std::byte>{
                    reinterpret_cast<const std::byte*>(payload.data()), payload.size()});
                if (fields) {
                    for (const auto& f : *fields)
                        if (f.name == ":status") streams_[hdr.stream_id].status = f.value;
                }
                if (hdr.end_stream()) { streams_[hdr.stream_id].closed = true; streams_[hdr.stream_id].got_end = true; }
                break;
            }
            case FrameType::Data: {
                auto& s = streams_[hdr.stream_id];
                s.body.insert(s.body.end(), payload.begin(), payload.end());
                if (hdr.end_stream()) { s.closed = true; s.got_end = true; }
                break;
            }
            case FrameType::RstStream:
                last_rst_id_ = static_cast<int32_t>(hdr.stream_id);
                if (payload.size() >= 4)
                    last_rst_err_ =
                        (static_cast<std::uint8_t>(payload[0]) << 24) | (static_cast<std::uint8_t>(payload[1]) << 16) |
                        (static_cast<std::uint8_t>(payload[2]) << 8) | static_cast<std::uint8_t>(payload[3]);
                streams_[hdr.stream_id].closed = true;
                streams_[hdr.stream_id].rst_err = last_rst_err_;
                break;
            case FrameType::GoAway:
                got_goaway_ = true;
                break;
            default:
                break;
            }
        }
    }
};

static auto dial(std::uint16_t port) -> int
{
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) throw std::runtime_error("raw h2c dial: socket() failed");
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        throw std::runtime_error("raw h2c dial: connect() failed");
    }
    return fd;
}

static void send_all(int fd, std::string_view data)
{
    while (!data.empty()) {
        const auto r = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            return;
        }
        data.remove_prefix(static_cast<std::size_t>(r));
    }
}

auto h2_connect(std::uint16_t port) -> RawH2Client
{
    RawH2Client c;
    c.fd_ = dial(port);
    send_all(c.fd_, std::string{kConnectionPreface});
    c.queue(settings_frame());       // client preface SETTINGS
    struct timeval tv {};
    tv.tv_usec = 200'000;
    ::setsockopt(c.fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return c;
}

auto h2_pump_until(RawH2Client& c, std::function<bool()> pred,
                          std::chrono::milliseconds timeout = 4s) -> bool
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    struct pollfd pfd {};
    pfd.fd = c.fd_;
    std::array<char, 65536> buf{};
    for (;;) {
        if (!c.send_q_.empty()) {
            std::string wire = std::move(c.send_q_);
            c.send_q_.clear();
            send_all(c.fd_, wire);
        }
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, 20);
        if (pr > 0) {
            const auto r = ::recv(c.fd_, buf.data(), buf.size(), 0);
            if (r > 0) c.feed(std::string_view{buf.data(), static_cast<std::size_t>(r)});
            else if (r == 0) { if (pred()) return true; }
        }
        if (!c.send_q_.empty()) {
            std::string wire = std::move(c.send_q_);
            c.send_q_.clear();
            send_all(c.fd_, wire);
        }
        if (pred()) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
    }
}

[[nodiscard]] static auto h2_submit_request(RawH2Client& c, std::string_view method, std::string_view path,
                                            std::vector<std::pair<std::string, std::string>> headers,
                                            std::string body, bool stuck_body = false) -> int32_t
{
    const int32_t sid = c.next_stream_id();
    HpackEncoder enc;
    const std::string hpack_block =
        enc.encode_request_headers(method, path, "127.0.0.1", std::span<const std::pair<std::string, std::string>>{headers});
    const std::uint8_t flags = kFlagEndHeaders | (body.empty() && !stuck_body ? kFlagEndStream : std::uint8_t{0});
    c.queue(frame_bytes(FrameType::Headers, flags, static_cast<std::uint32_t>(sid),
                        std::span<const std::byte>{reinterpret_cast<const std::byte*>(hpack_block.data()), hpack_block.size()}));
    if (!body.empty() || stuck_body) {
        c.queue(frame_bytes(FrameType::Data, stuck_body ? std::uint8_t{0} : kFlagEndStream, static_cast<std::uint32_t>(sid),
                            std::span<const std::byte>{reinterpret_cast<const std::byte*>(body.data()), body.size()}));
    }
    return sid;
}

[[nodiscard]] static auto body_stream(std::string_view body) -> core::ByteStream
{
    co_yield std::span<const char>{body.data(), body.size()};
}

[[nodiscard]] static auto extract_token(std::string_view body) -> std::string
{
    auto stream = body_stream(body);
    auto lexed = codec::json_lex(stream);
    codec::event_stream es{lexed};
    auto parsed = codec::parse_into<realworld::core::dto::UserResponse>(es);
    return parsed ? std::move(parsed->token) : std::string{};
}

[[nodiscard]] static auto contains(std::string_view hay, std::string_view needle) -> bool
{
    return hay.find(needle) != std::string_view::npos;
}

[[nodiscard]] static auto stream_body_view(const RawH2Client& c, int32_t sid) -> std::string
{
    auto s = c.stream(sid);
    return {s.body.data(), s.body.size()};
}

// --- fixture -------------------------------------------------------------------

class Http2RealWorld : public ::testing::Test {
  protected:
    void SetUp() override
    {
        users_ = std::make_shared<realworld::core::InMemoryUserRepository>();
        articles_ = std::make_shared<realworld::core::InMemoryArticleRepository>();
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
    std::shared_ptr<realworld::core::InMemoryUserRepository> users_;
    std::shared_ptr<realworld::core::InMemoryArticleRepository> articles_;
    core::Router router_;
    taipan::http2::Http2Server server_{router_};
};

// --- full RealWorld scenario over real h2c -------------------------------------

TEST_F(Http2RealWorld, FullScenarioRegisterLoginUserArticleAndReadBySlug)
{
    RawH2Client c = h2_connect(port_);
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.settings_seen(); }));

    int32_t s1 = h2_submit_request(c, "POST", "/api/users", {},
                                   R"({"username":"alice","email":"alice@example.com","password":"secret"})");
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.stream(s1).closed; }));
    auto r1 = c.stream(s1);
    EXPECT_EQ(r1.status, "201");
    const auto token = extract_token(stream_body_view(c, s1));
    ASSERT_FALSE(token.empty());

    int32_t s2 = h2_submit_request(c, "POST", "/api/users/login", {},
                                   R"({"email":"alice@example.com","password":"secret"})");
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.stream(s2).closed; }));
    EXPECT_EQ(c.stream(s2).status, "200");
    const auto login_token = extract_token(stream_body_view(c, s2));
    ASSERT_FALSE(login_token.empty());

    int32_t s3 = h2_submit_request(c, "GET", "/api/user",
                                   {{"Authorization", std::string{"Token "} + login_token}}, "");
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.stream(s3).closed; }));
    EXPECT_EQ(c.stream(s3).status, "200");
    EXPECT_TRUE(contains(stream_body_view(c, s3), R"("username":"alice")"));

    int32_t s3b = h2_submit_request(c, "GET", "/api/user", {}, "");
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.stream(s3b).closed; }));
    EXPECT_EQ(c.stream(s3b).status, "401");
    EXPECT_TRUE(contains(stream_body_view(c, s3b), R"("error":"Unauthorized")"));

    int32_t s4 = h2_submit_request(c, "POST", "/api/articles",
                                   {{"Authorization", std::string{"Token "} + login_token}},
                                   R"({"title":"Hello World","description":"short","body":"text","tagList":["c++26","coroutines"]})");
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.stream(s4).closed; }));
    EXPECT_EQ(c.stream(s4).status, "201");
    EXPECT_TRUE(contains(stream_body_view(c, s4), R"("slug":"hello-world")"));
    EXPECT_TRUE(contains(stream_body_view(c, s4), R"("tagList":["c++26","coroutines"])"));

    int32_t s5 = h2_submit_request(c, "GET", "/api/articles/hello-world", {}, "");
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.stream(s5).closed; }));
    EXPECT_EQ(c.stream(s5).status, "200");
    EXPECT_TRUE(contains(stream_body_view(c, s5), R"("slug":"hello-world")"));

    int32_t s6 = h2_submit_request(c, "GET", "/api/articles/does-not-exist", {}, "");
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.stream(s6).closed; }));
    EXPECT_EQ(c.stream(s6).status, "404");

    int32_t s7 = h2_submit_request(c, "GET", "/openapi.json", {}, "");
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.stream(s7).closed; }));
    EXPECT_EQ(c.stream(s7).status, "200");
    const std::string spec = std::string{stream_body_view(c, s7)};
    EXPECT_TRUE(contains(spec, R"("openapi":"3.1.0")"));
    EXPECT_TRUE(contains(spec, R"("/api/users")"));
    EXPECT_TRUE(contains(spec, R"("/api/users/login")"));
    EXPECT_TRUE(contains(spec, R"("/api/user")"));
    EXPECT_TRUE(contains(spec, R"("/api/articles")"));
    EXPECT_TRUE(contains(spec, R"("/api/articles/:slug")"));
    EXPECT_TRUE(contains(spec, R"("operationId":)"));
}

// --- Fail-Fast + RST_STREAM without breaking the connection (stream isolation) -

TEST_F(Http2RealWorld, FailFastValidationReturns422AndRstStreamWithoutBreakingConnection)
{
    RawH2Client c = h2_connect(port_);
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.settings_seen(); }));

    int32_t s1 = h2_submit_request(c, "POST", "/api/users", {},
                                   R"({"username":"a","email":"a@b.com","password":"secret"})", /*stuck_body=*/true);
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.stream(s1).closed; }));
    auto r1 = c.stream(s1);
    EXPECT_EQ(r1.status, "422");
    EXPECT_TRUE(contains(c.recv_accum(), "ValidationFailed"));
    auto [rst_id, rst_err] = c.last_rst();
    EXPECT_EQ(rst_id, s1);
    EXPECT_EQ(rst_err, kCancelErrorCode);
    EXPECT_LT(std::chrono::steady_clock::now(), deadline);

    int32_t s3 = h2_submit_request(c, "POST", "/api/users", {},
                                   R"({"username":"bob","email":"bob@example.com","password":"secret"})");
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.stream(s3).closed; }));
    auto r3 = c.stream(s3);
    EXPECT_EQ(r3.status, "201") << "stream 3 must succeed in the same connection after stream 1's RST_STREAM";
    EXPECT_TRUE(contains(stream_body_view(c, s3), R"("username":"bob")"));
}

TEST_F(Http2RealWorld, FailFastMalformedJsonReturns400AndRstStreamWithoutBreakingConnection)
{
    RawH2Client c = h2_connect(port_);
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.settings_seen(); }));

    int32_t s1 = h2_submit_request(c, "POST", "/api/articles", {{"Authorization", "Token tok"}},
                                   R"({"title": 42})", /*stuck_body=*/true);
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.stream(s1).closed; }));
    EXPECT_EQ(c.stream(s1).status, "400");
    EXPECT_TRUE(contains(c.recv_accum(), "TypeMismatch"));
    auto [rst_id, rst_err] = c.last_rst();
    EXPECT_EQ(rst_id, s1);
    EXPECT_EQ(rst_err, kCancelErrorCode);

    int32_t s3 = h2_submit_request(c, "GET", "/openapi.json", {}, "");
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.stream(s3).closed; }));
    EXPECT_EQ(c.stream(s3).status, "200");
}

TEST_F(Http2RealWorld, FullySentMalformedBodyReturns400)
{
    RawH2Client c = h2_connect(port_);
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.settings_seen(); }));

    int32_t s1 = h2_submit_request(c, "POST", "/api/articles", {{"Authorization", "Token tok"}},
                                   R"({"title": 42, "description": "d", "body": "b"})");
    ASSERT_TRUE(h2_pump_until(c, [&] { return c.stream(s1).closed; }));
    EXPECT_EQ(c.stream(s1).status, "400");
    EXPECT_TRUE(contains(c.recv_accum(), "TypeMismatch"));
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