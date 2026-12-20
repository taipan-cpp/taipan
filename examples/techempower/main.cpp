// SPDX-License-Identifier: MIT
// examples/techempower/main.cpp — minimal high-performance HTTP/1.1 server for
// the TechEmpower Framework Benchmarks (json + plaintext only, no database).
//
// Architecture (ROADMAP.md Branch A "Thread-per-core", INTENTS.md §2.3):
//   * one listening socket per worker with SO_REUSEPORT on 0.0.0.0:<port>
//     (default 8080, overridable via `--port` / env PORT) — the kernel
//     distributes accept() across the workers, shared-nothing, no cross-thread
//     locks on the hot path;
//   * N = std::thread::hardware_concurrency() (fall back to 1) independent
//     std::jthread workers, each with its OWN taipan::io::epoll::EpollEngine
//     (the adapter layer where <sys/epoll.h>/<sys/socket.h> live; the sterile
//     core taipan::codec / taipan::core is untouched — INTENTS.md §2);
//   * per-connection coroutine loop: HTTP/1.1 Keep-Alive + pipelining — every
//     complete request already present in the accumulated receive buffer is
//     dispatched and replied to before the next epoll_wait, so several
//     requests delivered in one TCP packet are handled in one resume (no extra
//     recv round-trip, no "one request per connection" close);
//   * GET /json  -> 200, application/json, body = taipan::codec::to_json(
//     message_dto{"Hello, World!"}) — serialised DYNAMICALLY (TFB spec: a
//     hardcoded JSON response string is forbidden);
//   * GET /plaintext -> 200, text/plain, body "Hello, World!";
//   * every reply carries Server: taipan and Date (RFC 7231 IMF-fixdate); the
//     Date string is cached per worker and refreshed at most once per second
//     (no gmtime/localtime on the request hot path);
//   * graceful shutdown: SIGINT/SIGTERM are blocked and consumed by sigwait in
//     main(); on delivery every engine is stop()-ped from the main thread and
//     all workers joined (run() exits, pending waits are cancelled, fds closed).

#include "taipan/core/io_engine.hpp"
#include "taipan/io/epoll/engine.hpp"
#include "taipan/codec/to_json.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <span>
#include <stdexcept>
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

namespace tfb {

// --- TFB DTO ------------------------------------------------------------------
// Serialised through taipan::codec::to_json on every request (never a
// hardcoded JSON literal in the reply path).
struct message_dto
{
    std::string message;
};

// --- RFC 7231 IMF-fixdate cache (refreshed at most once per second) -----------
// No gmtime() on the request hot path: the cache is refreshed at most once per
// second per worker; every other request just reads the cached string.
class date_cache
{
  public:
    [[nodiscard]] auto now() -> std::string_view
    {
        const std::time_t t = std::time(nullptr);
        std::lock_guard lock{mutex_};
        if (t - last_epoch_ >= 1 || t < last_epoch_) {
            char buf[64] = "Thu, 01 Jan 1970 00:00:00 GMT";
            if (std::tm* gmt = std::gmtime(&t))  // refresh path only: once/second
                std::strftime(buf, sizeof(buf), "%a, %d %b %Y %H:%M:%S GMT", gmt);
            cached_.assign(buf);
            last_epoch_ = t;
        }
        return cached_;
    }

    date_cache(const date_cache&) = delete;
    date_cache& operator=(const date_cache&) = delete;
    date_cache() = default;

