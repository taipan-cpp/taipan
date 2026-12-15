// SPDX-License-Identifier: MIT
// libs/transports/http1 — HTTP/1.1 inbound transport adapter (INTENTS.md §2.3).
//
// Http1Server binds 127.0.0.1:<port> (SO_REUSEADDR, port 0 supported via
// bound_port()), accepts connections on a background thread and adapts each
// TCP connection to web_core's port contract:
//   - reads the HTTP/1.1 request line + headers up to "\r\n\r\n",
//     builds a web::RequestHead (headers are preserved case-insensitively);
//   - wraps the declared Content-Length body in the lazy C++20 coroutine
//     web::ByteStream (Generator<std::span<const char>>) that reads from the
//     socket in small chunks ONLY as the codec pulls — never pre-buffers the
//     whole body (INTENTS.md §1 streaming contract);
//   - passes a web::AbortSignal whose callback records the early-abort flag;
//     on abort (ValidationFailed / MalformedJson) the adapter sends the
//     router's 422/400 reply with "Connection: close" and closes the socket
//     without reading the remainder of the request body (INTENTS.md §2.3).
//
// This is the transport layer: POSIX networking headers (<sys/socket.h>,
// <netinet/in.h>) live ONLY here — never in stream_codec / web_core /
// examples/realworld/core (INTENTS.md §2).

#ifndef CPP26_STREAM_HTTP1_SERVER_HPP
#define CPP26_STREAM_HTTP1_SERVER_HPP

#include "cpp26_stream/web/ports.hpp"
#include "cpp26_stream/web/router.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <coroutine>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace cpp26_stream::http1 {

// --- response wire format ----------------------------------------------------

[[nodiscard]] inline auto status_reason(int status) noexcept -> const char*
{
    switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 409: return "Conflict";
    case 422: return "Unprocessable Entity";
    default:  return "Status";
    }
}

// All-or-nothing write loop (MSG_NOSIGNAL so a closed client never SIGPIPEs).
[[nodiscard]] inline auto send_all(int fd, std::string_view data) noexcept -> bool
{
    while (!data.empty()) {
        ssize_t r = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        data.remove_prefix(static_cast<std::size_t>(r));
    }
    return true;
}

// --- lazy request body stream ------------------------------------------------
// Pull-model coroutine: yields the bytes already buffered past "\r\n\r\n"
// first, then recv()s from the socket in 4KiB chunks — and ONLY when the
// codec resumes it. If the router aborts parsing mid-body, nothing ever
// resumes the coroutine again and the remainder of the body is never read.

