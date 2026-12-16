// SPDX-License-Identifier: MIT
// libs/io/epoll/src/engine.cpp — EpollEngine reactor implementation (Wave 5.1).
//
// The ONLY translation unit in the whole tree where the IoEngine port is
// allowed to pull OS headers: <sys/epoll.h>, <sys/eventfd.h>, <sys/socket.h>,
// <unistd.h>. They never appear in taipan::core (libs/web_core) headers.

#include "taipan/io/epoll/engine.hpp"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <system_error>
#include <utility>

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

namespace taipan::io::epoll {
namespace {

[[noreturn]] void throw_system_error(const char* what, int err)
{
    throw std::system_error(std::error_code(err, std::generic_category()), what);
}

struct WaitReadable {
    EpollEngine* eng{};
    int fd{};
    std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);

    [[nodiscard]] bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) noexcept { eng->wait_event(fd, EPOLLIN, h, cancelled); }
    [[nodiscard]] bool await_resume() const noexcept { return cancelled->load(std::memory_order_acquire); }
};

struct WaitWritable {
    EpollEngine* eng{};
    int fd{};
    std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);

    [[nodiscard]] bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) noexcept { eng->wait_event(fd, EPOLLOUT, h, cancelled); }
    [[nodiscard]] bool await_resume() const noexcept { return cancelled->load(std::memory_order_acquire); }
};

} // namespace

EpollEngine::EpollEngine()
{
    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0)
        throw_system_error("epoll_create1", errno);

    event_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (event_fd_ < 0) {
        const int saved = errno;
        ::close(epoll_fd_);
        throw_system_error("eventfd", saved);
    }

    struct epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = event_fd_;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, event_fd_, &ev) < 0) {
        const int saved = errno;
        ::close(event_fd_);
        ::close(epoll_fd_);
        throw_system_error("epoll_ctl(event_fd)", saved);
    }
}

EpollEngine::~EpollEngine()
{
    cancel_all();
    drain_ready();
    if (event_fd_ >= 0)
        ::close(event_fd_);
    if (epoll_fd_ >= 0)
        ::close(epoll_fd_);
}

void EpollEngine::wake()
{
    if (event_fd_ < 0)
        return;
    const uint64_t v = 1;
    if (::write(event_fd_, &v, sizeof(v)) < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return; // best-effort wakeup; the loop's timeout also makes progress
    }
}

void EpollEngine::wait_event(int fd, uint32_t events, std::coroutine_handle<> h,
                             std::shared_ptr<std::atomic<bool>> cancelled)
{
    std::lock_guard lock(mutex_);
    waits_[fd].push_back(WaitEntry{h, std::move(cancelled), events});
    arm_noexcept(fd, events);
}

void EpollEngine::arm_noexcept(int fd, uint32_t events) noexcept
{
    struct epoll_event ev{};
    ev.events = events; // level-triggered: no event loss on concurrent waiters
    ev.data.fd = fd;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) == 0)
        return;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ev) == 0)
        return;
    // fd is closed or otherwise unusable: mark pending waiters cancelled so
    // they resume with ECANCELED instead of leaking a suspended frame.
    auto it = waits_.find(fd);
    if (it != waits_.end()) {
        for (auto& w : it->second)
            if (w.cancelled)
                w.cancelled->store(true, std::memory_order_release);
    }
}

void EpollEngine::drain_ready()
{
    std::vector<std::coroutine_handle<>> snapshot;
    {
        std::lock_guard lock(mutex_);
        snapshot = std::move(ready_);
        ready_.clear();
    }
    for (auto h : snapshot)
        if (h)
            h.resume();
}

void EpollEngine::cancel_all()
{
    std::vector<WaitEntry> snapshot;
    {
        std::lock_guard lock(mutex_);
        for (auto& [fd, entries] : waits_)
            for (auto& w : entries)
                snapshot.push_back(std::move(w));
        waits_.clear();
    }
    for (auto& w : snapshot) {
        if (w.cancelled)
            w.cancelled->store(true, std::memory_order_release);
        if (w.handle)
            w.handle.resume();
    }
}

