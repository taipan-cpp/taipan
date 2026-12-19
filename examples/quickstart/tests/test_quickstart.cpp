// SPDX-License-Identifier: MIT
// examples/quickstart/tests/test_quickstart.cpp — integration test for the
// quickstart example surface (Wave 5 / Branch B).
//
// Spins a live taipan::http1::Http1Server on a kernel-assigned port (port 0)
// with the same Router/DTOs as examples/quickstart/main.cpp and drives it with
// a raw POSIX HTTP/1.1 client: valid POST -> 200 OK, Fail-Fast annotation
// violations -> 422, malformed JSON -> 400, auto-generated /openapi.json -> 200.

#include <gtest/gtest.h>

#include "taipan/http1/server.hpp"
#include "taipan/web/router.hpp"
#include "taipan/codec/annotations.hpp"
#include "taipan/codec/generator.hpp"
#include "taipan/codec/json_lexer.hpp"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace core = taipan::core;

// --- streaming chunk source for taipan::codec::json_lex (1..3 byte chunks) ----

[[nodiscard]] static auto chunked(std::string_view d) -> taipan::codec::Generator<std::span<const char>>
{
    std::size_t i = 0;
    while (i < d.size()) {
        std::size_t n = 1 + (i % 3);
        if (i + n > d.size()) n = d.size() - i;
        co_yield std::span<const char>{d.data() + i, n};
        i += n;
    }
}

// --- quickstart DTOs (mirrors examples/quickstart/main.cpp, namespace scope) ---

struct EchoRequest {
    [[=taipan::openapi::min_length{1}]] [[=taipan::openapi::max_length{128}]] std::string message;
};
struct EchoResponse { std::string message; };

// --- raw HTTP/1.1 client (no external deps, loopback only) --------------------

[[nodiscard]] static auto dial(std::uint16_t port) -> int
{
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) throw std::runtime_error("quickstart dial: socket() failed");
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        throw std::runtime_error("quickstart dial: connect() failed");
    }
    return fd;
}

static void send_all(int fd, std::string_view data)
{
    while (!data.empty()) {
        const auto r = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (r < 0) throw std::runtime_error(std::string{"quickstart send: "} + std::strerror(errno));
        data.remove_prefix(static_cast<std::size_t>(r));
    }
}

[[nodiscard]] static auto recv_until_eof(int fd, std::chrono::milliseconds timeout) -> std::string
{
    std::string out;
    struct pollfd pfd {};
    pfd.fd = fd;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::array<char, 4096> buf{};
    for (;;) {
        pfd.events = POLLIN;
        const auto left =
            std::max(0L, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
        pfd.revents = 0;
        if (::poll(&pfd, 1, left) <= 0) break;
        const auto r = ::recv(fd, buf.data(), buf.size(), 0);
        if (r <= 0) break;
        out.append(buf.data(), static_cast<std::size_t>(r));
    }
    return out;
}

[[nodiscard]] static auto http_request(std::uint16_t port, std::string_view method, std::string_view path,
                                       std::string_view body) -> std::pair<int, std::string>
{
    const int fd = dial(port);
    std::string req;
    req.reserve(256 + body.size());
    req.append(method).append(" ").append(path).append(" HTTP/1.1\r\n");
    req.append("Host: 127.0.0.1\r\n");
    if (!body.empty()) {
        req.append("Content-Type: application/json\r\n");
        req.append("Content-Length: ").append(std::to_string(body.size())).append("\r\n");
    }
    req.append("Connection: close\r\n\r\n").append(body);
    send_all(fd, req);
    ::shutdown(fd, SHUT_WR);
    const std::string resp = recv_until_eof(fd, std::chrono::seconds(5));
    ::close(fd);

    const auto code_pos = resp.find(' ');
    if (code_pos == std::string::npos) return {0, resp};
    const auto code_end = resp.find(' ', code_pos + 1);
    const int status = std::stoi(resp.substr(code_pos + 1, code_end - code_pos - 1));
    const auto head_end = resp.find("\r\n\r\n");
    const std::string body_out = (head_end != std::string::npos) ? resp.substr(head_end + 4) : std::string{};
    return {status, body_out};
}

[[nodiscard]] static auto contains(std::string_view hay, std::string_view needle) -> bool
{
    return hay.find(needle) != std::string_view::npos;
}

// --- fixture -------------------------------------------------------------------

class Quickstart : public ::testing::Test {
  protected:
    void SetUp() override
    {
        router_.post<EchoRequest, EchoResponse>(
            "/echo",
            [](const core::RequestHead&, const EchoRequest& req) -> core::HandlerResult<EchoResponse> {
                return EchoResponse{std::string{"echo: "} + req.message};
            },
            200);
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
    core::Router router_;
    taipan::http1::Http1Server server_{router_};
};

// --- end-to-end acceptance -----------------------------------------------------

TEST_F(Quickstart, ValidEchoReturns200OkAndEchoBody)
{
    const auto [status, body] = http_request(port_, "POST", "/echo", R"({"message":"hello"})");
    EXPECT_EQ(status, 200);
    EXPECT_NE(body.find(R"("echo: hello")"), std::string::npos) << body;
}

TEST_F(Quickstart, FailFastMinLengthViolationReturns422)
{
    const auto [status, body] = http_request(port_, "POST", "/echo", R"({"message":""})");
    EXPECT_EQ(status, 422) << body;
    EXPECT_NE(body.find("ValidationFailed"), std::string::npos) << body;
}

TEST_F(Quickstart, FailFastMaxLengthViolationReturns422)
{
    std::string long_msg = R"({"message":")";
    long_msg.append(129, 'x');
    long_msg += "\"}";
    const auto [status, body] = http_request(port_, "POST", "/echo", long_msg);
    EXPECT_EQ(status, 422) << body;
    EXPECT_NE(body.find("ValidationFailed"), std::string::npos) << body;
}

TEST_F(Quickstart, MalformedJsonReturns400)
{
    const auto [status, body] = http_request(port_, "POST", "/echo", "not-json-at-all");
    EXPECT_EQ(status, 400) << body;
    EXPECT_NE(body.find("TypeMismatch"), std::string::npos) << body;
}

TEST_F(Quickstart, OpenapiJsonRouteIsGeneratedFromRegisteredRoutes)
{
    const auto [status, body] = http_request(port_, "GET", "/openapi.json", "");
    EXPECT_EQ(status, 200) << body;
    EXPECT_NE(body.find(R"("openapi":"3.1.0")"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("/echo")"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("POST")"), std::string::npos) << body;

    // The spec body must be lexable as a JSON event stream (project lexer,
    // no custom JSON parser in the test) and carry the reflected EchoResponse
    // schema: "properties":{"message":{"type":"string"}}.
    auto chunks = chunked(body);
    auto lexed = taipan::codec::json_lex(chunks);
    std::size_t events = 0;
    for (auto&& e : lexed) ++events;
    EXPECT_GT(events, 0U) << body;
    EXPECT_NE(body.find("\"properties\":{\"message\":{\"type\":\"string\"}}"), std::string::npos) << body;
}
