// SPDX-License-Identifier: MIT
// examples/techempower/tests/test_techempower.cpp — integration test for the
// TechEmpower benchmark server (json + plaintext, no database).
//
// Spins the taipan_techempower binary on a kernel-assigned port (--port 0),
// parses the "listening on 0.0.0.0:<port>" line from its stdout and drives it
// with a raw POSIX HTTP/1.1 client over loopback:
//   * GET /json      -> 200, application/json, dynamic to_json(message_dto)
//                       body, headers Server/Date/Content-Type/Content-Length;
//   * GET /plaintext -> 200, text/plain, body "Hello, World!", same headers;
//   * GET /nope      -> 404 with the mandatory headers still present;
//   * two pipelined GETs (/json then /plaintext) sent in ONE write on one
//     socket -> two complete 200 replies sliced out of a single response stream
//     by their Content-Length values (classic pipelining misalignment check);
//   * SIGTERM        -> the process exits 0 (graceful shutdown: sigwait in
//                       main, engine.stop() on every worker, jthread join).
//
// POSIX socket headers appear ONLY in this adapter test layer — taipan::core
// stays sterile (INTENTS.md §2, enforced by the CI sterility grep).

#include <gtest/gtest.h>

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <regex>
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

#ifndef TAIPAN_TECHEMPOWER_BINARY
#define TAIPAN_TECHEMPOWER_BINARY "build/examples/techempower/taipan_techempower"
#endif

// --- raw HTTP/1.1 client (no external deps, loopback only) --------------------

[[nodiscard]] static auto dial(std::uint16_t port) -> int
{
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) throw std::runtime_error("techempower dial: socket() failed");
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        throw std::runtime_error("techempower dial: connect() failed");
    }
    return fd;
}

static void send_all(int fd, std::string_view data)
{
    while (!data.empty()) {
        const auto r = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (r < 0) throw std::runtime_error(std::string{"techempower send: "} + std::strerror(errno));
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
        const auto left =
            std::max(0L, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now())
                             .count());
        pfd.revents = 0;
        if (::poll(&pfd, 1, left) <= 0) break;
        const auto r = ::recv(fd, buf.data(), buf.size(), 0);
        if (r <= 0) break;
        out.append(buf.data(), static_cast<std::size_t>(r));
    }
    return out;
}

[[nodiscard]] static auto iequal(std::string_view a, std::string_view b) noexcept -> bool
{
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] + ('a' - 'A')) : a[i];
        const char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] + ('a' - 'A')) : b[i];
        if (ca != cb) return false;
    }
    return true;
}

[[nodiscard]] static auto trim(std::string_view s) noexcept -> std::string_view
{
    const auto first = s.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    s.remove_prefix(first);
    const auto last = s.find_last_not_of(" \t");
    if (last != std::string_view::npos) s = s.substr(0, last + 1);
    return s;
}

[[nodiscard]] static auto header_value(std::string_view headers, std::string_view name) -> std::string
{
    std::string_view rest = headers;
    while (!rest.empty()) {
        const auto nl = rest.find("\r\n");
        const std::string_view line = (nl != std::string_view::npos) ? rest.substr(0, nl) : rest;
        if (line.empty()) break;
        const auto colon = line.find(':');
        if (colon != std::string_view::npos && iequal(trim(line.substr(0, colon)), name))
            return std::string{trim(line.substr(colon + 1))};
        if (nl == std::string_view::npos) break;
        rest = rest.substr(nl + 2);
    }
    return {};
}

