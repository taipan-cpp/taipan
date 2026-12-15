// SPDX-License-Identifier: MIT
// libs/stream_codec — P3394 structural annotations for OpenAPI validation rules.
// This header deliberately contains NO networking includes (<sys/socket.h>,
// <netinet/in.h>, <nghttp2/...>) — see INTENTS.md §2 (stream_codec = Core Domain).

#ifndef CPP26_STREAM_CODEC_ANNOTATIONS_HPP
#define CPP26_STREAM_CODEC_ANNOTATIONS_HPP

#include <cstdint>

namespace cpp26_stream::openapi {

// Structural annotation types (P3394 `[[=openapi::min_length{N}]]`).
// Each carries a single int payload; kept trivial so that
// std::meta::annotations_of_with_type + std::meta::extract<T> can read them
// from reflected struct definitions (g++-16 -freflection).

struct min_length {
    int value{};
    constexpr explicit min_length(int v) noexcept : value{v} {}
    constexpr min_length() noexcept = default;
};

struct max_length {
    int value{};
    constexpr explicit max_length(int v) noexcept : value{v} {}
    constexpr max_length() noexcept = default;
};

struct min_val {
    int value{};
    constexpr explicit min_val(int v) noexcept : value{v} {}
    constexpr min_val() noexcept = default;
};

struct max_val {
    int value{};
    constexpr explicit max_val(int v) noexcept : value{v} {}
    constexpr max_val() noexcept = default;
};

} // namespace cpp26_stream::openapi

#endif // CPP26_STREAM_CODEC_ANNOTATIONS_HPP
