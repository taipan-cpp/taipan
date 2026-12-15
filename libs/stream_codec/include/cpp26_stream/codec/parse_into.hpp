// SPDX-License-Identifier: MIT
// libs/stream_codec — recursive `parse_into<T>(Generator<JsonEvent>&) -> std::expected<T, ParseError>`.
//
// Pull-model: one shared event_stream for the whole recursion (the lexer coroutine is
// resumed exactly once; events are pulled/peeked and at most one event is pushed back
// for optional/array-element heads). Dispatch is a single if-constexpr ladder inside
// ONE function template (no competing overloads, no deleted primary fallback).
//
// Targets: reflected structs (rung needs -freflection in the consumer TU:
// CPP26_STREAM_CODEC_HAS_REFLECTION — without the flag the scalar/optional/vector
// rungs still compile), std::optional<U> (absent key stays std::nullopt;
// explicit NullValue -> std::nullopt), std::vector<U> (ArrayStart..ArrayEnd),
// bool / signed integers / std::string.
//
// Fail-Fast error kinds (immediate std::unexpected): UnknownField,
// MissingRequiredField (64-bit seen-mask), TypeMismatch, ValidationFailed
// (openapi min_length/max_length on strings, min_val/max_val on integrals —
// checked only when the value is present; a null optional never validates).
//
// Pure header; no networking includes (INTENTS.md §2).

#ifndef CPP26_STREAM_CODEC_PARSE_INTO_HPP
#define CPP26_STREAM_CODEC_PARSE_INTO_HPP

#include "cpp26_stream/codec/event_stream.hpp"
#include "cpp26_stream/codec/annotations.hpp"
#include "cpp26_stream/codec/reflect_utils.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#if CPP26_STREAM_CODEC_HAS_REFLECTION
#include <meta>
#endif

namespace cpp26_stream::codec {

enum class ParseErrorKind : std::uint8_t {
    MissingRequiredField,
    UnknownField,
    TypeMismatch,
    ValidationFailed,
};

struct ParseError {
    ParseErrorKind kind{};
    std::string field;
    std::string detail;

    [[nodiscard]] friend bool operator==(const ParseError& a, const ParseError& b) noexcept
    {
        return a.kind == b.kind && a.field == b.field && a.detail == b.detail;
    }
};

[[nodiscard]] inline auto parse_error_kind_name(ParseErrorKind k) noexcept -> const char*
{
    switch (k) {
    case ParseErrorKind::MissingRequiredField: return "MissingRequiredField";
    case ParseErrorKind::UnknownField:         return "UnknownField";
    case ParseErrorKind::TypeMismatch:         return "TypeMismatch";
    case ParseErrorKind::ValidationFailed:     return "ValidationFailed";
    }
    return "ParseError";
}

inline auto operator<<(std::ostream& os, const ParseError& e) -> std::ostream&
{
    os << parse_error_kind_name(e.kind) << " (field=" << e.field << ", detail=" << e.detail << ')';
    return os;
}

[[nodiscard]] inline auto event_kind_name(EventKind k) noexcept -> const char*
{
    switch (k) {
    case EventKind::ObjectStart:  return "ObjectStart";
    case EventKind::ObjectEnd:    return "ObjectEnd";
    case EventKind::ArrayStart:   return "ArrayStart";
    case EventKind::ArrayEnd:     return "ArrayEnd";
    case EventKind::Key:          return "Key";
    case EventKind::StringValue:  return "StringValue";
    case EventKind::IntValue:     return "IntValue";
    case EventKind::BoolValue:    return "BoolValue";
    case EventKind::NullValue:    return "NullValue";
    }
    return "EventKind";
}

template <typename T>
[[nodiscard]] auto parse_value(event_stream& in) -> std::expected<T, ParseError>;

namespace detail {

template <typename U>
[[nodiscard]] auto parse_scalar_head(const JsonEvent& e) -> std::expected<U, ParseError>
{
    if constexpr (std::is_same_v<U, bool>) {
        if (e.kind != EventKind::BoolValue)
            return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, {},
                                              std::string{"expected BoolValue, got "} + event_kind_name(e.kind)});
        return e.bool_value;
    } else if constexpr (std::is_integral_v<U> && !std::is_same_v<U, bool>) {
        if (e.kind != EventKind::IntValue)
            return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, e.text,
                                              std::string{"expected IntValue, got "} + event_kind_name(e.kind)});
        U out{};
        if (e.text.empty() ||
            std::from_chars(e.text.data(), e.text.data() + e.text.size(), out).ec != std::errc{})
            return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, e.text, "not an integer"});
        return out;
    } else {
        static_assert(std::is_same_v<U, std::string>,
                      "parse_scalar_head<T> supports bool, integers and std::string");
        if (e.kind != EventKind::StringValue && e.kind != EventKind::Key)
            return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, e.text,
                                              std::string{"expected StringValue, got "} + event_kind_name(e.kind)});
        return std::string{e.text};
    }
}

} // namespace detail