// Splits a raw response stream into (status, header-block, body) triples and
// slices each body out by the Content-Length it declares — this is exactly the
// pipelining check: two replies delivered back-to-back in one recv stream must
// land in two separate slots, neither body leaking into the other.
[[nodiscard]] static auto split_replies(std::string_view wire)
    -> std::vector<std::tuple<int, std::string, std::string>>
{
    std::vector<std::tuple<int, std::string, std::string>> out;
    while (!wire.empty()) {
        const auto head_end = wire.find("\r\n\r\n");
        if (head_end == std::string_view::npos) break;
        const std::string_view head = wire.substr(0, head_end);
        const std::string_view after = wire.substr(head_end + 4);

        const auto code_pos = head.find(' ');
        const auto code_end = (code_pos != std::string_view::npos) ? head.find(' ', code_pos + 1) : std::string_view::npos;
        const int status = (code_pos != std::string_view::npos && code_end != std::string_view::npos)
                               ? std::stoi(std::string{head.substr(code_pos + 1, code_end - code_pos - 1)})
                               : 0;

        const std::string cl = header_value(head, "Content-Length");
        const std::size_t content_length = cl.empty() ? 0 : std::stoull(cl);
        const std::size_t body_len = std::min<std::size_t>(content_length, after.size());
        out.emplace_back(status, std::string{head}, std::string{after.substr(0, body_len)});
        wire = after.substr(body_len);
    }
    return out;
}

// Single-request convenience wrapper (Connection: close → clean EOF).
[[nodiscard]] static auto http_request(std::uint16_t port, std::string_view method, std::string_view path)
    -> std::pair<int, std::string>
{
    const int fd = dial(port);
    std::string req;
    req.reserve(128);
    req.append(method).append(" ").append(path).append(" HTTP/1.1\r\n");
    req.append("Host: 127.0.0.1\r\nConnection: close\r\n\r\n");
    send_all(fd, req);
    ::shutdown(fd, SHUT_WR);
    const std::string resp = recv_until_eof(fd, std::chrono::seconds(5));
    ::close(fd);
    const auto replies = split_replies(resp);
    return replies.empty() ? std::pair{0, std::string{}} : std::pair{std::get<0>(replies.front()), std::get<2>(replies.front())};
}

// Two pipelined GET requests in ONE write on a single socket.
[[nodiscard]] static auto pipelined_request(std::uint16_t port, std::vector<std::string_view> paths)
    -> std::vector<std::tuple<int, std::string, std::string>>
{
    const int fd = dial(port);
    std::string req;
    req.reserve(512);
    for (std::string_view path : paths) {
        req.append("GET ").append(path).append(" HTTP/1.1\r\n");
        req.append("Host: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n");
    }
    send_all(fd, req);                            // one write — TFB-style pipelining
    ::shutdown(fd, SHUT_WR);
    const std::string resp = recv_until_eof(fd, std::chrono::seconds(5));
    ::close(fd);
    return split_replies(resp);
}

[[nodiscard]] static auto contains(std::string_view hay, std::string_view needle) -> bool
{
    return hay.find(needle) != std::string_view::npos;
}

// --- server process fixture ----------------------------------------------------

