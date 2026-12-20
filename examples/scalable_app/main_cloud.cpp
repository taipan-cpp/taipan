// SPDX-License-Identifier: MIT
// examples/scalable_app/main_cloud.cpp — Cloud scale adapter (Branch B).
//
// Thread-per-core HTTP/1.1 loop on 0.0.0.0:--port (default 8080):
//   * N = std::thread::hardware_concurrency() (fall back to 1) independent
//     std::jthread workers, each with its OWN listening socket bound with
//     SO_REUSEPORT on the same port — the kernel distributes accept() across
//     the workers, shared-nothing, no cross-thread locks on the hot path;
//   * each worker thread owns its OWN taipan::io::epoll::EpollEngine (the
//     adapter layer where <sys/epoll.h>/<sys/socket.h> live; the sterile core
//     taipan::codec / taipan::core — and domain.hpp — stay untouched);
//   * per-connection coroutine: reads the request head + declared body from
//     the socket through its engine, dispatches the ONE sterile domain router
//     (scalable_app::domain::register_app_routes) and writes the HTTP/1.1
//     reply — one request per connection (Connection: close keeps the demo
//     adapter trivially correct; keep-alive/pipelining is the techempower
//     adapter's job, not the domain's);
//   * graceful shutdown: SIGINT/SIGTERM are blocked and consumed by sigwait in
//     main(); on delivery every engine is stop()-ped from the main thread and
//     all workers joined.
//
// POSIX socket/epoll headers live ONLY in this adapter TU.

#include "scalable_app/domain.hpp"

#include "taipan/core/io_engine.hpp"
#include "taipan/io/epoll/engine.hpp"
#include "taipan/http1/server.hpp"
#include "taipan/web/router.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

namespace cloud {

using byte = std::byte;
using namespace std::chrono_literals;

// --- SO_REUSEPORT listener (one per worker, kernel distributes accepts) ---------

[[nodiscard]] inline auto make_listener(std::uint16_t port) -> int
{
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        throw std::runtime_error("cloud: socket() failed");

    const int on = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) < 0) {
        const int saved = errno;
        ::close(fd);
        throw std::runtime_error("cloud: setsockopt(SO_REUSEPORT) failed");
    }
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0) {
        const int saved = errno;
        ::close(fd);
        throw std::runtime_error("cloud: setsockopt(SO_REUSEADDR) failed");
    }

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        const int saved = errno;
        ::close(fd);
        throw std::runtime_error("cloud: bind(0.0.0.0:" + std::to_string(port) + ") failed");
    }
    if (::listen(fd, 512) < 0) {
        const int saved = errno;
        ::close(fd);
        throw std::runtime_error("cloud: listen() failed");
    }
    return fd;
}

// --- resolve the kernel-assigned port BEFORE spawning SO_REUSEPORT workers -----
// --port 0 means "pick any free port", but N independent workers must all bind
// to the SAME non-zero port for the kernel to form one SO_REUSEPORT group and
// for the announced "listening on 0.0.0.0:<port>" to be true for every worker.
// A throwaway IPv4 TCP socket with SO_REUSEADDR binds 0.0.0.0:0, reads the
// assigned port via getsockname and closes the probe socket; the workers then
// bind to the resolved port with SO_REUSEPORT|SO_REUSEADDR.

