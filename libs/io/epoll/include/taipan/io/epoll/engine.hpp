// SPDX-License-Identifier: MIT
// libs/io/epoll — EpollEngine reactor (Wave 5.1).
//
// Concrete adapter for the taipan::core::IoEngine port on Linux: epoll_create1
// + eventfd wakeups for schedule()/stop() + per-fd wait cancellation. All OS
// headers (<sys/epoll.h>, <sys/eventfd.h>, <sys/socket.h>, <unistd.h>) live
// ONLY in this module (src/engine.cpp); the public header only exposes the
// taipan::core::IoEngine interface and a plain int fd vocabulary.

#ifndef TAIPAN_IO_EPOLL_ENGINE_HPP
#define TAIPAN_IO_EPOLL_ENGINE_HPP

#include "taipan/core/io_engine.hpp"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace taipan::io::epoll {

// Non-blocking epoll(7) + eventfd reactor implementing the IoEngine port.
//
// * async_* operations are coroutine bodies (Task-returning) that co_await a
//   readiness wait (level-triggered EPOLLIN/EPOLLOUT interest registered with
//   epoll_ctl, no event loss) and then perform the non-blocking syscall.
// * schedule() enqueues a coroutine handle into the ready queue and wakes the
//   loop through the eventfd.
// * stop() flips an atomic flag and wakes epoll_wait; the run() thread drains
//   the ready queue and cancels every pending wait (no leak under ASan/UBSan).
// * cancel_fd(fd) marks every coroutine waiting on `fd` as cancelled (they
//   resume with std::error_code(ECANCELED)) and drops the fd from epoll.
class EpollEngine final : public taipan::core::IoEngine {
  public:
    EpollEngine();
    ~EpollEngine() override;

    EpollEngine(const EpollEngine&) = delete;
    EpollEngine& operator=(const EpollEngine&) = delete;
    EpollEngine(EpollEngine&&) = delete;
    EpollEngine& operator=(EpollEngine&&) = delete;

    [[nodiscard]] auto async_read(int fd, std::span<std::byte> buf)
        -> taipan::core::Task<std::expected<std::size_t, std::error_code>> override;

    [[nodiscard]] auto async_write(int fd, std::span<const std::byte> buf)
        -> taipan::core::Task<std::expected<std::size_t, std::error_code>> override;

    [[nodiscard]] auto async_accept(int listen_fd)
        -> taipan::core::Task<std::expected<int, std::error_code>> override;

    void schedule(std::coroutine_handle<> h) override;
    void run() override;
    void stop() override;
    void cancel_fd(int fd) override;

    // Readiness registration used by the per-operation awaitables (engine.cpp).
    void wait_event(int fd, uint32_t events, std::coroutine_handle<> h,
                    std::shared_ptr<std::atomic<bool>> cancelled);

  private:
    struct WaitEntry {
        std::coroutine_handle<> handle{};
        std::shared_ptr<std::atomic<bool>> cancelled;
        uint32_t events{};
    };

    int epoll_fd_{-1};
    int event_fd_{-1};
    std::atomic<bool> stopped_{false};

    mutable std::mutex mutex_;
    std::vector<std::coroutine_handle<>> ready_;
    std::map<int, std::vector<WaitEntry>> waits_;

    void wake();
    void arm_noexcept(int fd, uint32_t events) noexcept;
    void drain_ready();
    void cancel_all();
};

} // namespace taipan::io::epoll

#endif // TAIPAN_IO_EPOLL_ENGINE_HPP