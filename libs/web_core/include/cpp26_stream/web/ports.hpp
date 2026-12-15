// SPDX-License-Identifier: MIT
// libs/web_core — port contracts (INTENTS.md §2, Generic Subdomain).
//
// Defines the transport-agnostic request/response surface that HTTP/1.1,
// HTTP/2 (nghttp2) and the custom h2c adapters will plug into: RequestHead,
// ByteStream, AbortReason/AbortSignal and RawResponse. There are NO networking
// headers here (<sys/socket.h>, <netinet/in.h>, <nghttp2/...>) — the invariant
// from INTENTS.md §2 — only <coroutine>/<span>/<functional>.

#ifndef CPP26_STREAM_WEB_PORTS_HPP
#define CPP26_STREAM_WEB_PORTS_HPP

#include "cpp26_stream/codec/generator.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace cpp26_stream::web {

// --- HTTP method (transport-agnostic vocabulary; no socket knowledge) ------
enum class HttpMethod { Get, Post, Put, Delete, Patch };

[[nodiscard]] inline auto http_method_name(HttpMethod m) noexcept -> const char*
{
    switch (m) {
    case HttpMethod::Get:    return "GET";
    case HttpMethod::Post:   return "POST";
    case HttpMethod::Put:    return "PUT";
    case HttpMethod::Delete: return "DELETE";
    case HttpMethod::Patch:  return "PATCH";
    }
    return "GET";
}

[[nodiscard]] inline auto http_method_from_string(std::string_view s) noexcept -> HttpMethod
{
    if (s == "POST")   return HttpMethod::Post;
    if (s == "PUT")    return HttpMethod::Put;
    if (s == "DELETE") return HttpMethod::Delete;
    if (s == "PATCH")  return HttpMethod::Patch;
    return HttpMethod::Get;
}

// --- RequestHead -----------------------------------------------------------
// method + path + headers are supplied by the adapter; path_params are filled
// by Router when a pattern with `:name` segments (e.g. `/api/articles/:slug`)
// matches the request path.
struct RequestHead {
    HttpMethod method{HttpMethod::Get};
    std::string path;                                  // e.g. "/api/articles/hello-world"
    std::map<std::string, std::string> headers;        // header name -> value
    std::map<std::string, std::string> path_params;    // ":slug" -> "hello-world"
};

// Case-insensitive header lookup (HTTP header names are case-insensitive).
[[nodiscard]] inline auto get_header(const RequestHead& head, std::string_view name) noexcept
    -> std::optional<std::string_view>
{
    const auto lower = [](char c) noexcept -> char {
        return static_cast<char>((c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c);
    };
    for (const auto& [key, value] : head.headers) {
        if (key.size() != name.size()) continue;
        bool equal = true;
        for (std::size_t i = 0; i < key.size(); ++i) {
            if (lower(key[i]) != lower(name[i])) { equal = false; break; }
        }
        if (equal) return std::string_view{value};
    }
    return std::nullopt;
}

[[nodiscard]] inline auto path_param(const RequestHead& head, std::string_view name) noexcept
    -> std::optional<std::string_view>
{
    const auto it = head.path_params.find(std::string{name});
    return it != head.path_params.end() ? std::optional<std::string_view>{it->second} : std::nullopt;
}

// --- ByteStream ------------------------------------------------------------
// The inbound body as a pull-model chunk stream — the exact input type the
// streaming JSON lexer (`codec::json_lex`) consumes. No transport owns it;
// adapters supply the concrete Generator implementation.
using ByteStream = cpp26_stream::codec::Generator<std::span<const char>>;

// --- Abort -----------------------------------------------------------------
// ValidationFailed — request body parsed but failed Fail-Fast validation
//                   (openapi min_length/max_length/...); router replies 422.
// MalformedJson    — body is not valid JSON / wrong shape; router replies 400.
enum class AbortReason { ValidationFailed, MalformedJson };

// Per-request abort channel: the router (or middleware) fires the reason; the
// transport adapter decides what to do with it (close TCP stream / RST_STREAM
// in Wave 3–4). `std::move_only_function` keeps it non-copyable per request.
using AbortSignal = std::move_only_function<void(AbortReason) noexcept>;

// --- RawResponse -----------------------------------------------------------
struct RawResponse {
    int status{200};
    std::map<std::string, std::string> headers;
    std::string body;
};

[[nodiscard]] inline auto json_response(int status, std::string body) -> RawResponse
{
    return RawResponse{status, {{"Content-Type", "application/json"}}, std::move(body)};
}

[[nodiscard]] inline auto text_response(int status, std::string_view body) -> RawResponse
{
    return RawResponse{status, {{"Content-Type", "text/plain"}}, std::string{body}};
}

// --- Typed handler error ---------------------------------------------------
// Route handlers return `HandlerResult<RespDto>` (std::expected): business
// failures carry an explicit HTTP status + machine-readable error message.
// Parse failures never reach the handler — the router converts them into 422
// (ValidationFailed) / 400 (MalformedJson) and fires AbortSignal.
struct HandlerError {
    int status{422};
    std::string error;
    std::string field;
};

template <typename T>
using HandlerResult = std::expected<T, HandlerError>;

} // namespace cpp26_stream::web

#endif // CPP26_STREAM_WEB_PORTS_HPP