namespace detail {

[[nodiscard]] inline auto body_stream(int fd, std::string& leftover, std::size_t remaining) -> web::ByteStream
{
    std::size_t off = 0;
    while (off < leftover.size() && remaining > 0) {
        const std::size_t n = std::min(leftover.size() - off, remaining);
        co_yield std::span<const char>{leftover.data() + off, n};
        off += n;
        remaining -= n;
    }

    std::array<char, 4096> buf{};
    while (remaining > 0) {
        const ssize_t r = ::recv(fd, buf.data(), std::min(buf.size(), remaining), 0);
        if (r <= 0) break;
        remaining -= static_cast<std::size_t>(r);
        co_yield std::span<const char>{buf.data(), static_cast<std::size_t>(r)};
    }
}

// Reads the request line and headers up to "\r\n\r\n". Any bytes past the
// terminator are handed to the body stream as already-received payload.
[[nodiscard]] inline auto read_request_head(int fd, web::RequestHead& head, std::string& leftover,
                                            std::size_t& content_length) noexcept -> bool
{
    std::string buf;
    std::array<char, 4096> tmp{};
    constexpr std::size_t max_headers = 65536;

    for (;;) {
        const ssize_t r = ::recv(fd, tmp.data(), tmp.size(), 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (r == 0) break;   // client closed — headers may still be complete
        buf.append(tmp.data(), static_cast<std::size_t>(r));
        if (buf.size() > max_headers) return false;
        if (buf.find("\r\n\r\n") != std::string::npos) break;
    }

    const auto term = buf.find("\r\n\r\n");
    if (term == std::string::npos) return false;
    leftover = buf.substr(term + 4);

    std::string_view text{buf.data(), term};
    const auto line_end = text.find("\r\n");
    if (line_end == std::string::npos) return false;
    const std::string_view line = text.substr(0, line_end);
    const auto sp1 = line.find(' ');
    const auto sp2 = line.rfind(' ');
    if (sp1 == std::string_view::npos || sp2 == sp1) return false;

    head.method = web::http_method_from_string(line.substr(0, sp1));
    head.path = std::string{line.substr(sp1 + 1, sp2 - sp1 - 1)};

    auto trim = [](std::string_view s) noexcept -> std::string_view {
        const auto first = s.find_first_not_of(" \t");
        if (first == std::string_view::npos) return {};
        s.remove_prefix(first);
        const auto last = s.find_last_not_of(" \t");
        if (last != std::string_view::npos) s = s.substr(0, last + 1);
        return s;
    };

    std::string_view rest = text.substr(line_end + 2);
    while (!rest.empty()) {
        const auto nl = rest.find("\r\n");
        const std::string_view hline = (nl != std::string_view::npos) ? rest.substr(0, nl) : rest;
        if (hline.empty()) break;
        const auto colon = hline.find(':');
        if (colon != std::string_view::npos) {
            std::string_view name = trim(hline.substr(0, colon));
            std::string_view value = trim(hline.substr(colon + 1));
            if (!name.empty()) {
                head.headers.emplace(std::string{name}, std::string{value});
                std::string key_lower{name};
                for (char& c : key_lower)
                    if (c >= 'A' && c <= 'Z') c += ('a' - 'A');
                if (key_lower == "content-length") {
                    const std::string v{value};
                    std::size_t pos = 0;
                    content_length = static_cast<std::size_t>(std::stoull(v, &pos));
                }
            }
        }
        if (nl == std::string_view::npos) break;
        rest = rest.substr(nl + 2);
    }
    return true;
}

// Serializes a RawResponse as HTTP/1.1; `close_connection` emits
// "Connection: close". Never throws (all values are owned strings).
inline void write_response(int fd, const web::RawResponse& resp, bool close_connection) noexcept
{
    std::string wire;
    wire.reserve(resp.body.size() + 256);
    wire.append("HTTP/1.1 ");
    wire.append(std::to_string(resp.status));
    wire.push_back(' ');
    wire.append(status_reason(resp.status));
    wire.append("\r\n");
    for (const auto& [name, value] : resp.headers) {
        wire.append(name);
        wire.append(": ");
        wire.append(value);
        wire.append("\r\n");
    }
    wire.append("Content-Length: ");
    wire.append(std::to_string(resp.body.size()));
    wire.append("\r\n");
    if (close_connection) wire.append("Connection: close\r\n");
    wire.append("\r\n");
    wire.append(resp.body);
    static_cast<void>(send_all(fd, wire));
}

// --- process-global signal plumbing -----------------------------------------
// One installs SIGINT/SIGTERM handlers process-wide (std::call_once); the
// handler only flips the active server's stop flag — the accept loop wakes
// via SO_RCVTIMEO, so the handler stays async-signal-safe (no close() from
// inside a signal handler). stop() additionally closes the listening socket
// for an immediate accept wake-up when called from a thread.
// void* avoids an incomplete-type circularity in this header; the server
// casts back to Http1Server* only inside its own (complete) methods.

inline std::atomic<void*> active_server{nullptr};

} // namespace detail

class Http1Server {
  public:
    explicit Http1Server(web::Router& router) noexcept : router_{router} {}

    ~Http1Server() { stop(); join(); }

    Http1Server(const Http1Server&) = delete;
    Http1Server& operator=(const Http1Server&) = delete;
    Http1Server(Http1Server&&) = delete;
    Http1Server& operator=(Http1Server&&) = delete;

    // Binds 127.0.0.1:port (SO_REUSEADDR), records the kernel-assigned port
    // when port == 0, installs SIGINT/SIGTERM handling and spawns the accept
    // thread. Throws std::runtime_error on bind/listen failure.
    void start(std::uint16_t port)
    {
        if (accept_thread_.joinable()) throw std::runtime_error("http1: server already started");

        const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) throw std::runtime_error("http1: socket() failed");