[[nodiscard]] inline auto resolve_ephemeral_port() -> std::uint16_t
{
    const int probe = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (probe < 0)
        throw std::runtime_error("cloud: probe socket() failed");

    const int on = 1;
    if (::setsockopt(probe, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0) {
        const int saved = errno;
        ::close(probe);
        throw std::runtime_error("cloud: probe setsockopt(SO_REUSEADDR) failed");
    }

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;                            // let the kernel pick
    addr.sin_addr.s_addr = INADDR_ANY;
    if (::bind(probe, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        const int saved = errno;
        ::close(probe);
        throw std::runtime_error("cloud: probe bind(0.0.0.0:0) failed");
    }

    struct sockaddr_in bound {};
    socklen_t bound_len = sizeof(bound);
    std::uint16_t resolved = 0;
    if (::getsockname(probe, reinterpret_cast<struct sockaddr*>(&bound), &bound_len) == 0)
        resolved = static_cast<std::uint16_t>(::ntohs(bound.sin_port));
    ::close(probe);

    if (resolved == 0)
        throw std::runtime_error("cloud: kernel assigned no ephemeral port");
    return resolved;
}

// --- in-memory HTTP/1.1 head parse over the bytes already buffered --------------
// (the epoll coroutine reads raw bytes; the router needs a RequestHead, so this
// adapter slices the head out of the pending buffer — no extra recv here; the
// body bytes are drained by the caller into a string the router's ByteStream
// generator then yields).

struct parsed_head
{
    bool complete{false};
    taipan::core::HttpMethod method{taipan::core::HttpMethod::Get};
    std::string path;
    std::size_t content_length{0};
    std::size_t head_bytes{0};
    bool connection_close{false};
};

[[nodiscard]] inline auto tolower_ascii(char c) noexcept -> char
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

[[nodiscard]] inline auto ascii_iequal(std::string_view a, std::string_view b) noexcept -> bool
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (tolower_ascii(a[i]) != tolower_ascii(b[i]))
            return false;
    return true;
}

[[nodiscard]] inline auto trim_sv(std::string_view s) noexcept -> std::string_view
{
    const auto first = s.find_first_not_of(" \t");
    if (first == std::string_view::npos)
        return {};
    s.remove_prefix(first);
    const auto last = s.find_last_not_of(" \t");
    if (last != std::string_view::npos)
        s = s.substr(0, last + 1);
    return s;
}

[[nodiscard]] inline auto parse_head(std::string_view buf) -> parsed_head
{
    parsed_head out;
    const auto term = buf.find("\r\n\r\n");
    if (term == std::string_view::npos)
        return out;
    out.complete = true;
    out.head_bytes = term + 4;

    const auto line_end = buf.find("\r\n");
    if (line_end == std::string_view::npos) {
        out.complete = false;
        return out;
    }
    const std::string_view line = buf.substr(0, line_end);
    const auto sp1 = line.find(' ');
    const auto sp2 = line.rfind(' ');
    if (sp1 == std::string_view::npos || sp2 == sp1) {
        out.complete = false;
        return out;
    }
    const std::string_view method = line.substr(0, sp1);
    out.path = std::string{line.substr(sp1 + 1, sp2 - sp1 - 1)};
    out.method = (method == "POST") ? taipan::core::HttpMethod::Post : taipan::core::HttpMethod::Get;

    std::string_view rest = buf.substr(line_end + 2, term - (line_end + 2));
    while (!rest.empty()) {
        const auto nl = rest.find("\r\n");
        const std::string_view hline = (nl != std::string_view::npos) ? rest.substr(0, nl) : rest;
        if (hline.empty())
            break;
        const auto colon = hline.find(':');
        if (colon != std::string_view::npos) {
            const std::string_view name = trim_sv(hline.substr(0, colon));
            const std::string_view value = trim_sv(hline.substr(colon + 1));
            if (!name.empty()) {
                if (ascii_iequal(name, "content-length"))
                    out.content_length = static_cast<std::size_t>(std::stoull(std::string{value}));
                else if (ascii_iequal(name, "connection"))
                    out.connection_close = value.find("close") != std::string_view::npos;
            }
        }
        if (nl == std::string_view::npos)
            break;
        rest = rest.substr(nl + 2);
    }
    return out;
}

// Pull-model ByteStream over the already-drained body string: the router's
// json_lex pulls exactly the bytes it needs (no DOM, no extra copy path).
[[nodiscard]] static auto body_stream(std::string& body) -> taipan::core::ByteStream
{
    if (!body.empty())
        co_yield std::span<const char>{body.data(), body.size()};
}

[[nodiscard]] inline auto wire_response(const taipan::core::RawResponse& resp) -> std::string
{
    std::string out;
    out.reserve(resp.body.size() + 256);
    out.append("HTTP/1.1 ").append(std::to_string(resp.status)).push_back(' ');
    out.append(taipan::http1::status_reason(resp.status)).append("\r\n");
    for (const auto& [name, value] : resp.headers)
        out.append(name).append(": ").append(value).append("\r\n");
    out.append("Server: taipan\r\n");
    out.append("Content-Length: ").append(std::to_string(resp.body.size())).append("\r\n");
    out.append("Connection: close\r\n\r\n").append(resp.body);
    return out;
}

// --- per-connection coroutine (one request, Connection: close) -------------------

[[nodiscard]] auto handle_connection(taipan::io::epoll::EpollEngine& engine, int fd,
                                     taipan::core::Router& router) -> taipan::core::Task<void>
{
    struct fd_guard {
        int fd;
        taipan::io::epoll::EpollEngine& engine;
        ~fd_guard() noexcept
        {
            engine.cancel_fd(fd);
            ::close(fd);
        }
    } guard{fd, engine};

    constexpr std::size_t body_cap = 16 * 1024 * 1024;   // demo perimeter limit
    std::string pending;
    std::array<byte, 65536> read_buf{};
    std::string body;

    // phase 1 — accumulate until the request head is complete
    parsed_head req{};
    for (;;) {
        const auto r = co_await engine.async_read(fd, std::span<byte>{read_buf});
        if (!r || *r == 0)
            co_return;                              // EOF/error before a full head
        pending.append(reinterpret_cast<const char*>(read_buf.data()), *r);
        req = parse_head(pending);
        if (req.complete)
            break;
    }

    // phase 2 — drain exactly Content-Length body bytes into `body`
    pending.erase(0, req.head_bytes);
    while (body.size() < req.content_length) {
        if (!pending.empty()) {
            const std::size_t take = std::min(pending.size(), req.content_length - body.size());
            body.append(pending, 0, take);
            pending.erase(0, take);
            continue;
        }
        const auto r = co_await engine.async_read(fd, std::span<byte>{read_buf});
        if (!r || *r == 0)
            co_return;                              // truncated body — give up
        pending.append(reinterpret_cast<const char*>(read_buf.data()), *r);
        if (body.size() + pending.size() > body_cap)
            co_return;                              // perimeter limit exceeded
    }

    // phase 3 — dispatch the ONE domain router (synchronous dispatch inside the
    // coroutine is fine: the engine owns this thread and the handler never
    // blocks on I/O — it is sterile business logic).
    taipan::core::RequestHead head{};
    head.method = req.method;
    head.path = std::move(req.path);

    bool aborted = false;
    taipan::core::AbortSignal signal{[&aborted](taipan::core::AbortReason /*reason*/) noexcept { aborted = true; }};
    auto stream = body_stream(body);
    taipan::core::RawResponse resp = router.dispatch(std::move(head), stream, std::move(signal));

    const std::string wire = wire_response(resp);
    const auto w = co_await engine.async_write(fd, std::span<const byte>{
        reinterpret_cast<const byte*>(wire.data()), wire.size()});
    (void)w;
    // fd_guard closes the connection: one request per connection by design.
}

// --- accept loop per worker (own EpollEngine, own REUSEPORT listener) -------------

[[nodiscard]] auto accept_loop(taipan::io::epoll::EpollEngine& engine, int listen_fd,
                               taipan::core::Router& router,
                               std::vector<taipan::core::Task<void>>& conns) -> taipan::core::Task<void>
{
    for (;;) {
        const auto r = co_await engine.async_accept(listen_fd);
        if (!r)
            co_return;                              // ECANCELED: engine stopped / listener closed
        // the engine only keeps a copy of the handle pointer, so this vector
        // (owned by run_worker, declared BEFORE the engine) must own the Task
        // frame until the coroutine finishes — never schedule a temporary
        // Task, that is a use-after-free on resume.
        conns.emplace_back(handle_connection(engine, *r, router));
        engine.schedule(conns.back().native_handle());
        conns.erase(std::remove_if(conns.begin(), conns.end(),
                                   [](const taipan::core::Task<void>& t) noexcept { return t.empty(); }),
                    conns.end());
    }
}

struct worker_state
{
    std::uint16_t port = 8080;
    int index = 0;
    std::atomic<bool>* ready = nullptr;
    std::atomic<std::uint16_t>* bound_port = nullptr;
    taipan::io::epoll::EpollEngine* engine = nullptr;   // published for main() stop()
    taipan::core::Router* router = nullptr;
};

void run_worker(worker_state& state)
{
    // connection coroutine frames MUST outlive the engine: cancel_all() (run()
    // exit and ~EpollEngine) resumes every handle still registered in waits_,
    // and those handles belong to frames owned by `conns` — so `conns` is
    // declared BEFORE the engine and is destroyed AFTER it (reverse
    // declaration order), never the other way around.
    std::vector<taipan::core::Task<void>> conns;
    taipan::io::epoll::EpollEngine engine;
    state.engine = &engine;
    const int listen_fd = make_listener(state.port);

    struct sockaddr_in bound {};
    socklen_t bound_len = sizeof(bound);
    if (::getsockname(listen_fd, reinterpret_cast<struct sockaddr*>(&bound), &bound_len) == 0)
        if (state.index == 0)
            state.bound_port->store(static_cast<std::uint16_t>(::ntohs(bound.sin_port)), std::memory_order_release);
    state.ready->store(true, std::memory_order_release);

    auto loop = accept_loop(engine, listen_fd, *state.router, conns);
    engine.schedule(loop.native_handle());
    engine.run();                                 // returns on engine.stop()
    engine.cancel_fd(listen_fd);
    ::close(listen_fd);
}

} // namespace cloud