auto EpollEngine::async_read(int fd, std::span<std::byte> buf)
    -> taipan::core::Task<std::expected<std::size_t, std::error_code>>
{
    for (;;) {
        if (co_await WaitReadable{this, fd})
            co_return std::unexpected(std::error_code(ECANCELED, std::generic_category()));
        const auto r = ::read(fd, buf.data(), buf.size());
        if (r >= 0)
            co_return static_cast<std::size_t>(r);
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            continue; // spurious wakeup: re-register and wait for the next edge
        co_return std::unexpected(std::error_code(errno, std::generic_category()));
    }
}

auto EpollEngine::async_write(int fd, std::span<const std::byte> buf)
    -> taipan::core::Task<std::expected<std::size_t, std::error_code>>
{
    std::size_t written = 0;
    while (written < buf.size()) {
        if (co_await WaitWritable{this, fd})
            co_return std::unexpected(std::error_code(ECANCELED, std::generic_category()));
        const auto r = ::send(fd, buf.data() + written, buf.size() - written, MSG_NOSIGNAL);
        if (r >= 0) {
            written += static_cast<std::size_t>(r);
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            continue; // spurious wakeup: wait for the next writability edge
        co_return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    co_return written;
}

auto EpollEngine::async_accept(int listen_fd)
    -> taipan::core::Task<std::expected<int, std::error_code>>
{
    for (;;) {
        if (co_await WaitReadable{this, listen_fd})
            co_return std::unexpected(std::error_code(ECANCELED, std::generic_category()));
        const auto fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd >= 0)
            co_return fd;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            continue; // spurious wakeup
        co_return std::unexpected(std::error_code(errno, std::generic_category()));
    }
}

void EpollEngine::schedule(std::coroutine_handle<> h)
{
    if (!h)
        return;
    {
        std::lock_guard lock(mutex_);
        ready_.push_back(h);
    }
    wake();
}

void EpollEngine::run()
{
    constexpr int max_events = 128;
    struct epoll_event events[max_events];
    for (;;) {
        drain_ready();
        if (stopped_.load(std::memory_order_acquire))
            break;
        const int n = ::epoll_wait(epoll_fd_, events, max_events, 5);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        for (int i = 0; i < n; ++i) {
            if (events[i].data.fd == event_fd_) {
                uint64_t v{};
                while (::read(event_fd_, &v, sizeof(v)) > 0) {}
                continue;
            }
            const int fd = events[i].data.fd;
            (void)::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr); // best-effort: drop interest once fired
            std::fprintf(stderr, "[run] event fd=%d pending=%zu\n", fd, waits_.count(fd));
            std::vector<WaitEntry> snapshot;
            {
                std::lock_guard lock(mutex_);
                auto it = waits_.find(fd);
                if (it == waits_.end())
                    continue;
                snapshot = std::move(it->second);
                waits_.erase(it);
            }
            for (auto& w : snapshot)
                if (w.handle)
                    w.handle.resume();
        }
    }
    drain_ready();
    cancel_all();
}

void EpollEngine::stop()
{
    stopped_.store(true, std::memory_order_release);
    wake();
}

void EpollEngine::cancel_fd(int fd)
{
    std::vector<WaitEntry> snapshot;
    {
        std::lock_guard lock(mutex_);
        auto it = waits_.find(fd);
        if (it != waits_.end()) {
            snapshot = std::move(it->second);
            waits_.erase(it);
        }
    }
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr); // best-effort; fd may already be closed
    std::fflush(stderr);
    // Resume waiters through the reactor's ready queue: a waiter handle must
    // not be resumed inline from a foreign thread (its frame may belong to the
    // run() thread's coroutine stack chain). The cancellation flag is visible
    // to await_resume before the handle is re-scheduled below.
    for (auto& w : snapshot) {
        if (w.cancelled)
            w.cancelled->store(true, std::memory_order_release);
        schedule(w.handle);
    }
}

} // namespace taipan::io::epoll