// ---------------------------------------------------------------------------
template <typename T>
[[nodiscard]] auto parse_value(event_stream& in) -> std::expected<T, ParseError>
{
    if constexpr (std::is_same_v<T, bool>) {
        auto ev = in.pull();
        if (!ev) return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, {}, "unexpected end of JSON"});
        if (ev->kind != EventKind::BoolValue)
            return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, {},
                                              std::string{"expected BoolValue, got "} + event_kind_name(ev->kind)});
        return ev->bool_value;
    } else if constexpr (std::is_integral_v<T> && !std::is_same_v<T, bool>) {
        auto ev = in.pull();
        if (!ev) return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, {}, "unexpected end of JSON"});
        if (ev->kind != EventKind::IntValue)
            return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, ev->text,
                                              std::string{"expected IntValue, got "} + event_kind_name(ev->kind)});
        T out{};
        if (ev->text.empty() ||
            std::from_chars(ev->text.data(), ev->text.data() + ev->text.size(), out).ec != std::errc{})
            return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, ev->text, "not an integer"});
        return out;
    } else if constexpr (std::is_same_v<T, std::string>) {
        auto ev = in.pull();
        if (!ev) return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, {}, "unexpected end of JSON"});
        if (ev->kind != EventKind::StringValue && ev->kind != EventKind::Key)
            return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, ev->text,
                                              std::string{"expected StringValue, got "} + event_kind_name(ev->kind)});
        return std::move(ev->text);
    } else if constexpr (reflect::is_optional<T>()) {
        using U = reflect::mapped_type_t<T>;
        auto ev = in.pull();
        if (!ev) return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, {}, "unexpected end of JSON"});
        if (ev->kind == EventKind::NullValue) return T{std::nullopt};
        in.push_back(*std::move(ev));
        auto inner = parse_value<U>(in);
        if (!inner) return std::unexpected(inner.error());
        return T{*std::move(inner)};
    } else if constexpr (reflect::is_vector<T>()) {
        using U = reflect::mapped_type_t<T>;
        auto ev = in.pull();
        if (!ev) return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, {}, "unexpected end of JSON"});
        if (ev->kind != EventKind::ArrayStart)
            return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, ev->text,
                                              std::string{"expected ArrayStart, got "} + event_kind_name(ev->kind)});
        T out;
        while (true) {
            auto peek = in.peek();
            if (!peek) return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, {}, "unterminated array"});
            if (peek->kind == EventKind::ArrayEnd) { in.pull(); break; }
            auto head = in.pull();
            if (!head) return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, {}, "unterminated array"});
            if constexpr (std::is_same_v<U, bool> || (std::is_integral_v<U> && !std::is_same_v<U, bool>) ||
                          std::is_same_v<U, std::string>) {
                auto el = detail::parse_scalar_head<U>(*head);
                if (!el) return std::unexpected(el.error());
                out.push_back(std::move(*el));
            } else {
                in.push_back(*std::move(head));
                auto el = parse_value<U>(in);
                if (!el) return std::unexpected(el.error());
                out.push_back(std::move(*el));
            }
        }
        return out;
    } else {
        // reflected struct rung
#if CPP26_STREAM_CODEC_HAS_REFLECTION
        auto ev = in.pull();
        if (!ev) return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, {}, "unexpected end of JSON"});
        if (ev->kind != EventKind::ObjectStart) {
            return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, ev->text,
                                              std::string{"expected ObjectStart, got "} + event_kind_name(ev->kind)});
        }

        constexpr auto members = std::meta::reflect_constant_array(
            std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::current()));
        constexpr std::size_t nf = reflect::field_count_v<T>;
        if (nf > 64) {
            return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, {}, "struct exceeds 64 fields"});
        }
        T obj{};
        std::uint64_t seen_mask = 0;

        while (true) {
            auto kev = in.pull();
            if (!kev) return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, {}, "unterminated object"});
            if (kev->kind == EventKind::ObjectEnd) break;
            if (kev->kind != EventKind::Key) {
                return std::unexpected(ParseError{ParseErrorKind::TypeMismatch, kev->text,
                                                  std::string{"expected Key inside object, got "} +
                                                      event_kind_name(kev->kind)});
            }
            const std::string_view key = kev->text;

            bool handled = false;
            std::size_t idx = 0;
            template for (constexpr auto m : [: members :]) {
                using field_type = typename [: std::meta::type_of(m) :];
                if (!handled && std::string_view{std::meta::identifier_of(m).data()} == key) {
                    handled = true;
                    auto val = parse_value<field_type>(in);
                    if (!val) return std::unexpected(val.error());

                    // ---- openapi: min_length/max_length (string members) -----
                    {
                        constexpr auto arr = std::meta::reflect_constant_array(
                            std::meta::annotations_of_with_type(m, ^^openapi::min_length));
                        template for (constexpr auto a : [: arr :]) {
                            constexpr openapi::min_length lo = std::meta::extract<openapi::min_length>(a);
                            if constexpr (std::is_same_v<reflect::mapped_type_t<field_type>, std::string>) {
                                const bool present = [&] {
                                    if constexpr (reflect::is_optional<field_type>())
                                        return val.has_value() && val->has_value();
                                    else
                                        return val.has_value();
                                }();
                                if (present) {
                                    const std::string& s = [&]() -> const std::string& {
                                        if constexpr (reflect::is_optional<field_type>()) return **val;
                                        else return *val;
                                    }();
                                    if (s.size() < static_cast<std::size_t>(lo.value)) {
                                        return std::unexpected(
                                            ParseError{ParseErrorKind::ValidationFailed, std::string{key},
                                                       std::string{"min_length "} + std::to_string(lo.value)});
                                    }
                                }
                            }
                        }
                    }
                    {
                        constexpr auto arr = std::meta::reflect_constant_array(
                            std::meta::annotations_of_with_type(m, ^^openapi::max_length));
                        template for (constexpr auto a : [: arr :]) {
                            constexpr openapi::max_length hi = std::meta::extract<openapi::max_length>(a);
                            if constexpr (std::is_same_v<reflect::mapped_type_t<field_type>, std::string>) {
                                const bool present = [&] {
                                    if constexpr (reflect::is_optional<field_type>())
                                        return val.has_value() && val->has_value();
                                    else
                                        return val.has_value();
                                }();
                                if (present) {
                                    const std::string& s = [&]() -> const std::string& {
                                        if constexpr (reflect::is_optional<field_type>()) return **val;
                                        else return *val;
                                    }();
                                    if (s.size() > static_cast<std::size_t>(hi.value)) {
                                        return std::unexpected(
                                            ParseError{ParseErrorKind::ValidationFailed, std::string{key},
                                                       std::string{"max_length "} + std::to_string(hi.value)});
                                    }
                                }
                            }
                        }
                    }
                    {
                        constexpr auto arr = std::meta::reflect_constant_array(
                            std::meta::annotations_of_with_type(m, ^^openapi::min_val));
                        template for (constexpr auto a : [: arr :]) {
                            constexpr openapi::min_val lo = std::meta::extract<openapi::min_val>(a);
                            if constexpr (std::is_integral_v<reflect::mapped_type_t<field_type>>) {
                                if constexpr (reflect::is_optional<field_type>()) {
                                    if (val.has_value() && val->has_value() && **val < lo.value) {
                                        return std::unexpected(
                                            ParseError{ParseErrorKind::ValidationFailed, std::string{key},
                                                       std::string{"min_val "} + std::to_string(lo.value)});
                                    }
                                } else {
                                    if (*val < lo.value) {
                                        return std::unexpected(
                                            ParseError{ParseErrorKind::ValidationFailed, std::string{key},
                                                       std::string{"min_val "} + std::to_string(lo.value)});
                                    }
                                }
                            }
                        }
                    }
                    {
                        constexpr auto arr = std::meta::reflect_constant_array(
                            std::meta::annotations_of_with_type(m, ^^openapi::max_val));
                        template for (constexpr auto a : [: arr :]) {
                            constexpr openapi::max_val hi = std::meta::extract<openapi::max_val>(a);
                            if constexpr (std::is_integral_v<reflect::mapped_type_t<field_type>>) {
                                if constexpr (reflect::is_optional<field_type>()) {
                                    if (val.has_value() && val->has_value() && **val > hi.value) {
                                        return std::unexpected(
                                            ParseError{ParseErrorKind::ValidationFailed, std::string{key},
                                                       std::string{"max_val "} + std::to_string(hi.value)});
                                    }
                                } else {
                                    if (*val > hi.value) {
                                        return std::unexpected(
                                            ParseError{ParseErrorKind::ValidationFailed, std::string{key},
                                                       std::string{"max_val "} + std::to_string(hi.value)});
                                    }
                                }
                            }
                        }
                    }

                    obj.[:m:] = *std::move(val);
                    if constexpr (!reflect::is_optional<field_type>() && !reflect::is_vector<field_type>()) {
                        seen_mask |= std::uint64_t{1} << idx;
                    }
                }
                ++idx;
            }
            if (!handled) {
                return std::unexpected(ParseError{ParseErrorKind::UnknownField, std::string{key}, "no such field"});
            }
        }

        {
            std::size_t mi = 0;
            template for (constexpr auto m : [: members :]) {
                using field_type = typename [: std::meta::type_of(m) :];
                if constexpr (!reflect::is_optional<field_type>() && !reflect::is_vector<field_type>()) {
                    if (!(seen_mask & (std::uint64_t{1} << mi))) {
                        return std::unexpected(
                            ParseError{ParseErrorKind::MissingRequiredField,
                                       std::string{std::meta::identifier_of(m).data()}, "required field was never set"});
                    }
                }
                ++mi;
            }
        }
        return obj;
#else
        auto ev = in.pull();
        (void)ev;
        return std::unexpected(ParseError{ParseErrorKind::UnknownField, {},
                                          "reflection disabled in this translation unit"});
#endif
    }
}

// --- top-level entry points ------------------------------------------------
template <typename T>
[[nodiscard]] auto parse_into(event_stream& in) -> std::expected<T, ParseError>
{
    return parse_value<T>(in);
}

template <typename T>
[[nodiscard]] auto parse_into(Generator<JsonEvent>& gen) -> std::expected<T, ParseError>
{
    event_stream in{gen};
    return parse_value<T>(in);
}

} // namespace cpp26_stream::codec

#endif // CPP26_STREAM_CODEC_PARSE_INTO_HPP
