// SPDX-License-Identifier: MIT
// libs/io/epoll/tests/test_epoll_engine.cpp — Wave 5.1 unit/integration tests.
//
// Drives EpollEngine against real fds: socketpair chunks+EOF, a local TCP echo
// server with parallel client coroutines, cancel_fd and cross-thread stop(),
// plus schedule(). POSIX socket/epoll headers appear ONLY in this adapter test
// layer; taipan::core stays sterile (enforced by sterile_io_engine_header.cpp).

#include "taipan/core/io_engine.hpp"
#include "taipan/io/epoll/engine.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <gtest/gtest.h>

namespace core = taipan::core;
namespace epoll = taipan::io::epoll;

using namespace std::chrono_literals;

// --- socket helpers (raw POSIX; this TU is the adapter test layer) -----------

class Fd {
  public:
    Fd() noexcept = default;
    explicit Fd(int fd) noexcept : fd_{fd} {}
    ~Fd() noexcept { if (fd_ >= 0) ::close(fd_); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd_{std::exchange(other.fd_, -1)} {}
    auto operator=(Fd&& other) noexcept -> Fd&
    {
        if (this != &other) { if (fd_ >= 0) ::close(fd_); fd_ = std::exchange(other.fd_, -1); }
        return *this;
    }
    [[nodiscard]] auto get() const noexcept -> int { return fd_; }
    auto reset(int fd) noexcept -> void { if (fd_ >= 0) ::close(fd_); fd_ = fd; }

  private:
    int fd_{-1};
};

static auto make_socketpair() -> std::pair<Fd, Fd>
{
    int sv[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) < 0)
        throw std::runtime_error("socketpair failed");
    return {Fd{sv[0]}, Fd{sv[1]}};
}

static auto dial(std::uint16_t port) -> Fd
{
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        throw std::runtime_error("dial: socket() failed");
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        throw std::runtime_error("dial: connect() failed");
    }
    return Fd{fd};
}

static void send_all(int fd, std::string_view data) noexcept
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

static auto recv_all(int fd, std::chrono::milliseconds timeout) -> std::string
{
    struct timeval tv {};
    tv.tv_sec = static_cast<time_t>(timeout.count() / 1000);
    tv.tv_usec = static_cast<suseconds_t>((timeout.count() % 1000) * 1000);
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::string out;
    char buf[4096];
    for (;;) {
        const auto r = ::recv(fd, buf, sizeof(buf), 0);
        if (r <= 0) break;
        out.append(buf, static_cast<std::size_t>(r));
    }
    return out;
}

// --- TU-scope coroutine actors (frames heap-allocated per invocation) -------

struct TickState {
    std::atomic<int>* flag{};
    epoll::EpollEngine* engine{};
};

static auto tick_actor(TickState* st) -> core::Task<void>
{
    st->flag->store(1, std::memory_order_release);
    co_return;
}

struct RwState {
    Fd a;
    Fd b;
    Fd c;
    Fd d;
    epoll::EpollEngine* engine{};
    std::atomic<bool>* done{};
    std::expected<std::size_t, std::error_code>* first_read{};
    std::expected<std::size_t, std::error_code>* eof_read{};
    std::expected<std::size_t, std::error_code>* written{};
};

static auto rw_actor(RwState* st) -> core::Task<void>
{
    std::byte buf[1024];
    auto r1 = co_await st->engine->async_read(st->b.get(), std::span{buf});
    EXPECT_TRUE(r1.has_value());
    *st->first_read = r1;

    auto r2 = co_await st->engine->async_read(st->b.get(), std::span{buf});
    EXPECT_TRUE(r2.has_value());
    EXPECT_EQ(r2.value(), 0u); // EOF: peer shut its write side
    *st->eof_read = r2;

    const std::byte out[16]{};
    auto w = co_await st->engine->async_write(st->c.get(), std::span{out});
    EXPECT_TRUE(w.has_value());
    EXPECT_EQ(w.value(), 16u);
    *st->written = w;

    st->done->store(true, std::memory_order_release);
    co_return;
}

struct EchoSlot {
    Fd fd;
    bool done{false};
};

struct EchoState {
    epoll::EpollEngine* engine{};
    std::atomic<int>* accepted{};
    std::atomic<int>* echoes_done{};
    int listen_fd{-1};
    std::vector<std::unique_ptr<EchoSlot>>* slots{};
    std::vector<core::Task<void>> client_tasks; // outlives echo_acceptor: owned by the test body
};