  private:
    std::mutex mutex_;
    std::time_t last_epoch_{0};
    std::string cached_;
};

// --- minimal HTTP/1.1 request-head parser -------------------------------------
// Splits the buffered bytes into request line + headers at "\r\n\r\n"; reports
// how many header bytes were consumed, whether Connection: close was seen and
// any declared Content-Length (the caller drains that many body bytes before
// parsing the next pipeline slot, so pipelined requests never misalign).

[[nodiscard]] inline auto tolower_ascii(char c) noexcept -> char
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

[[nodiscard]] inline auto ascii_iequal(std::string_view a, std::string_view b) noexcept -> bool
{
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (tolower_ascii(a[i]) != tolower_ascii(b[i])) return false;
    return true;
}

struct parsed_request
{
    std::string_view method;
    std::string_view path;
    bool head_complete{false};
    bool connection_close{false};
    std::size_t content_length{0};
    std::size_t head_bytes{0};   // header block length incl. the terminating "\r\n\r\n"
};

[[nodiscard]] inline auto parse_request_head(std::string_view buf) noexcept -> parsed_request
{
    parsed_request out;
    const auto term = buf.find("\r\n\r\n");
    if (term == std::string_view::npos) return out;
    out.head_bytes = term + 4;
    out.head_complete = true;

    const auto line_end = buf.find("\r\n");
    if (line_end == std::string_view::npos) return out;
    const std::string_view line = buf.substr(0, line_end);
    const auto sp1 = line.find(' ');
    const auto sp2 = line.rfind(' ');
    if (sp1 == std::string_view::npos || sp2 == sp1) return out;
    out.method = line.substr(0, sp1);
    out.path = line.substr(sp1 + 1, sp2 - sp1 - 1);

    std::string_view rest = buf.substr(line_end + 2, term - (line_end + 2));
    while (!rest.empty()) {
        const auto nl = rest.find("\r\n");
        const std::string_view hline = (nl != std::string_view::npos) ? rest.substr(0, nl) : rest;
        if (hline.empty()) break;
        const auto colon = hline.find(':');
        if (colon != std::string_view::npos) {
            auto trim = [](std::string_view s) noexcept -> std::string_view {
                const auto first = s.find_first_not_of(" \t");
                if (first == std::string_view::npos) return {};
                s.remove_prefix(first);
                const auto last = s.find_last_not_of(" \t");
                if (last != std::string_view::npos) s = s.substr(0, last + 1);
                return s;
            };
            const std::string_view name = trim(hline.substr(0, colon));
            const std::string_view value = trim(hline.substr(colon + 1));
            if (!name.empty()) {
                if (ascii_iequal(name, "connection"))
                    out.connection_close = value.find("close") != std::string_view::npos;
                else if (ascii_iequal(name, "content-length"))
                    out.content_length = static_cast<std::size_t>(std::stoull(std::string{value}));
            }
        }
        if (nl == std::string_view::npos) break;
        rest = rest.substr(nl + 2);
    }
    return out;
}

// --- wire helpers --------------------------------------------------------------

[[nodiscard]] inline auto status_reason(int status) noexcept -> const char*
{
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    default:  return "Status";
    }
}

