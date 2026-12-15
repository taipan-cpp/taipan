// SPDX-License-Identifier: MIT
// libs/stream_codec — minimal C++20 coroutine `Generator<T>` used both as the
// chunk input of json_lexer (`Generator<std::span<const char>>`) and as its
// event output (`Generator<JsonEvent>`).
//
// Dependency-free (no <ranges> machinery, no networking headers).

#ifndef CPP26_STREAM_CODEC_GENERATOR_HPP
#define CPP26_STREAM_CODEC_GENERATOR_HPP

#include <coroutine>
#include <cstddef>
#include <iterator>
#include <type_traits>
#include <utility>

namespace cpp26_stream::codec {

template <typename T>
class Generator {
  public:
    struct promise_type {
        using value_type = std::remove_cvref_t<T>;

        auto get_return_object() noexcept -> Generator { return Generator{Handle::from_promise(*this)}; }
        auto initial_suspend() noexcept { return std::suspend_always{}; }
        auto final_suspend() noexcept { return std::suspend_always{}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}

        auto yield_value(value_type&& value) noexcept
        {
            current = std::addressof(value);
            return std::suspend_always{};
        }
        auto yield_value(const value_type& value) noexcept
        {
            current = std::addressof(value);
            return std::suspend_always{};
        }

        const value_type* current{nullptr};
    };

  private:
    using Handle = std::coroutine_handle<promise_type>;
    explicit Generator(Handle h) noexcept : handle_{h} {}

  public:
    Generator() noexcept = default;
    Generator(const Generator&) = delete;
    Generator(Generator&& other) noexcept : handle_{std::exchange(other.handle_, {})} {}
    ~Generator() { if (handle_) handle_.destroy(); }
    Generator& operator=(const Generator&) = delete;
    Generator& operator=(Generator&& other) noexcept
    {
        if (this != &other) { if (handle_) handle_.destroy(); handle_ = std::exchange(other.handle_, {}); }
        return *this;
    }

    class iterator {
      public:
        using iterator_category = std::input_iterator_tag;
        using value_type = typename promise_type::value_type;
        using difference_type = std::ptrdiff_t;
        using pointer = const value_type*;
        using reference = const value_type&;

        iterator() noexcept = default;
        explicit iterator(Handle h) noexcept : handle_{h}
        {
            if (handle_ && !handle_.done()) handle_.resume();
            if (handle_ && handle_.done()) handle_ = {};
        }

        auto operator*() const noexcept -> reference
        {
            static constexpr value_type empty{};
            if (!handle_) return empty;
            return *handle_.promise().current;
        }
        auto operator->() const noexcept -> pointer { return &**this; }

        auto operator++() -> iterator&
        {
            if (handle_ && !handle_.done()) handle_.resume();
            if (handle_ && handle_.done()) handle_ = {};
            return *this;
        }

        friend bool operator==(const iterator& a, const iterator& b) noexcept
        {
            if (!a.handle_ && !b.handle_) return true;
            if (!a.handle_ || !b.handle_) return false;
            return a.handle_ == b.handle_;
        }
        friend bool operator!=(const iterator& a, const iterator& b) noexcept { return !(a == b); }

      private:
        Handle handle_{};
    };

    auto begin() -> iterator { return iterator{handle_}; }
    auto end() -> iterator { return iterator{}; }

    [[nodiscard]] bool empty() const noexcept { return !handle_ || handle_.done(); }

  private:
    Handle handle_{};
};

} // namespace cpp26_stream::codec

#endif // CPP26_STREAM_CODEC_GENERATOR_HPP
