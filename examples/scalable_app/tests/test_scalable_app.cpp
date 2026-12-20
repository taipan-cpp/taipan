// SPDX-License-Identifier: MIT
// examples/scalable_app/tests/test_scalable_app.cpp — integration test for the
// "one codebase, three scales" template (ROADMAP.md Branch B).
//
// Forks each of the three adapters built from the SAME sterile domain
// (scalable_app_local / scalable_app_enterprise / scalable_app_cloud) on a
// kernel-assigned port (--port 0 / --host 127.0.0.1 --port 0), parses the
// "listening on ...:<port>" line from its stdout and drives it with a raw
// POSIX HTTP/1.1 client over loopback:
//   * POST /orders valid payload              -> 201 Created + reflected body
//   * quantity: 0  (min_val{1} violation)     -> Fail-Fast 422, body never read
//   * quantity: 1001 (max_val{1000} violation)-> Fail-Fast 422
//   * item: "" (min_length{1} violation)      -> Fail-Fast 422
//   * item: 65 chars (max_length{64})          -> Fail-Fast 422
//   * GET /health                              -> 200 {"status":"ok"}
//   * GET /openapi.json                        -> 200 spec with /orders + POST
//   * malformed JSON body                      -> 400 TypeMismatch
//   * GET /nope                                -> 404
//   * SIGTERM after the requests               -> process exits 0 (graceful
//                                                shutdown in every adapter)
//
// POSIX socket headers live ONLY in this adapter-test layer — the domain
// header (include/scalable_app/domain.hpp) stays sterile (INTENTS.md §2).

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;

#ifndef TAIPAN_SCALABLE_APP_LOCAL_BINARY
#define TAIPAN_SCALABLE_APP_LOCAL_BINARY "build/examples/scalable_app/scalable_app_local"
#endif
#ifndef TAIPAN_SCALABLE_APP_ENTERPRISE_BINARY
#define TAIPAN_SCALABLE_APP_ENTERPRISE_BINARY "build/examples/scalable_app/scalable_app_enterprise"
#endif
#ifndef TAIPAN_SCALABLE_APP_CLOUD_BINARY
#define TAIPAN_SCALABLE_APP_CLOUD_BINARY "build/examples/scalable_app/scalable_app_cloud"
#endif

// --- parametrised server fixture: one adapter binary per test instance ---------

struct ServerConfig
{
    std::string label;
    std::string binary;
    std::vector<std::string> args;                 // e.g. {"--port", "0"}
};

static void PrintTo(const ServerConfig& cfg, std::ostream* os)
{
    *os << cfg.label;
}

// --- raw HTTP/1.1 client (no external deps, loopback only) ---------------------

[[nodiscard]] static auto dial(std::uint16_t port) -> int
{
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        throw std::runtime_error("scalable_app test: socket() failed");
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        throw std::runtime_error("scalable_app test: connect() failed");
    }
    return fd;
}

static void send_all(int fd, std::string_view data)
{
    while (!data.empty()) {
        const auto r = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (r < 0)
            throw std::runtime_error(std::string{"scalable_app test: send: "} + std::strerror(errno));
        data.remove_prefix(static_cast<std::size_t>(r));
    }
}

[[nodiscard]] static auto recv_until_eof(int fd, std::chrono::milliseconds timeout) -> std::string
{
    std::string out;
    struct pollfd pfd {};
    pfd.fd = fd;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::array<char, 65536> buf{};
    for (;;) {
        pfd.events = POLLIN;
        const auto left = std::max(
            0L, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now())
                    .count());
        pfd.revents = 0;
        if (::poll(&pfd, 1, left) <= 0)
            break;
        const auto r = ::recv(fd, buf.data(), buf.size(), 0);
        if (r <= 0)
            break;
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
    if (code_pos == std::string::npos)
        return {0, resp};
    const auto code_end = resp.find(' ', code_pos + 1);
    const int status = (code_end != std::string::npos) ? std::stoi(resp.substr(code_pos + 1, code_end - code_pos - 1)) : 0;
    const auto head_end = resp.find("\r\n\r\n");
    const std::string resp_body = (head_end != std::string::npos) ? resp.substr(head_end + 4) : std::string{};
    return {status, resp_body};
}

[[nodiscard]] static auto contains(std::string_view hay, std::string_view needle) -> bool
{
    return hay.find(needle) != std::string_view::npos;
}