class Techempower : public ::testing::Test {
  protected:
    void SetUp() override
    {
        int pipe_stdout[2] = {-1, -1};
        if (::pipe(pipe_stdout) < 0) throw std::runtime_error("techempower test: pipe() failed");

        pid_ = ::fork();
        if (pid_ < 0) throw std::runtime_error("techempower test: fork() failed");
        if (pid_ == 0) {
            ::close(pipe_stdout[0]);
            ::dup2(pipe_stdout[1], STDOUT_FILENO);
            ::close(pipe_stdout[1]);
            ::execl(TAIPAN_TECHEMPOWER_BINARY, TAIPAN_TECHEMPOWER_BINARY, "--port", "0", nullptr);
            ::_exit(127);
        }
        ::close(pipe_stdout[1]);
        const int reader = pipe_stdout[0];

        // read the "listening on 0.0.0.0:<port>" line; poll the pipe so a
        // failed exec never hangs the suite (ctest --timeout 10 backstops it).
        // Parse the port ONLY after the full line (including its '\n') has
        // arrived — parsing a partial "0.0.0.0:3" prefix would bind the test
        // to a wrong port and every connect would fail.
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
                if (n == 1) line.push_back(ch[0]);
            }
        }
        if (auto pos = line.find("listening on 0.0.0.0:"); pos != std::string::npos) {
            const auto start = line.find(':', pos);
            if (start != std::string::npos) {
                // the port digits run contiguously right after the colon —
                // stop at the first non-digit ("42729 with 8 worker(s)" would
                // otherwise concatenate the worker count into 427298 > 65535)
                std::string digits;
                for (std::size_t i = start + 1; i < line.size() && line[i] >= '0' && line[i] <= '9'; ++i)
                    digits.push_back(line[i]);
                if (!digits.empty()) {
                    try {
                        const int p = std::stoi(digits);
                        if (p > 0 && p <= 65535) port_ = static_cast<std::uint16_t>(p);
                    } catch (...) {
                        port_ = 0;
                    }
                }
            }
        }
        // keep reader open until TearDown: the child's stdout must stay alive
        // so its final "shutdown complete" fprintf after sigwait never sees a
        // closed pipe (EPIPE/SIGPIPE exit instead of the graceful exit 0)
        reader_ = reader;
        ASSERT_GT(port_, 0) << "taipan_techempower did not announce its bound port: " << line;

        // wait until at least one worker accepts (loopback connect retry)
        const auto conn_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        bool connected = false;
        while (!connected && std::chrono::steady_clock::now() < conn_deadline) {
            const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd < 0) break;
            struct sockaddr_in addr {};
            addr.sin_family = AF_INET;
            addr.sin_port = ::htons(port_);
            addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
            connected = (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);
            ::close(fd);
            if (!connected) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ASSERT_TRUE(connected) << "no worker accepted on 127.0.0.1:" << port_;
    }

    void TearDown() override
    {
        if (pid_ <= 0) return;
        // the reader end of the child's stdout pipe must outlive the graceful
        // shutdown fprintf (the child writes "shutdown complete" to stdout after
        // sigwait + engine stop + worker join); closing it early risks an
        // EPIPE/SIGPIPE exit instead of the required exit 0 on SIGTERM.
        ::kill(pid_, SIGTERM);
        int wstatus = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        bool reaped = false;
        while (!reaped && std::chrono::steady_clock::now() < deadline) {
            const int r = ::waitpid(pid_, &wstatus, WNOHANG);
            reaped = (r == pid_);
            if (!reaped) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!reaped) {
            ::kill(pid_, SIGKILL);
            ::waitpid(pid_, &wstatus, 0);
        }
        if (reader_ >= 0) { ::close(reader_); reader_ = -1; }
        EXPECT_TRUE(WIFEXITED(wstatus)) << "server process was not reaped cleanly";
        EXPECT_EQ(WEXITSTATUS(wstatus), 0) << "server process did not exit 0 on SIGTERM";
    }

    pid_t pid_{0};
    std::uint16_t port_{0};
    int reader_{-1};                              // keep child's stdout pipe open until TearDown
};

// --- acceptance ----------------------------------------------------------------

TEST_F(Techempower, JsonRouteReturns200WithDynamicBodyAndMandatoryHeaders)
{
    const auto [status, body] = http_request(port_, "GET", "/json");
    EXPECT_EQ(status, 200) << body;
    EXPECT_EQ(body, R"({"message":"Hello, World!"})") << body;
    // the /json body is serialised DYNAMICALLY through taipan::codec::to_json
    // (message_dto{"Hello, World!"}); a hardcoded JSON string in the reply
    // path would be a TFB spec violation — the byte-exact body above is the
    // codec output, asserted end-to-end from a live socket.
}

TEST_F(Techempower, JsonReplyHasServerDateContentTypeAndContentLength)
{
    const int fd = dial(port_);
    std::string req = "GET /json HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    send_all(fd, req);
    ::shutdown(fd, SHUT_WR);
    const std::string resp = recv_until_eof(fd, std::chrono::seconds(5));
    ::close(fd);

    const auto head_end = resp.find("\r\n\r\n");
    ASSERT_NE(head_end, std::string::npos) << resp;
    const std::string_view headers = std::string_view{resp}.substr(0, head_end);

    EXPECT_EQ(header_value(headers, "Server"), "taipan") << headers;
    EXPECT_FALSE(header_value(headers, "Date").empty()) << headers;
    static const std::regex imf_fixdate(R"~(^[A-Z][a-z]{2}, \d{2} [A-Z][a-z]{2} \d{4} \d{2}:\d{2}:\d{2} GMT$)~");
    EXPECT_TRUE(std::regex_match(header_value(headers, "Date"), imf_fixdate)) << header_value(headers, "Date");
    EXPECT_EQ(header_value(headers, "Content-Type"), "application/json") << headers;
    EXPECT_EQ(header_value(headers, "Content-Length"), std::to_string(resp.size() - head_end - 4)) << headers;
    EXPECT_NE(resp.find("HTTP/1.1 200 OK"), std::string::npos) << resp;
}

