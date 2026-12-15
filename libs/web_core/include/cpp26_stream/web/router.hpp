// SPDX-License-Identifier: MIT
// libs/web_core — Router + Middleware pipeline (INTENTS.md §2, Generic Subdomain).
//
// Typed route registration (`post<ReqDto,RespDto>`, `get<RespDto>`) with `:name`
// path-parameter segments; the POST path pulls the `ByteStream` through
// `codec::json_lex` + `codec::parse_into<ReqDto>` itself — the handler never
// sees raw JSON — and serializes the handler result through `codec::to_json`.
// Parse failures fire the per-request AbortSignal and yield 422/400 JSON
// bodies; the automatic `GET /openapi.json` route builds a minimal OpenAPI 3.1
// document from the registered routes.
//
// Pure header; the only reflection rungs (DTO schema snippets for the OpenAPI
// document) live behind CPP26_STREAM_CODEC_HAS_REFLECTION and reuse the
// single local-promotion pattern verified in libs/stream_codec (AGENTS.md).
// No networking headers (INTENTS.md §2).

#ifndef CPP26_STREAM_WEB_ROUTER_HPP
#define CPP26_STREAM_WEB_ROUTER_HPP

#include "cpp26_stream/web/ports.hpp"

#include "cpp26_stream/codec/json_lexer.hpp"
#include "cpp26_stream/codec/parse_into.hpp"
#include "cpp26_stream/codec/reflect_utils.hpp"
#include "cpp26_stream/codec/to_json.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#if CPP26_STREAM_CODEC_HAS_REFLECTION
#include <meta>
#endif

namespace cpp26_stream::web {
namespace detail {

// --- tiny deterministic JSON helpers (router-owned error bodies / OpenAPI) -

inline void append_escaped(std::string& out, std::string_view s) noexcept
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

[[nodiscard]] inline auto quoted(std::string_view s) -> std::string
{
    std::string out;
    out += '"';
    append_escaped(out, s);
    out += '"';
    return out;
}

[[nodiscard]] inline auto error_json_body(std::string_view error, std::string_view field) -> std::string
{
    return R"({"error":)" + quoted(error) + R"(,"field":)" + quoted(field) + "}";
}

[[nodiscard]] inline auto status_description(int status) noexcept -> const char*
{
    switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 409: return "Conflict";
    case 422: return "Unprocessable Entity";
    }
    return "Status";
}

// --- path pattern helpers ---------------------------------------------------

[[nodiscard]] inline auto split_segments(std::string_view pattern) -> std::vector<std::string>
{
    std::vector<std::string> segs;
    std::size_t pos = 0;
    while (pos < pattern.size()) {
        auto next = pattern.find('/', pos);
        if (next == std::string_view::npos) next = pattern.size();
        auto seg = pattern.substr(pos, next - pos);
        if (!seg.empty()) segs.emplace_back(seg);
        pos = next + 1;
    }
    return segs;
}

[[nodiscard]] inline auto param_names_from_pattern(std::string_view pattern) -> std::vector<std::string>
{
    std::vector<std::string> names;
    for (const auto& seg : split_segments(pattern))
        if (seg.starts_with(':')) names.emplace_back(seg.substr(1));
    return names;
}

[[nodiscard]] inline auto match_pattern(std::string_view pattern, std::string_view path,
                                         std::map<std::string, std::string>& params) noexcept -> bool
{
    auto pattern_segs = split_segments(pattern);
    auto path_segs = split_segments(path);
    if (pattern_segs.size() != path_segs.size()) return false;
    for (std::size_t i = 0; i < pattern_segs.size(); ++i) {
        const auto& ps = pattern_segs[i];
        if (ps.starts_with(':')) {
            params.emplace(ps.substr(1), path_segs[i]);
        } else if (ps != path_segs[i]) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline auto sanitize_op_id(std::string_view s) -> std::string
{
    std::string out;
    out.reserve(s.size());
    for (char c : s) out += (c == '/' || c == ':' || c == ' ') ? '_' : c;
    return out;
}

// --- best-effort reflected DTO schema snippets (OpenAPI properties) ---------
// Kept deliberately minimal: property name + JSON type derived from the field
// type. Every reflection rung follows the single local-promotion pattern that
// g++-16 accepts (AGENTS.md): the `vector<info>` is promoted exactly once as
// a local `constexpr auto` inside this function body.

#if CPP26_STREAM_CODEC_HAS_REFLECTION

template <typename T>
[[nodiscard]] consteval auto json_type_label() -> const char*
{
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<U, std::string>) return "string";
    if constexpr (std::is_same_v<U, bool>) return "boolean";
    if constexpr (std::is_integral_v<U>) return "integer";
    if constexpr (cpp26_stream::codec::reflect::is_optional<U>()) return "string";
    if constexpr (cpp26_stream::codec::reflect::is_vector<U>()) return "array";
    return "object";
}

template <typename T>
[[nodiscard]] inline auto dto_schema_properties() -> std::string
{
    constexpr auto members = std::meta::reflect_constant_array(
        std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::current()));
    std::string out;
    bool first = true;
    template for (constexpr auto m : [: members :]) {
        if (!first) out += ',';
        first = false;
        out += '"';
        out += std::meta::identifier_of(m).data();
        out += R"(":{"type":")";
        out += json_type_label<typename [: std::meta::type_of(m) :]>();
        out += "\"}";
    }
    return out;
}

#else

template <typename T>
[[nodiscard]] inline auto dto_schema_properties() -> std::string
{
    return {};
}

#endif

} // namespace detail

// --- Router -----------------------------------------------------------------
// Routes are registered into the owning Router (thread-hostile by design:
// register before dispatching, then share `dispatch` const across requests).

class Router {
  public:
    using NextFn = std::move_only_function<RawResponse()>;
    using Middleware = std::move_only_function<RawResponse(RequestHead&, ByteStream&, AbortSignal&, NextFn&)>;