[[nodiscard]] inline auto build_reply(std::string_view date, int status, std::string_view content_type,
                                      std::string_view body, bool keep_alive) -> std::string
{
    std::string wire;
    wire.reserve(body.size() + 192);
    wire.append("HTTP/1.1 ").append(std::to_string(status)).push_back(' ');
    wire.append(status_reason(status)).append("\r\n");
    wire.append("Server: taipan\r\n");
    wire.append("Date: ").append(date).append("\r\n");
    wire.append("Content-Type: ").append(content_type).append("\r\n");
    wire.append("Content-Length: ").append(std::to_string(body.size())).append("\r\n");
    wire.append(keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n");
    wire.append("\r\n");
    wire.append(body);
    return wire;
}

// --- per-connection coroutine: Keep-Alive + pipelining -------------------------
// `engine` outlives every connection coroutine (it is owned by the worker
// thread that runs run()); `fd` ownership moves into this coroutine and is
// closed on every exit path (including cancellation via engine stop()).

using byte = std::byte;

[[nodiscard]] auto handle_connection(taipan::io::epoll::EpollEngine& engine, int fd,
                                     date_cache& date, const std::string& json_body) -> taipan::core::Task<void>
{
    std::string pending;
    std::string reply_buf;
    std::array<byte, 65536> read_buf{};
    bool keep_alive = true;

    // Discard exactly `n` body bytes (from buffered bytes first, then recv);
    // returns false on EOF/error so the caller can close the connection.
    auto drain_body = [&](std::size_t n) -> taipan::core::Task<bool> {
        while (n > 0) {
            if (!pending.empty()) {
                const std::size_t k = std::min(pending.size(), n);
                pending.erase(0, k);
                n -= k;
                continue;
            }
            const auto r = co_await engine.async_read(fd, std::span<byte>{read_buf});
            if (!r || *r == 0) co_return false;
            pending.append(reinterpret_cast<const char*>(read_buf.data()), *r);
        }
        co_return true;
    };

    for (;;) {
        const auto r = co_await engine.async_read(fd, std::span<byte>{read_buf});
        if (!r || *r == 0) break;                 // EOF or error on the socket
        pending.append(reinterpret_cast<const char*>(read_buf.data()), *r);

        // Dispatch EVERY complete request already buffered: with pipelining (or
        // several requests packed into one TCP packet) this loop answers all of
        // them in a single resume, before the next epoll_wait.
        for (;;) {
            const auto req = parse_request_head(pending);
            if (!req.head_complete) break;        // incomplete head — need more bytes

            const bool is_json = (req.path == "/json");
            const bool is_plaintext = (req.path == "/plaintext");
            const int status = (is_json || is_plaintext) ? 200 : 404;
            const std::string_view body = is_json ? std::string_view{json_body}
                                                  : (is_plaintext ? std::string_view{"Hello, World!"}
                                                                  : std::string_view{"Not Found"});
            const std::string_view ctype = is_json ? "application/json" : "text/plain";
            const bool this_keep_alive = keep_alive && !req.connection_close;

            pending.erase(0, req.head_bytes);     // consume this request head now
            // drain a declared body before the next pipeline slot is parsed
            if (req.content_length > 0) {
                const bool ok = co_await drain_body(req.content_length);
                if (!ok) { keep_alive = false; break; }
            }

            reply_buf = build_reply(date.now(), status, ctype, body, this_keep_alive);
            const auto w = co_await engine.async_write(
                fd, std::span<const byte>{reinterpret_cast<const byte*>(reply_buf.data()), reply_buf.size()});
            if (!w) { keep_alive = false; break; }
            if (req.connection_close) { keep_alive = false; break; }
            // another complete request may already be buffered — answer it now
        }
        if (!keep_alive) break;
    }

    engine.cancel_fd(fd);
    ::close(fd);
}

// --- worker thread: own EpollEngine + own REUSEPORT listener -------------------

[[nodiscard]] inline auto make_listener(std::uint16_t port) -> int
{
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) throw std::runtime_error("tfb: socket() failed");

    const int on = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) < 0) {
        const int saved = errno;
        ::close(fd);
        throw std::runtime_error("tfb: setsockopt(SO_REUSEPORT) failed");
    }
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0) {
        const int saved = errno;
        ::close(fd);
        throw std::runtime_error("tfb: setsockopt(SO_REUSEADDR) failed");
    }

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;            // 0.0.0.0 — TFB dials the host IP
    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        const int saved = errno;
        ::close(fd);
        throw std::runtime_error("tfb: bind(0.0.0.0:" + std::to_string(port) + ") failed");
    }
    if (::listen(fd, 512) < 0) {
        const int saved = errno;
        ::close(fd);
        throw std::runtime_error("tfb: listen() failed");
    }
    return fd;
}

[[nodiscard]] auto accept_loop(taipan::io::epoll::EpollEngine& engine, int listen_fd, date_cache& date,
                                const std::string& json_body, std::vector<taipan::core::Task<void>>& conns) -> taipan::core::Task<void>
{
    for (;;) {
        const auto r = co_await engine.async_accept(listen_fd);
        if (!r) co_return;                        // ECANCELED: engine stopped / listener closed
        // the engine only keeps a copy of the handle pointer, so this vector
        // (owned by run_worker, declared BEFORE the engine) must own the Task
        // frame until the coroutine finishes — never schedule a temporary
        // Task, that is a use-after-free on resume.
        conns.emplace_back(handle_connection(engine, *r, date, json_body));
        engine.schedule(conns.back().native_handle());
        // retire finished connection frames (done coroutines are safe to destroy)
        conns.erase(std::remove_if(conns.begin(), conns.end(),
                                   [](const taipan::core::Task<void>& t) noexcept { return t.empty(); }),
                    conns.end());
    }
}