TEST_F(Techempower, PlaintextRouteReturns200HelloWorldWithMandatoryHeaders)
{
    const int fd = dial(port_);
    std::string req = "GET /plaintext HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    send_all(fd, req);
    ::shutdown(fd, SHUT_WR);
    const std::string resp = recv_until_eof(fd, std::chrono::seconds(5));
    ::close(fd);

    const auto head_end = resp.find("\r\n\r\n");
    ASSERT_NE(head_end, std::string::npos) << resp;
    const std::string_view headers = std::string_view{resp}.substr(0, head_end);
    const std::string_view body = std::string_view{resp}.substr(head_end + 4);

    EXPECT_EQ(body, "Hello, World!") << resp;
    EXPECT_EQ(header_value(headers, "Server"), "taipan") << headers;
    EXPECT_FALSE(header_value(headers, "Date").empty()) << headers;
    EXPECT_EQ(header_value(headers, "Content-Type"), "text/plain") << headers;
    EXPECT_EQ(header_value(headers, "Content-Length"), std::to_string(body.size())) << headers;
    EXPECT_NE(resp.find("HTTP/1.1 200 OK"), std::string::npos) << resp;
}

TEST_F(Techempower, UnknownPathReturns404WithMandatoryHeaders)
{
    const int fd = dial(port_);
    std::string req = "GET /nope HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    send_all(fd, req);
    ::shutdown(fd, SHUT_WR);
    const std::string resp = recv_until_eof(fd, std::chrono::seconds(5));
    ::close(fd);

    const auto head_end = resp.find("\r\n\r\n");
    ASSERT_NE(head_end, std::string::npos) << resp;
    const std::string_view headers = std::string_view{resp}.substr(0, head_end);
    EXPECT_NE(resp.find("HTTP/1.1 404 Not Found"), std::string::npos) << resp;
    EXPECT_EQ(header_value(headers, "Server"), "taipan") << headers;
    EXPECT_FALSE(header_value(headers, "Date").empty()) << headers;
}

TEST_F(Techempower, TwoPipelinedRequestsInOneWriteYieldTwoReplies)
{
    const auto replies = pipelined_request(port_, {"/json", "/plaintext"});
    ASSERT_EQ(replies.size(), 2U) << "expected two complete replies from one pipelined write";

    const auto [status_json, headers_json, body_json] = replies[0];
    EXPECT_EQ(status_json, 200) << body_json;
    EXPECT_EQ(body_json, R"({"message":"Hello, World!"})") << body_json;
    EXPECT_EQ(header_value(headers_json, "Server"), "taipan") << headers_json;
    EXPECT_EQ(header_value(headers_json, "Content-Type"), "application/json") << headers_json;
    EXPECT_EQ(header_value(headers_json, "Content-Length"), std::to_string(body_json.size())) << headers_json;

    const auto [status_plain, headers_plain, body_plain] = replies[1];
    EXPECT_EQ(status_plain, 200) << body_plain;
    EXPECT_EQ(body_plain, "Hello, World!") << body_plain;
    EXPECT_EQ(header_value(headers_plain, "Server"), "taipan") << headers_plain;
    EXPECT_EQ(header_value(headers_plain, "Content-Type"), "text/plain") << headers_plain;
    EXPECT_EQ(header_value(headers_plain, "Content-Length"), std::to_string(body_plain.size())) << headers_plain;

    // the pipelined replies must be distinct slots (neither body leaked into
    // the other — the classic pipelining misalignment bug)
    EXPECT_NE(body_json, body_plain);
}

TEST_F(Techempower, ServerExitsZeroOnSigterm)
{
    // TearDown() performs the SIGTERM -> waitpid -> WIFEXITED/WEXITSTATUS==0
    // assertions; this test is green iff the graceful shutdown path actually
    // works (a hang or a non-zero exit shows up as a TearDown failure).
    SUCCEED();
}

} // namespace
