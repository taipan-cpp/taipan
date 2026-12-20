// SPDX-License-Identifier: MIT
// examples/scalable_app/main_enterprise.cpp — Enterprise scale adapter (Branch B).
//
// Single-threaded accept loop bound to --host (127.0.0.1 / 0.0.0.0 / localhost,
// default 0.0.0.0 for closed on-premise contours) with SO_REUSEADDR, serving
// the ONE sterile domain (scalable_app::domain). SIGINT/SIGTERM graceful
// shutdown: the signals are blocked in every thread and consumed by sigwait()
// in main() — no handler runs on the request path; on delivery the listener is
// closed and the accept thread is joined (exit 0, in-flight replies flushed).
//
// HTTP parsing/serialization is reused from taipan::http1's inline helpers
// (detail::read_request_head / detail::body_stream / detail::write_response —
// same code the Wave-3 transport adapter ships); the POSIX socket headers
// therefore live ONLY in this adapter TU. The sterile domain (domain.hpp)
// stays untouched.

#include "scalable_app/domain.hpp"

#include "taipan/http1/server.hpp"
#include "taipan/web/router.hpp"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

namespace ea {

using namespace std::string_literals;

struct host_info
{
    std::uint32_t addr{INADDR_ANY};
    std::string name{"0.0.0.0"};
};

[[nodiscard]] inline auto resolve_host(std::string_view host) -> host_info
{
    if (host.empty() || host == "0.0.0.0")
        return {INADDR_ANY, "0.0.0.0"};
    if (host == "127.0.0.1" || host == "localhost")
        return {::htonl(INADDR_LOOPBACK), "127.0.0.1"};
    throw std::runtime_error("enterprise: unknown host '"s + std::string{host} + "' (use 0.0.0.0 / 127.0.0.1 / localhost)");
}

[[nodiscard]] inline auto make_listener(std::uint32_t host_addr, std::string_view host_name, std::uint16_t port) -> int
{
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        throw std::runtime_error("enterprise: socket() failed");

    const int on = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0) {
        const int saved = errno;
        ::close(fd);
        throw std::runtime_error("enterprise: setsockopt(SO_REUSEADDR) failed");
    }
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) < 0) {
        const int saved = errno;
        ::close(fd);
        throw std::runtime_error("enterprise: setsockopt(SO_REUSEPORT) failed");
    }

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);
    addr.sin_addr.s_addr = host_addr;
    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        const int saved = errno;
        ::close(fd);
        throw std::runtime_error("enterprise: bind("s + std::string{host_name} + ":" + std::to_string(port)
                                 + ") failed");
    }
    if (::listen(fd, 128) < 0) {
        const int saved = errno;
        ::close(fd);
        throw std::runtime_error("enterprise: listen() failed");
    }
    return fd;
}

// One request per connection (Connection: close keeps the demo adapter trivially
// correct under ASan; keep-alive is a Wave-5 concern, not a domain concern).
void handle_connection(int fd, taipan::core::Router& router)
{
    struct connection_guard {
        int fd;
        ~connection_guard() noexcept { if (fd >= 0) ::close(fd); }
    } guard{fd};

    taipan::core::RequestHead head{};
    std::string leftover;
    std::size_t content_length = 0;
    if (!taipan::http1::detail::read_request_head(fd, head, leftover, content_length)) {
        taipan::core::RawResponse bad{400, {{"Content-Type", "text/plain"}}, "Bad Request"};
        taipan::http1::detail::write_response(fd, bad, true);
        return;
    }

    bool aborted = false;
    taipan::core::AbortSignal signal{[&aborted](taipan::core::AbortReason /*reason*/) noexcept { aborted = true; }};
    auto stream = taipan::http1::detail::body_stream(fd, std::move(leftover), content_length);
    taipan::core::RawResponse resp = router.dispatch(std::move(head), stream, std::move(signal));
    taipan::http1::detail::write_response(fd, resp, aborted || resp.status >= 400);
}

void run_server(int listen_fd, taipan::core::Router& router, std::atomic<bool>& stop)
{
    // SO_RCVTIMEO on the listener: the accept loop wakes every 250ms to observe
    // the stop flag even without a delivered signal (same trick as Http1Server).
    struct timeval tv {};
    tv.tv_usec = 250'000;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    while (!stop.load(std::memory_order_acquire)) {
        struct sockaddr_in client {};
        socklen_t client_len = sizeof(client);
        const int cfd = ::accept4(listen_fd, reinterpret_cast<struct sockaddr*>(&client), &client_len, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            break;
        }
        handle_connection(cfd, router);
    }
}

} // namespace ea

int main(int argc, char* argv[])
{
    // A send() on a socket whose peer already closed must never SIGPIPE us.
    ::signal(SIGPIPE, SIG_IGN);

    // --- --host (default 0.0.0.0) / --port (default 8080) -----------------------
    std::string host = "0.0.0.0";
    int port = 8080;
    for (int i = 1; i < argc; ++i) {
        std::string arg{argv[i]};
        if ((arg == "--host" || arg == "-h") && i + 1 < argc)
            host = argv[++i];
        else if (arg.starts_with("--host=") || arg.starts_with("-h="))
            host = arg.substr(arg.find('=') + 1);
        else if ((arg == "--port" || arg == "-p") && i + 1 < argc)
            port = std::stoi(argv[++i]);
        else if (arg.starts_with("--port=") || arg.starts_with("-p="))
            port = std::stoi(arg.substr(arg.find('=') + 1));
    }
    if (port < 0 || port > 65535) {
        std::cerr << "scalable_app enterprise: invalid port " << port << "\n";
        return 1;
    }

    // SIGINT/SIGTERM are blocked in every thread and consumed by sigwait() in
    // main(): no signal handler runs on the request hot path, and the listener
    // is closed only from the main thread after sigwait returns.
    sigset_t mask{};
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    ::pthread_sigmask(SIG_BLOCK, &mask, nullptr);

    taipan::core::Router router;
    scalable_app::domain::register_app_routes(router);

    try {
        const ea::host_info hi = ea::resolve_host(host);
        const int listen_fd = ea::make_listener(hi.addr, hi.name, static_cast<std::uint16_t>(port));

        struct sockaddr_in bound {};
        socklen_t bound_len = sizeof(bound);
        std::uint16_t actual = static_cast<std::uint16_t>(port);
        if (::getsockname(listen_fd, reinterpret_cast<struct sockaddr*>(&bound), &bound_len) == 0)
            actual = static_cast<std::uint16_t>(::ntohs(bound.sin_port));

        std::atomic<bool> stop{false};
        std::jthread worker{[&] { ea::run_server(listen_fd, router, stop); }};

        std::cout << "scalable_app enterprise: listening on " << hi.name << ":" << actual
                  << " (POST /orders, GET /health, GET /openapi.json)\n"
                  << std::flush;

        int sig = 0;
        ::sigwait(&mask, &sig);              // wait for SIGINT/SIGTERM
        stop.store(true, std::memory_order_release);
        ::close(listen_fd);                  // wakes accept() immediately
        if (worker.joinable())
            worker.join();
        std::cout << "scalable_app enterprise: shutdown complete (signal " << sig << ")\n" << std::flush;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "scalable_app enterprise: " << e.what() << "\n";
        return 1;
    }
}