    Router() = default;

    // Typed POST: ReqDto is parsed from the ByteStream by the router itself
    // (json_lex -> event_stream -> parse_into<ReqDto>); on success the handler
    // is invoked and its RespDto is serialized via codec::to_json.
    template <typename ReqDto, typename RespDto>
    void post(std::string pattern,
              std::function<HandlerResult<RespDto>(const RequestHead&, const ReqDto&)> handler,
              int success_status = 201)
    {
        register_route(
            HttpMethod::Post, std::move(pattern), success_status,
            [handler = std::move(handler), success_status](RequestHead& head, ByteStream& stream,
                                                            AbortSignal& signal) -> RawResponse {
                auto lexed = cpp26_stream::codec::json_lex(stream);
                cpp26_stream::codec::event_stream es{lexed};
                auto parsed = cpp26_stream::codec::parse_into<ReqDto>(es);
                if (!parsed) {
                    const bool validation =
                        parsed.error().kind == cpp26_stream::codec::ParseErrorKind::ValidationFailed;
                    if (signal) signal(validation ? AbortReason::ValidationFailed : AbortReason::MalformedJson);
                    return json_response(validation ? 422 : 400,
                                         detail::error_json_body(
                                             cpp26_stream::codec::parse_error_kind_name(parsed.error().kind),
                                             parsed.error().field));
                }
                auto result = handler(head, *parsed);
                if (result)
                    return json_response(success_status, cpp26_stream::codec::to_json(*result));
                return json_response(result.error().status,
                                     detail::error_json_body(result.error().error, result.error().field));
            },
            detail::dto_schema_properties<ReqDto>(), detail::dto_schema_properties<RespDto>());
    }

    // Typed GET: no body parsing; the handler receives the (path-param-filled)
    // RequestHead and returns HandlerResult<RespDto>.
    template <typename RespDto>
    void get(std::string pattern,
             std::function<HandlerResult<RespDto>(const RequestHead&)> handler,
             int success_status = 200)
    {
        register_route(
            HttpMethod::Get, std::move(pattern), success_status,
            [handler = std::move(handler), success_status](RequestHead& head, ByteStream& /*stream*/,
                                                            AbortSignal& /*signal*/) -> RawResponse {
                auto result = handler(head);
                if (result) return json_response(success_status, cpp26_stream::codec::to_json(*result));
                return json_response(result.error().status,
                                     detail::error_json_body(result.error().error, result.error().field));
            },
            std::string{}, detail::dto_schema_properties<RespDto>());
    }

    void use(Middleware middleware) { middlewares_.push_back(std::move(middleware)); }

    // In-memory dispatch: matches method+path (filling path_params), runs the
    // middleware chain around the route handler, fires AbortSignal on parse
    // failures. No sockets — the transport adapter supplies RequestHead and a
    // ByteStream (Wave 3/4), the tests drive it directly.
    [[nodiscard]] RawResponse dispatch(RequestHead head, ByteStream& stream) const
    {
        AbortSignal noop{[](AbortReason) noexcept {}};
        return dispatch(std::move(head), stream, std::move(noop));
    }

