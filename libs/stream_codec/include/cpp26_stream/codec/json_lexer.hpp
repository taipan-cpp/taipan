// SPDX-License-Identifier: MIT
// libs/stream_codec — streaming JSON lexer.
//
// Emits a `Generator<JsonEvent>` from a *stream of chunks*:
// `Generator<std::span<const char>>&`. Tokens and escaped strings that are
// split across a chunk boundary are glued transparently (the whole point of
// this component for Wave 1).
//
// No networking headers here (INTENTS.md §2): pure <coroutine>/<string>/<span>.

#ifndef CPP26_STREAM_CODEC_JSON_LEXER_HPP
#define CPP26_STREAM_CODEC_JSON_LEXER_HPP

#include "cpp26_stream/codec/generator.hpp"

#include <cctype>
#include <cstdint>
#include <span>
#include <string>
#include <utility>

namespace cpp26_stream::codec {

enum class EventKind : std::uint8_t {
    ObjectStart,
    ObjectEnd,
    ArrayStart,
    ArrayEnd,
    Key,
    StringValue,
    IntValue,
    BoolValue,
    NullValue,
};

struct JsonEvent {
    EventKind kind{};
    // For Key / StringValue: the (unescaped) string payload.
    // For IntValue: the decimal text (parse_into converts to int64_t).
    std::string text;
    std::int64_t int_value{0};
    bool bool_value{false};