int main(int argc, char* argv[])
{
    ::signal(SIGPIPE, SIG_IGN);

    // --- port: argv `--port` / `--port=N` / env PORT / default 8080 ---------------
    int port = 8080;
    if (const char* env_port = std::getenv("PORT"); env_port && *env_port)
        port = std::stoi(env_port);
    for (int i = 1; i < argc; ++i) {
        std::string arg{argv[i]};
        if ((arg == "--port" || arg == "-p") && i + 1 < argc)
            port = std::stoi(argv[++i]);
        else if (arg.starts_with("--port=") || arg.starts_with("-p="))
            port = std::stoi(arg.substr(arg.find('=') + 1));
    }
    if (port < 0 || port > 65535) {
        std::fprintf(stderr, "scalable_app cloud: invalid port %d\n", port);
        return 1;
    }
    if (port == 0) {
        try {
            port = static_cast<int>(cloud::resolve_ephemeral_port());
        } catch (const std::exception& e) {
            std::fprintf(stderr, "scalable_app cloud: %s\n", e.what());
            return 1;
        }
    }

    // --- N workers, N = hardware_concurrency (fall back to 1) ---------------------
    unsigned int n = std::thread::hardware_concurrency();
    if (n == 0)
        n = 1;

    // SIGINT/SIGTERM are blocked in every thread and consumed by sigwait() in
    // main(): no signal handler runs on the request hot path, and stop() is
    // only called from the main thread after sigwait returns.
    sigset_t mask{};
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    ::pthread_sigmask(SIG_BLOCK, &mask, nullptr);

    taipan::core::Router router;
    scalable_app::domain::register_app_routes(router);

    std::atomic<bool> ready{false};
    std::atomic<std::uint16_t> bound_port{0};
    std::vector<std::jthread> workers;
    std::vector<cloud::worker_state> states;
    states.reserve(n);
    workers.reserve(n);
    for (unsigned int i = 0; i < n; ++i) {
        cloud::worker_state s;
        s.port = static_cast<std::uint16_t>(port);
        s.index = static_cast<int>(i);
        s.ready = &ready;
        s.bound_port = &bound_port;
        s.router = &router;
        states.push_back(std::move(s));
        workers.emplace_back([&state = states.back()]() { cloud::run_worker(state); });
    }

    while (!ready.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const std::uint16_t actual = bound_port.load(std::memory_order_acquire);
    std::fprintf(stdout, "scalable_app cloud: listening on 0.0.0.0:%u with %u worker(s) (SO_REUSEPORT)\n",
                 static_cast<unsigned>(actual), n);
    std::fflush(stdout);

    int sig = 0;
    ::sigwait(&mask, &sig);                       // wait for SIGINT/SIGTERM
    try {
        for (auto& s : states)
            if (s.engine)
                s.engine->stop();                 // main thread: wake epoll_wait, cancel pending waits
        for (auto& w : workers)
            if (w.joinable())
                w.join();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "scalable_app cloud: shutdown exception: %s\n", e.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "scalable_app cloud: shutdown exception (unknown)\n");
        return 1;
    }
    std::fprintf(stdout, "scalable_app cloud: shutdown complete (signal %d)\n", sig);
    return 0;
}
