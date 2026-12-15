// SPDX-License-Identifier: MIT
// libs/stream_codec — pull-based event stream with one-element push-back.
//
// Wraps a `Generator<JsonEvent>&` so the recursive mapper can `peek()` the
// next event without consuming it (needed for optional/null handling and for
// the vector element loop) and `push_back()` the single already-pulled event
// (needed so an optional/vector element that already pulled its head event can
// hand it back to the generic `parse_value<U>` path). At most one event is
// pushed back; the mapper never needs more (optional and vector both read
// exactly one head event before delegating).
//
// Invariant: the underlying Generator coroutine handle is resumed exactly once
// (at first pull via begin()); subsequent events come from operator++ on the
// single owned iterator. No double-resume, no iterator copies.

#ifndef CPP26_STREAM_CODEC_EVENT_STREAM_HPP
#define CPP26_STREAM_CODEC_EVENT_STREAM_HPP

#include "cpp26_stream/codec/generator.hpp"
#include "cpp26_stream/codec/json_lexer.hpp"

#include <cstddef>
#include <optional>
#include <utility>

namespace cpp26_stream::codec {

class event_stream {
  public:
    explicit event_stream(Generator<JsonEvent>& gen) noexcept : gen_{std::addressof(gen)} {}

    event_stream(const event_stream&) = delete;
    event_stream(event_stream&&) = delete;
    event_stream& operator=(const event_stream&) = delete;
    event_stream& operator=(event_stream&&) = delete;

    // Start pulling: first call to begin() resumes the lexer coroutine once.
    void start() noexcept
    {
        if (!started_) {
            it_ = gen_->begin();
            end_ = gen_->end();
            started_ = true;
        }
    }

    // Peek the next event without consuming it (null <=> stream exhausted).
    auto peek() noexcept -> const JsonEvent*
    {
        start();
        if (pushed_) return std::addressof(*pushed_);
        if (it_ == end_) return nullptr;
        return std::addressof(*it_);
    }

    // Consume and return the next event (nullopt <=> stream exhausted).
    auto pull() noexcept -> std::optional<JsonEvent>
    {
        start();
        if (pushed_) {
            JsonEvent e = std::move(*pushed_);
            pushed_.reset();
            return e;
        }
        if (it_ == end_) return std::nullopt;
        JsonEvent e = *it_;
        ++it_;
        return e;
    }

    // Put one event back; the next pull() returns it. At most one event.
    void push_back(JsonEvent e) noexcept { pushed_ = std::move(e); }

  private:
    Generator<JsonEvent>* gen_{nullptr};
    using iterator_t = typename Generator<JsonEvent>::iterator;
    iterator_t it_{};
    iterator_t end_{};
    bool started_{false};
    std::optional<JsonEvent> pushed_{};
};

} // namespace cpp26_stream::codec

#endif // CPP26_STREAM_CODEC_EVENT_STREAM_HPP
