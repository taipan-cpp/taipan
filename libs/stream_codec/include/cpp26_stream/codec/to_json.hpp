// SPDX-License-Identifier: MIT
// libs/stream_codec — recursive `to_json(const T&) -> std::string` serializer.
//
// Single-dispatch `detail::to_json_impl<T>(const T&, std::string&)` (if constexpr
// ladder: scalar -> optional -> vector -> reflected struct), so overload
// resolution never fights with a fallback primary template. The struct rung
// needs -freflection in the consumer TU (`CPP26_STREAM_CODEC_HAS_REFLECTION`);
// without the flag it compiles but only accepts scalar/optional/vector types.
//
// Pure header; no networking includes (INTENTS.md §2).

#ifndef CPP26_STREAM_CODEC_TO_JSON_HPP
#define CPP26_STREAM_CODEC_TO_JSON_HPP

#include "cpp26_stream/codec/reflect_utils.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#if CPP26_STREAM_CODEC_HAS_REFLECTION
#include <meta>
#endif

namespace cpp26_stream::codec {

template <typename T>
[[nodiscard]] auto to_json(const T& value) -> std::string;

namespace detail {

inline void append_escaped(std::string& out, std::string_view s)
{
    out.reserve(out.size() + s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                out += "\\u00";
                out += "0123456789ABCDEF"[(c >> 4) & 0xF];
                out += "0123456789ABCDEF"[c & 0xF];
            } else {
                out += static_cast<char>(c);
            }
        }
    }
}

inline void append_json_value(std::string& out, bool v) { out += v ? "true" : "false"; }

inline void append_json_value(std::string& out, std::string_view s)
{
    out += '"';
    append_escaped(out, s);
    out += '"';
}

// Single entry point — no competing overloads, no deleted primary template.
template <typename T>
void to_json_impl(const T& value, std::string& out)
{
    if constexpr (std::is_same_v<T, bool>) {
        append_json_value(out, value);
    } else if constexpr (std::is_integral_v<T>) {
        out += std::to_string(static_cast<long long>(value));
    } else if constexpr (std::is_same_v<T, std::string>) {
        append_json_value(out, std::string_view{value});
    } else if constexpr (reflect::is_optional<T>()) {
        if (value) {
            to_json_impl(*value, out);
        } else {
            out += "null";
        }
    } else if constexpr (reflect::is_vector<T>()) {
        using U = reflect::mapped_type_t<T>;
        out += '[';
        bool first = true;
        for (const auto& el : value) {
            if (!first) out += ',';
            first = false;
            to_json_impl<U>(el, out);
        }
        out += ']';
    } else {
        // reflected struct rung — compiles only in a TU with -freflection.
#if CPP26_STREAM_CODEC_HAS_REFLECTION
        constexpr auto members = std::meta::reflect_constant_array(
            std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::current()));
        out += '{';
        bool first = true;
        template for (constexpr auto m : [: members :]) {
            using field_type = typename [: std::meta::type_of(m) :];
            if (!first) out += ',';
            first = false;
            out += '"';
            out += std::meta::identifier_of(m).data();
            out += "\":";
            to_json_impl<field_type>(value.[:m:], out);
        }
        out += '}';
#else
        static_assert(sizeof(T) == 0,
                      "to_json<T>: T is not a scalar/optional/vector and this TU lacks -freflection");
        out += "{}";
#endif
    }
}

} // namespace detail

template <typename T>
[[nodiscard]] auto to_json(const T& value) -> std::string
{
    std::string out;
    detail::to_json_impl<T>(value, out);
    return out;
}

} // namespace cpp26_stream::codec

#endif // CPP26_STREAM_CODEC_TO_JSON_HPP