    [[nodiscard]] RawResponse dispatch(RequestHead head, ByteStream& stream, AbortSignal signal) const
    {
        NextFn next = [this, &head, &stream, &signal]() -> RawResponse {
            return run_route(head, stream, signal);
        };
        for (std::size_t i = middlewares_.size(); i > 0; --i) {
            auto& middleware = middlewares_[i - 1];
            next = [&middleware, &head, &stream, &signal, next = std::move(next)]() mutable -> RawResponse {
                return middleware(head, stream, signal, next);
            };
        }
        return next();
    }

    // Direct accessor used by tests and by adapters that render the spec
    // themselves (the automatic GET /openapi.json route delegates here).
    [[nodiscard]] auto openapi_spec() const -> std::string { return build_openapi_spec(); }

  private:
    struct Route {
        HttpMethod method{};
        std::string pattern;
        std::vector<std::string> param_names;
        int success_status{200};
        std::function<RawResponse(RequestHead&, ByteStream&, AbortSignal&)> handler;
        std::string req_schema;   // reflected property JSON (may be empty)
        std::string resp_schema;
    };

    mutable std::vector<Route> routes_;
    mutable std::vector<Middleware> middlewares_;

    void register_route(HttpMethod method, std::string pattern, int success_status,
                        std::function<RawResponse(RequestHead&, ByteStream&, AbortSignal&)> handler,
                        std::string req_schema, std::string resp_schema)
    {
        routes_.push_back(Route{method, std::move(pattern), detail::param_names_from_pattern(pattern),
                                success_status, std::move(handler), std::move(req_schema),
                                std::move(resp_schema)});
    }

    [[nodiscard]] RawResponse run_route(RequestHead& head, ByteStream& stream, AbortSignal& signal) const
    {
        for (const auto& route : routes_) {
            if (route.method != head.method) continue;
            std::map<std::string, std::string> params;
            if (detail::match_pattern(route.pattern, head.path, params)) {
                head.path_params = std::move(params);
                return route.handler(head, stream, signal);
            }
        }
        if (head.method == HttpMethod::Get && head.path == "/openapi.json")
            return json_response(200, build_openapi_spec());
        return json_response(404, detail::error_json_body("Not Found", ""));
    }

    [[nodiscard]] std::string build_openapi_spec() const
    {
        // path -> [{method_key, operation_json}, ...] (sorted, deterministic)
        std::map<std::string, std::vector<std::pair<std::string, std::string>>> paths;

        auto add_operation = [&](HttpMethod method, std::string_view pattern, int status,
                                 std::string_view req_schema, std::string_view resp_schema) {
            std::string method_key = http_method_name(method);
            std::string op = R"({"operationId":")" +
                             detail::sanitize_op_id(method_key + ":" + std::string{pattern}) + R"(","summary":)" +
                             detail::quoted(method_key + " " + std::string{pattern}) + R"(,"responses":{)";
            op += '"' + std::to_string(status) + R"(":{"description":")" +
                  detail::status_description(status) + '"';
            if (!resp_schema.empty())
                op += R"(,"content":{"application/json":{"schema":{"type":"object","properties":)" +
                      std::string{resp_schema} + "}}}";
            op += "}}";
            if (method == HttpMethod::Post) {
                op += R"(,"requestBody":{"content":{"application/json":{"schema":{"type":"object"";
                if (!req_schema.empty()) op += R"(,"properties":)" + std::string{req_schema} + "}";
                op += "}}}}}";
            }
            op += "}";
            paths[std::string{pattern}].emplace_back(std::move(method_key), std::move(op));
        };

        for (const auto& route : routes_)
            add_operation(route.method, route.pattern, route.success_status, route.req_schema, route.resp_schema);
        add_operation(HttpMethod::Get, "/openapi.json", 200, std::string_view{}, std::string_view{});

        std::string out = R"({"openapi":"3.1.0","info":{"title":"cpp26_stream::web_core","version":"0.1.0"},"paths":{)";
        bool first_path = true;
        for (const auto& [path, operations] : paths) {
            if (!first_path) out += ',';
            first_path = false;
            out += detail::quoted(path);
            out += ":{";
            bool first_op = true;
            for (const auto& [method_key, op_json] : operations) {
                if (!first_op) out += ',';
                first_op = false;
                out += '"';
                out += method_key;
                out += R"(":)" + op_json;
            }
            out += "}";
        }
        out += "}}";
        return out;
    }
};

} // namespace cpp26_stream::web

#endif // CPP26_STREAM_WEB_ROUTER_HPP