// SPDX-License-Identifier: MIT
// libs/web_core — IoEngine port (INTENTS.md §2, Generic Subdomain).
//
// Abstract reactor port: async_read / async_write / async_accept over plain
// int file descriptors + schedule() / run() / stop() / cancel_fd() lifecycle.
// This header is STERILE: it contains no OS headers (<sys/epoll.h>,
// <sys/socket.h>, <unistd.h>) and no OS-dependent types — only <coroutine>,
// <span>, <expected>, <system_error>. Concrete reactors (taipan::io::epoll,
// future taipan::io::uring) live in libs/io/* and include the OS headers.

#ifndef TAIPAN_CORE_IO_ENGINE_HPP
#define TAIPAN_CORE_IO_ENGINE_HPP

#include <coroutine>
#include <cstddef>
#include <expected>
#include <memory>
#include <span>
#include <system_error>
#include <utility>

namespace taipan::core {

// --- Task<T>: lightweight coroutine handle / awaitable -----------------------
//
// `Task<T>` is returned by the port's coroutine operations (async_read &c.).
// It is a proper coroutine type (initial_suspend = suspend_always → lazy;
// final_suspend performs a symmetric transfer to the awaiting coroutine) and
// is also awaitable itself, so an engine method is either a coroutine body
// (`auto async_read(...) -> Task<...> { ... co_return r; }`) or a plain
// function returning a Task constructed from a concrete awaitable — both work
// without leaking any OS type into the generic subdomain.

template <typename T>
class Task {
  public:
    struct promise_type {
        T value{};
        std::coroutine_handle<> continuation{};

        auto get_return_object() noexcept -> Task { return Task{Handle::from_promise(*this)}; }
        auto initial_suspend() noexcept { return std::suspend_always{}; }

        struct FinalAwaiter {
            promise_type* self{};
            [[nodiscard]] bool await_ready() const noexcept { return false; }
            [[nodiscard]] auto await_suspend(std::coroutine_handle<>) noexcept -> std::coroutine_handle<>
            {
                return self->continuation ? self->continuation : std::noop_coroutine();
            }
            void await_resume() noexcept {}
        };
        auto final_suspend() noexcept { return FinalAwaiter{this}; }

        void return_value(T v) noexcept { value = std::move(v); }
        void unhandled_exception() noexcept {}
    };

  private:
    using Handle = std::coroutine_handle<promise_type>;
    explicit Task(Handle h) noexcept : handle_{h} {}

  public:
    Task() noexcept = default;
    Task(const Task&) = delete;
    Task(Task&& other) noexcept : handle_{std::exchange(other.handle_, {})} {}
    ~Task() { if (handle_) handle_.destroy(); }
    Task& operator=(const Task&) = delete;
    Task& operator=(Task&& other) noexcept
    {
        if (this != &other) { if (handle_) handle_.destroy(); handle_ = std::exchange(other.handle_, {}); }
        return *this;
    }

    [[nodiscard]] bool await_ready() const noexcept { return !handle_ || handle_.done(); }

    [[nodiscard]] auto await_suspend(std::coroutine_handle<> caller) noexcept -> std::coroutine_handle<>
    {
        handle_.promise().continuation = caller;
        return handle_; // symmetric transfer: launch the coroutine body now
    }

    [[nodiscard]] auto await_resume() noexcept -> T { return std::move(handle_.promise().value); }

    [[nodiscard]] auto native_handle() noexcept -> std::coroutine_handle<> { return handle_; }
    [[nodiscard]] bool empty() const noexcept { return !handle_; }

  private:
    Handle handle_{};
};

template <>
class Task<void> {
  public:
    struct promise_type {
        std::coroutine_handle<> continuation{};

        auto get_return_object() noexcept -> Task<void> { return Task<void>{Handle::from_promise(*this)}; }
        auto initial_suspend() noexcept { return std::suspend_always{}; }

        struct FinalAwaiter {
            promise_type* self{};
            [[nodiscard]] bool await_ready() const noexcept { return false; }
            [[nodiscard]] auto await_suspend(std::coroutine_handle<>) noexcept -> std::coroutine_handle<>
            {
                return self->continuation ? self->continuation : std::noop_coroutine();
            }
            void await_resume() noexcept {}
        };
        auto final_suspend() noexcept { return FinalAwaiter{this}; }

        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };

  private:
    using Handle = std::coroutine_handle<promise_type>;
    explicit Task(Handle h) noexcept : handle_{h} {}

  public:
    Task() noexcept = default;
    Task(const Task&) = delete;
    Task(Task&& other) noexcept : handle_{std::exchange(other.handle_, {})} {}
    ~Task() { if (handle_) handle_.destroy(); }
    Task& operator=(const Task&) = delete;
    Task& operator=(Task&& other) noexcept
    {
        if (this != &other) { if (handle_) handle_.destroy(); handle_ = std::exchange(other.handle_, {}); }
        return *this;
    }

    [[nodiscard]] bool await_ready() const noexcept { return !handle_ || handle_.done(); }

    [[nodiscard]] auto await_suspend(std::coroutine_handle<> caller) noexcept -> std::coroutine_handle<>
    {
        handle_.promise().continuation = caller;
        return handle_;
    }

    void await_resume() noexcept {}

    [[nodiscard]] auto native_handle() noexcept -> std::coroutine_handle<> { return handle_; }
    [[nodiscard]] bool empty() const noexcept { return !handle_; }

  private:
    Handle handle_{};
};

// --- IoEngine: abstract reactor port -----------------------------------------

class IoEngine {
  public:
    virtual ~IoEngine() = default;

    // Suspend until `fd` is readable; returns the number of bytes read
    // (0 == EOF when the peer closed its write side) or an error.
    virtual auto async_read(int fd, std::span<std::byte> buf)
        -> Task<std::expected<std::size_t, std::error_code>> = 0;

    // Suspend until `fd` is writable; writes the whole buffer (or an error).
    virtual auto async_write(int fd, std::span<const std::byte> buf)
        -> Task<std::expected<std::size_t, std::error_code>> = 0;

    // Suspend until a connection is pending on `listen_fd`; returns the new
    // accepted fd (non-blocking, close-on-exec) or an error.
    virtual auto async_accept(int listen_fd)
        -> Task<std::expected<int, std::error_code>> = 0;

    // Enqueue a coroutine handle into the reactor's ready queue (wakeup via
    // eventfd) — used to resume coroutines scheduled from other threads.
    virtual void schedule(std::coroutine_handle<> h) = 0;

    // Drive the event loop on the calling thread until stop().
    virtual void run() = 0;

    // Thread-safe request to exit run(); wakes epoll_wait via eventfd.
    virtual void stop() = 0;

    // Cancel every coroutine currently waiting on `fd` (resumes them with an
    // error) and removes `fd` from the reactor interest set. Does not close
    // the descriptor (ownership belongs to the caller).
    virtual void cancel_fd(int fd) = 0;
};

} // namespace taipan::core

#endif // TAIPAN_CORE_IO_ENGINE_HPP