static auto echo_actor(EchoState* st, EchoSlot* slot) -> core::Task<void>
{
    std::byte buf[4096];
    for (;;) {
        auto r = co_await st->engine->async_read(slot->fd.get(), std::span{buf});
        EXPECT_TRUE(r.has_value());
        if (!r.has_value() || r.value() == 0)
            break;
        auto chunk = std::span<const std::byte>{buf}.first(r.value());
        auto w = co_await st->engine->async_write(slot->fd.get(), chunk);
        EXPECT_TRUE(w.has_value());
    }
    slot->done = true;
    st->echoes_done->fetch_add(1, std::memory_order_release);
    co_return;
}

static auto echo_acceptor(EchoState* st) -> core::Task<void>
{
    for (int i = 0; i < 4; ++i) {
        auto a = co_await st->engine->async_accept(st->listen_fd);
        if (!a.has_value())
            break;
        auto slot = std::make_unique<EchoSlot>();
        slot->fd.reset(a.value());
        auto* ptr = slot.get();
        st->slots->push_back(std::move(slot));
        auto task = echo_actor(st, ptr);
        st->engine->schedule(task.native_handle());
        st->client_tasks.push_back(std::move(task));
        st->accepted->fetch_add(1, std::memory_order_release);
    }
    co_return;
}

struct CancelState {
    epoll::EpollEngine* engine{};
    Fd a;
    Fd b;
    std::atomic<bool>* completed{};
    std::expected<std::size_t, std::error_code>* result{};
};

static auto cancel_reader(CancelState* st) -> core::Task<void>
{
    std::byte buf[16];
    auto r = co_await st->engine->async_read(st->b.get(), std::span{buf});
    *st->result = r;
    st->completed->store(true, std::memory_order_release);
    co_return;
}

struct StopState {
    epoll::EpollEngine* engine{};
    Fd a;
    Fd b;
    std::atomic<int>* resumed{};
};

static auto stop_waiter(StopState* st) -> core::Task<void>
{
    std::byte buf[16];
    auto r = co_await st->engine->async_read(st->b.get(), std::span{buf});
    if (!r.has_value() && r.error().value() == ECANCELED)
        st->resumed->store(1, std::memory_order_release);
    co_return;
}

struct WriteState {
    epoll::EpollEngine* engine{};
    Fd a;
    Fd b;
    std::atomic<bool>* sent{};
};

static auto write_writer(WriteState* st) -> core::Task<void>
{
    const std::byte out[16]{};
    auto w = co_await st->engine->async_write(st->a.get(), std::span{out});
    EXPECT_TRUE(w.has_value());
    EXPECT_EQ(w.value(), 16u);
    st->sent->store(true, std::memory_order_release);
    co_return;
}

// --- schedule() from outside the loop resumes a coroutine ---------------------

TEST(EpollEngine, ScheduleResumesCoroutine)
{
    epoll::EpollEngine engine;
    std::atomic<int> flag{0};
    TickState st{&flag, &engine};

    auto tick = tick_actor(&st);
    std::jthread runner([&] { engine.run(); });

    engine.schedule(tick.native_handle());

    while (flag.load(std::memory_order_acquire) == 0)
        std::this_thread::sleep_for(2ms);

    engine.stop();
    runner.join();

    EXPECT_EQ(flag.load(std::memory_order_acquire), 1);
}

// --- async_read / async_write over socketpair: chunks + EOF ------------------

TEST(EpollEngine, SocketpairReadChunksAndEof)
{
    auto [a, b] = make_socketpair(); // writes to a readable from b
    auto [c, d] = make_socketpair(); // writes to c readable from d

    epoll::EpollEngine engine;
    std::atomic<bool> done{false};
    std::expected<std::size_t, std::error_code> first_read;
    std::expected<std::size_t, std::error_code> eof_read;
    std::expected<std::size_t, std::error_code> written;
    RwState st{std::move(a), std::move(b), std::move(c), std::move(d), &engine, &done, &first_read, &eof_read, &written};

    auto worker = rw_actor(&st);
    engine.schedule(worker.native_handle());
    std::jthread runner([&] { engine.run(); });

    // Give the loop time to suspend the reader on `b`.
    std::this_thread::sleep_for(20ms);
    send_all(st.a.get(), "xyz");
    std::this_thread::sleep_for(30ms); // let the first read complete
    ::shutdown(st.a.get(), SHUT_WR);   // b observes EOF on the next read

    while (!done.load(std::memory_order_acquire))
        std::this_thread::sleep_for(2ms);

    engine.stop();
    runner.join();

    EXPECT_TRUE(first_read.has_value());
    EXPECT_EQ(first_read.value(), 3u);
    EXPECT_TRUE(eof_read.has_value());
    EXPECT_EQ(eof_read.value(), 0u);
    EXPECT_TRUE(written.has_value());
    EXPECT_EQ(written.value(), 16u);
    EXPECT_EQ(recv_all(st.d.get(), 250ms).size(), 16u);
}