        const int on = 1;
        if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0) {
            ::close(fd);
            throw std::runtime_error("http1: setsockopt(SO_REUSEADDR) failed");
        }

        // SO_RCVTIMEO on the listening socket: the accept loop wakes every
        // 200ms to observe the stop flag even without a received signal.
        struct timeval tv {};
        tv.tv_usec = 200'000;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        struct sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = ::htons(port);
        addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);   // 127.0.0.1
        if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
            ::close(fd);
            throw std::runtime_error("http1: bind(127.0.0.1:" + std::to_string(port) + ") failed");
        }
        if (::listen(fd, 128) < 0) {
            ::close(fd);
            throw std::runtime_error("http1: listen() failed");
        }

        struct sockaddr_in bound {};
        socklen_t bound_len = sizeof(bound);
        if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&bound), &bound_len) < 0) {
            ::close(fd);
            throw std::runtime_error("http1: getsockname() failed");
        }
        bound_port_ = static_cast<std::uint16_t>(::ntohs(bound.sin_port));
        listen_fd_.store(fd, std::memory_order_release);
        stop_requested_.store(false, std::memory_order_release);
        detail::active_server.store(this, std::memory_order_release);

        install_signal_handlers();
        accept_thread_ = std::thread{[this] { accept_loop(); }};
    }

    // Asks the accept loop to exit and closes the listening socket (also used
    // by the SIGINT/SIGTERM path: the handler only flips the flag, stop() is
    // what actually tears the socket down — idempotent and thread-safe).
    void stop()
    {
        stop_requested_.store(true, std::memory_order_release);
        const int fd = listen_fd_.exchange(-1, std::memory_order_acq_rel);
        if (fd >= 0) ::close(fd);
        detail::active_server.store(nullptr, std::memory_order_release);
    }

    // Waits for the accept thread to finish.
    void join()
    {
        if (accept_thread_.joinable()) accept_thread_.join();
    }

    // The bound port — meaningful after start(); for port 0 this is the
    // kernel-assigned port the tests dial.
    [[nodiscard]] auto bound_port() const noexcept -> std::uint16_t { return bound_port_; }

  private:
    web::Router& router_;
    std::atomic<int> listen_fd_{-1};
    std::atomic<bool> stop_requested_{false};
    std::uint16_t bound_port_{0};
    std::thread accept_thread_{};

    static void signal_handler(int /*signo*/)
    {
        auto* server = static_cast<Http1Server*>(detail::active_server.load(std::memory_order_relaxed));
        if (server) server->stop_requested_.store(true, std::memory_order_relaxed);
    }

    static void install_signal_handlers()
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
            handle_connection(cfd);
        }
    }

    void handle_connection(int fd)
    {
        struct connection_guard {
            int fd;
            ~connection_guard() noexcept { if (fd >= 0) ::close(fd); }
        } guard{fd};

        web::RequestHead head{};
        std::string leftover;
        std::size_t content_length = 0;
        if (!detail::read_request_head(fd, head, leftover, content_length)) {
            web::RawResponse bad{400, {{"Content-Type", "text/plain"}}, "Bad Request"};
            detail::write_response(fd, bad, true);
            return;
        }

        bool aborted = false;
        web::AbortSignal signal{[&aborted](web::AbortReason /*reason*/) noexcept { aborted = true; }};
        auto stream = detail::body_stream(fd, leftover, content_length);
        web::RawResponse resp = router_.dispatch(std::move(head), stream, std::move(signal));

        // On early abort (ValidationFailed / MalformedJson) the router already
        // produced the 422/400 body; we tag the reply with Connection: close
        // and never resume the body coroutine again — the unread remainder of
        // the request body stays in the kernel buffer and dies with the socket.
        detail::write_response(fd, resp, aborted || resp.status >= 400);
    }
};

} // namespace cpp26_stream::http1

#endif // CPP26_STREAM_HTTP1_SERVER_HPP