    constexpr JsonEvent() noexcept = default;
    explicit JsonEvent(EventKind k) noexcept : kind{k} {}
    JsonEvent(EventKind k, std::string t) noexcept : kind{k}, text{std::move(t)} {}
};

// ---------------------------------------------------------------------------
// json_lex(chunks) -> Generator<JsonEvent>
//
// Pulls chunks synchronously from `chunks` (same-thread pull; no async, no
// extra allocator beyond std::string buffers). A token/escaped-string split
// across a chunk boundary is glued by keeping the dangling tail in `acc`.
//
// Contract: `chunks` is an lvalue Generator; the returned Generator is itself
// a coroutine and may be iterated with begin()/end() (see generator.hpp).
//
// Object structure is tracked with a tiny depth counter so that strings read
// as object keys are emitted as EventKind::Key (which parse_into's struct
// rung matches against field names) while strings read as values are emitted
// as EventKind::StringValue. The depth flags switch on the punctuation that
// surrounds the string (`:` / ',' / '{' / '}' / '[' / ']').
// ---------------------------------------------------------------------------
inline auto json_lex(Generator<std::span<const char>>& chunks) -> Generator<JsonEvent>
{
    auto it = chunks.begin();
    const auto end_it = chunks.end();

    std::string acc;       // unprocessed tail (may start mid-token)
    std::string str_buf;   // current in-progress string payload
    std::string num_buf;   // current in-progress numeric text
    bool in_string = false;
    bool escape = false;
    bool in_number = false;
    int object_depth = 0;  // '{' minus '}' balance
    bool expect_key = false; // true between '{' / ',' (object level) and the next ':'

    while (true) {
        // Refill the accumulator. A mid-token split leaves in_string/in_number
        // true with acc empty — refill is MANDATORY in that case too, else the
        // loop spins forever on a live generator.
        if (acc.empty()) {
            if (it == end_it) {
                // End of input while mid-token: emit the dangling buffer
                // exactly once and stop.
                if (in_number && !num_buf.empty()) {
                    co_yield JsonEvent{EventKind::IntValue, std::move(num_buf)};
                    num_buf.clear();
                }
                if (in_string && !str_buf.empty()) {
                    co_yield JsonEvent{expect_key ? EventKind::Key : EventKind::StringValue,
                                       std::move(str_buf)};
                    str_buf.clear();
                }
                in_number = false;
                in_string = false;
                break;
            }
            auto span = *it;
            ++it;
            if (span.empty()) continue;
            acc.assign(span.data(), span.size());
        }

        // Whitespace skip between tokens.
        if (!in_string && !in_number) {
            std::size_t w = 0;
            while (w < acc.size()) {
                char c = acc[w];
                if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
                ++w;
            }
            if (w > 0) acc.erase(0, w);
            if (acc.empty()) continue;
        }

        // ---- in-string accumulation (handles \" escapes split by boundary) ----
        if (in_string) {
            for (std::size_t i = 0; i < acc.size();) {
                char c = acc[i];
                if (escape) {
                    switch (c) {
                    case '"':  str_buf += '"'; break;
                    case '\\': str_buf += '\\'; break;
                    case '/':  str_buf += '/'; break;
                    case 'b':  str_buf += '\b'; break;
                    case 'f':  str_buf += '\f'; break;
                    case 'n':  str_buf += '\n'; break;
                    case 'r':  str_buf += '\r'; break;
                    case 't':  str_buf += '\t'; break;
                    default:   str_buf += c; break;   // includes 'u' kept verbatim
                    }
                    escape = false;
                    ++i;
                    continue;
                }
                if (c == '\\') { escape = true; ++i; continue; }
                if (c == '"') {
                    co_yield JsonEvent{expect_key ? EventKind::Key : EventKind::StringValue,
                                       std::move(str_buf)};
                    str_buf.clear();
                    in_string = false;
                    acc.erase(0, i + 1);
                    break;   // resume token dispatch with the rest of acc
                }
                str_buf += c;
                ++i;
            }
            if (in_string) acc.clear();   // string still open: needs more input
            continue;
        }

        // ---- in-number accumulation ----
        if (in_number) {
            std::size_t i = 0;
            for (; i < acc.size(); ++i) {
                char c = acc[i];
                if (c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E' ||
                    (c >= '0' && c <= '9')) {
                    num_buf += c;
                } else {
                    break;
                }
            }
            if (i == acc.size()) {
                // numeric token not finished — whole tail consumed
                acc.clear();
                continue;
            }
            // token ended: emit and resume dispatch at acc[i]
            co_yield JsonEvent{EventKind::IntValue, std::move(num_buf)};
            num_buf.clear();
            in_number = false;
            acc.erase(0, i);
            continue;
        }

        // ---- fresh token dispatch ----
        char c = acc[0];
        switch (c) {
        case '{':
            ++object_depth;
            expect_key = true;
            co_yield JsonEvent{EventKind::ObjectStart};
            acc.erase(0, 1);
            continue;
        case '}':
            if (object_depth > 0) --object_depth;
            expect_key = object_depth > 0;
            co_yield JsonEvent{EventKind::ObjectEnd};
            acc.erase(0, 1);
            continue;
        case '[':
            // keys never appear at array depth; an element may be an object
            // which re-arms expect_key through its own '{'
            expect_key = false;
            co_yield JsonEvent{EventKind::ArrayStart};
            acc.erase(0, 1);
            continue;
        case ']':
            expect_key = object_depth > 0;
            co_yield JsonEvent{EventKind::ArrayEnd};
            acc.erase(0, 1);
            continue;
        case ':':
            expect_key = false;
            acc.erase(0, 1);
            continue;
        case ',':
            // after a comma inside an object the next string is a key again
            expect_key = object_depth > 0;
            acc.erase(0, 1);
            continue;
        case '"':
            in_string = true;
            acc.erase(0, 1);
            continue;
        case '-':
        case '0': case '1': case '2': case '3': case '4':
        case '5': case '6': case '7': case '8': case '9':
            in_number = true;
            continue;   // next loop pass accumulates via the in_number branch
        case 't':
            if (acc.size() >= 4 && acc[1] == 'r' && acc[2] == 'u' && acc[3] == 'e') {
                JsonEvent e{EventKind::BoolValue};
                e.bool_value = true;
                co_yield std::move(e);
                acc.erase(0, 4);
                continue;
            }
            break;
        case 'f':
            if (acc.size() >= 5 && acc[1] == 'a' && acc[2] == 'l' && acc[3] == 's' && acc[4] == 'e') {
                JsonEvent e{EventKind::BoolValue};
                e.bool_value = false;
                co_yield std::move(e);
                acc.erase(0, 5);
                continue;
            }
            break;
        case 'n':
            if (acc.size() >= 4 && acc[1] == 'u' && acc[2] == 'l' && acc[3] == 'l') {
                co_yield JsonEvent{EventKind::NullValue};
                acc.erase(0, 4);
                continue;
            }
            break;
        default:
            break;
        }
        // Unknown byte inside a token stream: drop one byte and keep scanning.
        acc.erase(0, 1);
    }
}

} // namespace cpp26_stream::codec

#endif // CPP26_STREAM_CODEC_JSON_LEXER_HPP