// parses "scalable_app <scale>: listening on <host>:<port> ..." -> the port
[[nodiscard]] static auto parse_port_from_line(std::string_view line) -> std::uint16_t
{
    constexpr std::string_view marker = "listening on ";
    const auto pos = line.find(marker);
    if (pos == std::string_view::npos)
        return 0;
    const std::string_view after = line.substr(pos + marker.size());
    const auto colon = after.rfind(':');
    if (colon == std::string_view::npos)
        return 0;
    std::string digits;
    for (std::size_t i = colon + 1; i < after.size() && after[i] >= '0' && after[i] <= '9'; ++i)
        digits.push_back(after[i]);
    if (digits.empty())
        return 0;
    try {
        const int p = std::stoi(digits);
        if (p > 0 && p <= 65535)
            return static_cast<std::uint16_t>(p);
    } catch (...) {
    }
    return 0;
}

class ScalableApp : public ::testing::TestWithParam<ServerConfig>
{
  protected:
    void SetUp() override
    {
        const ServerConfig cfg = GetParam();
        int pipe_stdout[2] = {-1, -1};
        if (::pipe(pipe_stdout) < 0)
            throw std::runtime_error("scalable_app test: pipe() failed");

        pid_ = ::fork();
        if (pid_ < 0)
            throw std::runtime_error("scalable_app test: fork() failed");
        if (pid_ == 0) {
            ::close(pipe_stdout[0]);
            ::dup2(pipe_stdout[1], STDOUT_FILENO);
            ::close(pipe_stdout[1]);
            std::vector<char*> argv;
            argv.push_back(const_cast<char*>(cfg.binary.c_str()));
            for (const auto& a : cfg.args)
                argv.push_back(const_cast<char*>(a.c_str()));
            argv.push_back(nullptr);
            ::execvp(argv[0], argv.data());
            ::_exit(127);
        }
        ::close(pipe_stdout[1]);
        const int reader = pipe_stdout[0];

        // read the "listening on ...:<port>" line; poll the pipe so a failed
        // exec never hangs the suite (ctest --timeout 10 backstops it). Parse
        // the port ONLY after the full line (including its '\n') has arrived.
        port_ = 0;
        std::string line;
        std::array<char, 64> ch{};
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (line.find('\n') == std::string::npos && std::chrono::steady_clock::now() < deadline) {
            struct pollfd pfd {};
            pfd.fd = reader;
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, 100) > 0) {
                const auto n = ::read(reader, ch.data(), 1);
                if (n == 1)
                    line.push_back(ch[0]);
            }
        }
        if (auto p = parse_port_from_line(line); p > 0)
            port_ = p;
        reader_ = reader;                           // keep child's stdout alive until TearDown
        ASSERT_GT(port_, 0) << cfg.label << " did not announce its bound port: " << line;

        // --port 0 must resolve to one real non-zero port that every worker
        // binds to: the announcement line carries the resolved port and, for
        // the SO_REUSEPORT cloud adapter, its worker count and marker.
        if (cfg.label == "cloud") {
            ASSERT_NE(line.find("0.0.0.0:" + std::to_string(port_)), std::string::npos)
                << cfg.label << " announced no resolved 0.0.0.0:<port>: " << line;
            ASSERT_NE(line.find("(SO_REUSEPORT)"), std::string::npos) << cfg.label << " line: " << line;
            ASSERT_NE(line.find("worker(s)"), std::string::npos) << cfg.label << " line: " << line;
        }

        // wait until the server accepts (loopback connect retry)
        const auto conn_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        bool connected = false;
        while (!connected && std::chrono::steady_clock::now() < conn_deadline) {
            const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd < 0)
                break;
            struct sockaddr_in addr {};
            addr.sin_family = AF_INET;
            addr.sin_port = ::htons(port_);
            addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
            connected = (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);
            ::close(fd);
            if (!connected)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ASSERT_TRUE(connected) << cfg.label << " accepted nothing on 127.0.0.1:" << port_;
    }

    void TearDown() override
    {
        if (pid_ <= 0)
            return;
        // the reader end of the child's stdout pipe must outlive the graceful
        // shutdown fprintf (every adapter writes a "shutdown complete" line to
        // stdout after sigwait/engine stop); closing it early risks an
        // EPIPE/SIGPIPE exit instead of the required exit 0 on SIGTERM.
        ::kill(pid_, SIGTERM);
        int wstatus = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        bool reaped = false;
        while (!reaped && std::chrono::steady_clock::now() < deadline) {
            const int r = ::waitpid(pid_, &wstatus, WNOHANG);
            reaped = (r == pid_);
            if (!reaped)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!reaped) {
            ::kill(pid_, SIGKILL);
            ::waitpid(pid_, &wstatus, 0);
        }
        if (reader_ >= 0) {
            ::close(reader_);
            reader_ = -1;
        }
        EXPECT_TRUE(WIFEXITED(wstatus)) << "server process was not reaped cleanly";
        EXPECT_EQ(WEXITSTATUS(wstatus), 0) << "server process did not exit 0 on SIGTERM";
    }

    pid_t pid_{0};
    std::uint16_t port_{0};
    int reader_{-1};
};