// --- local TCP echo server + several parallel client coroutines --------------

TEST(EpollEngine, TcpEchoServerParallelClients)
{
    Fd listen_fd{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    ASSERT_GE(listen_fd.get(), 0);

    int one = 1;
    ::setsockopt(listen_fd.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    ASSERT_EQ(::bind(listen_fd.get(), reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)), 0);
    ASSERT_EQ(::listen(listen_fd.get(), 8), 0);

    socklen_t addr_len = sizeof(addr);
    ASSERT_EQ(::getsockname(listen_fd.get(), reinterpret_cast<struct sockaddr*>(&addr), &addr_len), 0);
    const std::uint16_t port = ::ntohs(addr.sin_port);

    epoll::EpollEngine engine;
    std::atomic<int> accepted{0};
    std::atomic<int> echoes_done{0};
    std::vector<std::unique_ptr<EchoSlot>> slots;
    EchoState est{&engine, &accepted, &echoes_done, listen_fd.get(), &slots};

    auto acceptor = echo_acceptor(&est);
    engine.schedule(acceptor.native_handle());

    std::jthread runner([&] { engine.run(); });

    for (int i = 0; i < 4; ++i) {
        auto c = dial(port);
        send_all(c.get(), std::string{"hello-"} + std::to_string(i));
        const auto echo = recv_all(c.get(), 250ms);
        EXPECT_EQ(echo, std::string{"hello-"} + std::to_string(i));
        c.reset(-1); // closing the client makes the server-side handler hit EOF
    }

    while (echoes_done.load(std::memory_order_acquire) < 4)
        std::this_thread::sleep_for(2ms);

    engine.stop();
    runner.join();

    EXPECT_EQ(accepted.load(std::memory_order_acquire), 4);
    EXPECT_EQ(echoes_done.load(std::memory_order_acquire), 4);
}

// --- cancel_fd: a suspended waiter resumes with ECANCELED --------------------

TEST(EpollEngine, CancelFdResumesWaiterWithEcanceled)
{
    auto [a, b] = make_socketpair();

    epoll::EpollEngine engine;
    std::atomic<bool> completed{false};
    std::expected<std::size_t, std::error_code> result;
    CancelState st{&engine, std::move(a), std::move(b), &completed, &result};

    auto reader = cancel_reader(&st);
    engine.schedule(reader.native_handle());
    std::jthread runner([&] { engine.run(); });

    // Let the loop suspend the reader on `b` (nothing is readable).
    std::this_thread::sleep_for(20ms);
    engine.cancel_fd(st.b.get());

    while (!completed.load(std::memory_order_acquire))
        std::this_thread::sleep_for(2ms);

    engine.stop();
    runner.join();

    EXPECT_FALSE(result.has_value());
    EXPECT_EQ(result.error().value(), ECANCELED);
}

// --- stop() from another thread: run() returns, pending wait dies cleanly -----

TEST(EpollEngine, StopFromOtherThreadWakesRunAndCancelsPendingWait)
{
    auto [a, b] = make_socketpair();

    epoll::EpollEngine engine;
    std::atomic<int> resumed{0};
    StopState st{&engine, std::move(a), std::move(b), &resumed};

    auto waiter = stop_waiter(&st);
    engine.schedule(waiter.native_handle());
    std::jthread runner([&] { engine.run(); });

    std::this_thread::sleep_for(20ms);
    std::jthread stopper([&] { engine.stop(); });

    runner.join();
    stopper.join();

    // The pending reader must have been resumed with ECANCELED (no leak).
    EXPECT_EQ(resumed.load(std::memory_order_acquire), 1);
}

// --- async_write of a full buffer completes the whole payload -----------------

TEST(EpollEngine, AsyncWriteWholePayload)
{
    auto [a, b] = make_socketpair();

    epoll::EpollEngine engine;
    std::atomic<bool> sent{false};
    WriteState st{&engine, std::move(a), std::move(b), &sent};

    auto writer = write_writer(&st);
    engine.schedule(writer.native_handle());
    std::jthread runner([&] { engine.run(); });

    while (!sent.load(std::memory_order_acquire))
        std::this_thread::sleep_for(2ms);

    EXPECT_EQ(recv_all(st.b.get(), 250ms).size(), 16u);

    engine.stop();
    runner.join();
}