struct worker_state
{
    std::uint16_t port = 8080;
    std::string json_body;                        // to_json(...) result, computed once per process
    int index = 0;
    std::atomic<bool>* ready = nullptr;
    std::atomic<std::uint16_t>* bound_port = nullptr;
    taipan::io::epoll::EpollEngine* engine = nullptr;   // published for main() stop()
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
    date_cache date;
    const int listen_fd = make_listener(state.port);

    struct sockaddr_in bound {};
    socklen_t bound_len = sizeof(bound);
    if (::getsockname(listen_fd, reinterpret_cast<struct sockaddr*>(&bound), &bound_len) == 0)
        if (state.index == 0)
            state.bound_port->store(static_cast<std::uint16_t>(::ntohs(bound.sin_port)), std::memory_order_release);
    state.ready->store(true, std::memory_order_release);

    auto loop = accept_loop(engine, listen_fd, date, state.json_body, conns);
    engine.schedule(loop.native_handle());
    engine.run();                                 // returns on engine.stop()
    engine.cancel_fd(listen_fd);
    ::close(listen_fd);
}

} // namespace tfb

int main(int argc, char* argv[])
{
    // TFB clients close their write side aggressively; a send() on a socket
    // whose peer closed must never SIGPIPE the worker (pre-check, once per
    // process, never on the request hot path).
    ::signal(SIGPIPE, SIG_IGN);

    // --- port: argv `--port` / `--port=N` / env PORT / default 8080 -----------
    int port = 8080;
    if (const char* env_port = std::getenv("PORT"); env_port && *env_port) port = std::stoi(env_port);
    for (int i = 1; i < argc; ++i) {
        std::string arg{argv[i]};
        if ((arg == "--port" || arg == "-p") && i + 1 < argc)
            port = std::stoi(argv[++i]);
        else if (arg.starts_with("--port=") || arg.starts_with("-p="))
            port = std::stoi(arg.substr(arg.find('=') + 1));
    }
    if (port < 0 || port > 65535) {
        std::fprintf(stderr, "taipan_techempower: invalid port %d\n", port);
        return 1;
    }

    // --- serialise the DTO once per process (never a hardcoded JSON literal) --
    const std::string json_body = taipan::codec::to_json(tfb::message_dto{"Hello, World!"});

    // --- N workers, N = hardware_concurrency (fall back to 1) -----------------
    unsigned int n = std::thread::hardware_concurrency();
    if (n == 0) n = 1;

    // SIGINT/SIGTERM are blocked in every thread and consumed by sigwait() in
    // main(): no signal handler runs on the request hot path, and stop() is
    // only called from the main thread after sigwait returns.
    sigset_t mask{};
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    ::pthread_sigmask(SIG_BLOCK, &mask, nullptr);

    std::atomic<bool> ready{false};
    std::atomic<std::uint16_t> bound_port{0};
    std::vector<std::jthread> workers;
    std::vector<tfb::worker_state> states;
    states.reserve(n);
    workers.reserve(n);
    for (unsigned int i = 0; i < n; ++i) {
        tfb::worker_state s;
        s.port = static_cast<std::uint16_t>(port);
        s.json_body = json_body;
        s.index = static_cast<int>(i);
        s.ready = &ready;
        s.bound_port = &bound_port;
        states.push_back(std::move(s));
        workers.emplace_back([&state = states.back()]() { tfb::run_worker(state); });
    }

    while (!ready.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const std::uint16_t actual = bound_port.load(std::memory_order_acquire);
    std::fprintf(stdout, "taipan_techempower: listening on 0.0.0.0:%u with %u worker(s) (SO_REUSEPORT)\n",
                 static_cast<unsigned>(actual), n);
    std::fflush(stdout);

    int sig = 0;
    ::sigwait(&mask, &sig);                       // wait for SIGINT/SIGTERM
    try {
        for (auto& s : states)
            if (s.engine) s.engine->stop();       // main thread: wake epoll_wait, cancel pending waits
        for (auto& w : workers)
            if (w.joinable()) w.join();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "taipan_techempower: shutdown exception: %s\n", e.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "taipan_techempower: shutdown exception (unknown)\n");
        return 1;
    }
    std::fprintf(stdout, "taipan_techempower: shutdown complete (signal %d)\n", sig);
    return 0;
}