// --- parametrised acceptance -----------------------------------------------------

std::array kScales = [] {
    return std::array<ServerConfig, 3>{
        ServerConfig{"local", TAIPAN_SCALABLE_APP_LOCAL_BINARY, {"--port", "0"}},
        ServerConfig{"enterprise", TAIPAN_SCALABLE_APP_ENTERPRISE_BINARY, {"--host", "127.0.0.1", "--port", "0"}},
        ServerConfig{"cloud", TAIPAN_SCALABLE_APP_CLOUD_BINARY, {"--port", "0"}}};
}();

TEST_P(ScalableApp, ValidOrderReturns201WithReflectedBody)
{
    const auto [status, body] = http_request(port_, "POST", "/orders", R"({"item":"widget","quantity":3})");
    EXPECT_EQ(status, 201) << body;
    EXPECT_NE(body.find("order_id"), std::string::npos) << body;
    EXPECT_NE(body.find("widget"), std::string::npos) << body;
    EXPECT_NE(body.find("\"quantity\":3"), std::string::npos) << body;
}

TEST_P(ScalableApp, QuantityZeroFailsFast422MinVal)
{
    const auto [status, body] = http_request(port_, "POST", "/orders", R"({"item":"widget","quantity":0})");
    EXPECT_EQ(status, 422) << body;
    EXPECT_NE(body.find("ValidationFailed"), std::string::npos) << body;
}

TEST_P(ScalableApp, QuantityAboveMaxFailsFast422MaxVal)
{
    const auto [status, body] = http_request(port_, "POST", "/orders", R"({"item":"widget","quantity":1001})");
    EXPECT_EQ(status, 422) << body;
    EXPECT_NE(body.find("ValidationFailed"), std::string::npos) << body;
}

TEST_P(ScalableApp, EmptyItemFailsFast422MinLength)
{
    const auto [status, body] = http_request(port_, "POST", "/orders", R"({"item":"","quantity":2})");
    EXPECT_EQ(status, 422) << body;
    EXPECT_NE(body.find("ValidationFailed"), std::string::npos) << body;
}

TEST_P(ScalableApp, OverlongItemFailsFast422MaxLength)
{
    std::string payload = R"({"item":")";
    payload.append(65, 'x');
    payload += R"(","quantity":2})";
    const auto [status, body] = http_request(port_, "POST", "/orders", payload);
    EXPECT_EQ(status, 422) << body;
    EXPECT_NE(body.find("ValidationFailed"), std::string::npos) << body;
}

TEST_P(ScalableApp, HealthReturns200Ok)
{
    const auto [status, body] = http_request(port_, "GET", "/health", "");
    EXPECT_EQ(status, 200) << body;
    EXPECT_NE(body.find("ok"), std::string::npos) << body;
}

TEST_P(ScalableApp, OpenapiJsonReturns200WithSpec)
{
    const auto [status, body] = http_request(port_, "GET", "/openapi.json", "");
    EXPECT_EQ(status, 200) << body;
    EXPECT_NE(body.find(R"("openapi":"3.1.0")"), std::string::npos) << body;
    EXPECT_NE(body.find("/orders"), std::string::npos) << body;
    EXPECT_NE(body.find("POST"), std::string::npos) << body;
    EXPECT_NE(body.find("properties"), std::string::npos) << body;
}

TEST_P(ScalableApp, MalformedJsonReturns400TypeMismatch)
{
    const auto [status, body] = http_request(port_, "POST", "/orders", "not-json-at-all");
    EXPECT_EQ(status, 400) << body;
    EXPECT_NE(body.find("TypeMismatch"), std::string::npos) << body;
}

TEST_P(ScalableApp, UnknownPathReturns404)
{
    const auto [status, body] = http_request(port_, "GET", "/nope", "");
    EXPECT_EQ(status, 404) << body;
}

TEST_P(ScalableApp, SigtermGracefulShutdownExitsZero)
{
    // TearDown() performs the SIGTERM -> waitpid -> WIFEXITED/WEXITSTATUS==0
    // assertions; this test is green iff the graceful shutdown path of every
    // adapter works (a hang or a non-zero exit shows up as a TearDown failure).
    SUCCEED();
}

INSTANTIATE_TEST_SUITE_P(AllScales, ScalableApp, testing::ValuesIn(kScales));

} // namespace
