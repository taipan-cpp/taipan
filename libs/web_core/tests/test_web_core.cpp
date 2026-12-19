// SPDX-License-Identifier: MIT
// libs/web_core/tests/test_web_core.cpp — Wave 2 GTest suite for the router.
//
// Everything is driven purely in memory through Router::dispatch(...):
// RequestHead + ByteStream chunks + a recording AbortSignal — no sockets.
// The DTO reflection rungs (parse_into/to_json/OpenAPI schema snippets) are
// live in THIS TU via the web_core INTERFACE -freflection propagation.

#include "taipan/web/ports.hpp"
#include "taipan/web/router.hpp"

#include "taipan/codec/annotations.hpp"
#include "taipan/codec/json_lexer.hpp"
#include "taipan/codec/parse_into.hpp"
#include "taipan/codec/to_json.hpp"

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <atomic>
#include <thread>

#include <gtest/gtest.h>

using namespace taipan::core;
using taipan::codec::Generator;

// --- fixtures: reflected DTOs (namespace scope — the reflection rung needs
//     them at namespace scope, exactly like the stream_codec tests) -----------

struct EchoRequest {
    [[=taipan::openapi::min_length{1}]] std::string message;
};
struct EchoResponse { std::string message; };

struct ShortNameRequest {
    [[=taipan::openapi::min_length{3}]] std::string name;
};
struct ShortNameResponse { std::string name; };

struct LoginRequest { std::string email; std::string password; };
struct LoginResponse { std::string username; std::string token; };

struct ArticleRequest { std::string title; std::vector<std::string> tags; };
struct ArticleResponse { std::string slug; std::string title; std::vector<std::string> tags; };

// DTO with optional fields of different element types — exercises the
// recursive json_type_label<> rung for /openapi.json schema generation.
struct OptionalRequest {
    std::optional<int> count;
    std::optional<bool> enabled;
    std::optional<std::string> label;
};
struct OptionalResponse { std::optional<int> count; };

// --- helpers -----------------------------------------------------------------

// Single-chunk ByteStream source. The coroutine frame holds the body copy, so
// the yielded span stays valid for the whole synchronous dispatch call.
[[nodiscard]] static auto body_stream(std::string_view body) -> ByteStream
{
    co_yield std::span<const char>{body.data(), body.size()};
}

// Multi-chunk (1..3 byte) ByteStream — exercises the lexer's boundary glue.
[[nodiscard]] static auto chunked_stream(std::string_view body) -> ByteStream
{
    std::size_t i = 0;
    while (i < body.size()) {
        std::size_t n = 1 + (i % 3);
        if (i + n > body.size()) n = body.size() - i;
        co_yield std::span<const char>{body.data() + i, n};
        i += n;
    }
}

[[nodiscard]] static auto make_head(HttpMethod method, std::string_view path) -> RequestHead
{
    return RequestHead{.method = method, .path = std::string{path}, .headers = {}, .path_params = {}};
}

[[nodiscard]] static auto make_head(HttpMethod method, std::string_view path,
                                    std::vector<std::pair<std::string, std::string>> headers) -> RequestHead
{
    RequestHead head{.method = method, .path = std::string{path}, .headers = {}, .path_params = {}};
    for (auto&& [k, v] : headers) head.headers.emplace(std::move(k), std::move(v));
    return head;
}

TEST(WebRouter, PostEchoParsesBodyAndSerializesResponseDto)
{
    Router router;
    router.post<EchoRequest, EchoResponse>(
        "/api/echo", [](const RequestHead& /*head*/, const EchoRequest& req) -> HandlerResult<EchoResponse> {
            return EchoResponse{std::string{"echo: "} + req.message};
        });

    auto stream = body_stream(R"({"message":"hi"})");
    std::vector<AbortReason> aborts;
    auto head = make_head(HttpMethod::Post, "/api/echo");
    auto resp = router.dispatch(head, stream, [&](AbortReason r) noexcept { aborts.push_back(r); });

    EXPECT_EQ(resp.status, 201);
    EXPECT_EQ(resp.headers.at("Content-Type"), "application/json");
    EXPECT_EQ(resp.body, R"({"message":"echo: hi"})");
    EXPECT_TRUE(aborts.empty());
}

TEST(WebRouter, PostEchoSurvivesChunkedBoundarySplitBody)
{
    Router router;
    router.post<EchoRequest, EchoResponse>(
        "/api/echo", [](const RequestHead& /*head*/, const EchoRequest& req) -> HandlerResult<EchoResponse> {
            return EchoResponse{req.message};
        });

    // "message" key/value gets split across 1..3-byte chunk boundaries.
    auto stream = chunked_stream(R"({"message":"split-across-chunks"})");
    std::vector<AbortReason> aborts;
    auto head = make_head(HttpMethod::Post, "/api/echo");
    auto resp = router.dispatch(head, stream, [&](AbortReason r) noexcept { aborts.push_back(r); });

    EXPECT_EQ(resp.status, 201);
    EXPECT_EQ(resp.body, R"({"message":"split-across-chunks"})");
    EXPECT_TRUE(aborts.empty());
}

TEST(WebRouter, MalformedJsonFiresAbortSignalAndReturns400)
{
    Router router;
    router.post<EchoRequest, EchoResponse>(
        "/api/echo", [](const RequestHead& /*head*/, const EchoRequest& /*req*/) -> HandlerResult<EchoResponse> {
            ADD_FAILURE() << "handler must not run when the body fails to parse";
            return EchoResponse{};
        });

    auto stream = body_stream(R"(not-json-at-all)");
    std::vector<AbortReason> aborts;
    auto head = make_head(HttpMethod::Post, "/api/echo");
    auto resp = router.dispatch(head, stream, [&](AbortReason r) noexcept { aborts.push_back(r); });

    EXPECT_EQ(resp.status, 400);
    EXPECT_NE(resp.body.find(R"("error":"TypeMismatch")"), std::string::npos);
    ASSERT_EQ(aborts.size(), 1U);
    EXPECT_EQ(aborts[0], AbortReason::MalformedJson);
}

TEST(WebRouter, ValidationFailureFiresAbortSignalAndReturns422)
{
    Router router;
    router.post<ShortNameRequest, ShortNameResponse>(
        "/api/short", [](const RequestHead& /*head*/, const ShortNameRequest& /*req*/) -> HandlerResult<ShortNameResponse> {
            ADD_FAILURE() << "handler must not run when Fail-Fast validation rejects";
            return ShortNameResponse{};
        });

    auto stream = body_stream(R"({"name":"ab"})");   // min_length{3} violated
    std::vector<AbortReason> aborts;
    auto head = make_head(HttpMethod::Post, "/api/short");
    auto resp = router.dispatch(head, stream, [&](AbortReason r) noexcept { aborts.push_back(r); });

    EXPECT_EQ(resp.status, 422);
    EXPECT_NE(resp.body.find(R"("error":"ValidationFailed")"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("field":"name")"), std::string::npos);
    ASSERT_EQ(aborts.size(), 1U);
    EXPECT_EQ(aborts[0], AbortReason::ValidationFailed);
}

TEST(WebRouter, GetRouteWithPathParamReachesHandler)
{
    Router router;
    router.get<ArticleResponse>(
        "/api/articles/:slug", [](const RequestHead& head) -> HandlerResult<ArticleResponse> {
            auto slug = path_param(head, "slug");
            if (!slug) return std::unexpected(HandlerError{404, "Not Found", "slug"});
            return ArticleResponse{std::string{*slug}, std::string{*slug}, {}};
        });

    auto stream = body_stream("");
    std::vector<AbortReason> aborts;
    auto head = make_head(HttpMethod::Get, "/api/articles/hello-world");
    auto resp = router.dispatch(head, stream, [&](AbortReason r) noexcept { aborts.push_back(r); });

    EXPECT_EQ(resp.status, 200);
    EXPECT_NE(resp.body.find(R"("slug":"hello-world")"), std::string::npos);
    ASSERT_EQ(aborts.size(), 0U);
}

TEST(WebRouter, HandlerErrorStatusPropagatesAsJsonErrorBody)
{
    Router router;
    router.get<EchoResponse>("/api/boom", [](const RequestHead& /*head*/) -> HandlerResult<EchoResponse> {
        return std::unexpected(HandlerError{409, "Conflict", "username"});
    });

    auto stream = body_stream("");
    auto head = make_head(HttpMethod::Get, "/api/boom");
    auto resp = router.dispatch(head, stream, AbortSignal{[](AbortReason) noexcept {}});

    EXPECT_EQ(resp.status, 409);
    EXPECT_NE(resp.body.find(R"("error":"Conflict")"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("field":"username")"), std::string::npos);
}

TEST(WebRouter, UnknownMethodPathCombinationReturns404)
{
    Router router;
    router.get<EchoResponse>("/api/echo", [](const RequestHead& /*head*/) -> HandlerResult<EchoResponse> {
        return EchoResponse{"ok"};
    });

    auto stream = body_stream("");
    auto head = make_head(HttpMethod::Post, "/api/echo");
    auto resp = router.dispatch(head, stream);

    EXPECT_EQ(resp.status, 404);
}

TEST(WebRouter, OpenapiJsonRouteServesMinimalOpenApi3Spec)
{
    Router router;
    router.post<LoginRequest, LoginResponse>("/api/users/login", [](const RequestHead& /*head*/,
                                                                     const LoginRequest& /*req*/) -> HandlerResult<LoginResponse> {
        return LoginResponse{"alice", "token-1"};
    });
    router.get<EchoResponse>("/api/user", [](const RequestHead& /*head*/) -> HandlerResult<EchoResponse> {
        return EchoResponse{"alice"};
    });
    router.post<ArticleRequest, ArticleResponse>("/api/articles", [](const RequestHead& /*head*/,
                                                                      const ArticleRequest& /*req*/) -> HandlerResult<ArticleResponse> {
        return ArticleResponse{"hello-world", "Hello World", {}};
    });
    router.get<ArticleResponse>("/api/articles/:slug", [](const RequestHead& /*head*/) -> HandlerResult<ArticleResponse> {
        return ArticleResponse{"hello-world", "Hello World", {}};
    });

    auto stream = body_stream("");
    auto head = make_head(HttpMethod::Get, "/openapi.json");
    auto resp = router.dispatch(head, stream);

    EXPECT_EQ(resp.status, 200);
    EXPECT_EQ(resp.headers.at("Content-Type"), "application/json");
    EXPECT_NE(resp.body.find(R"("openapi":"3.1.0")"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("paths":)"), std::string::npos);
    // every registered route (plus the auto route itself) appears in the spec
    EXPECT_NE(resp.body.find(R"("/api/users/login")"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("/api/user")"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("/api/articles")"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("/api/articles/:slug")"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("POST":)"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("GET":)"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("operationId":)"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("requestBody":)"), std::string::npos);
    // the auto route advertises its own GET operation
    EXPECT_NE(resp.body.find(R"("/openapi.json")"), std::string::npos);
}

TEST(WebRouter, RegisteredOpenapiJsonRouteOverridesTheAutomaticOne)
{
    Router router;
    router.get<EchoResponse>("/openapi.json", [](const RequestHead& /*head*/) -> HandlerResult<EchoResponse> {
        return EchoResponse{"custom"};
    });

    auto stream = body_stream("");
    auto head = make_head(HttpMethod::Get, "/openapi.json");
    auto resp = router.dispatch(head, stream);

    EXPECT_EQ(resp.status, 200);
    EXPECT_EQ(resp.body, R"({"message":"custom"})");
}

TEST(WebRouter, MiddlewareChainRunsAroundRouteHandler)
{
    Router router;
    bool middleware_ran = false;
    router.use([&middleware_ran](RequestHead& /*head*/, ByteStream& /*stream*/, const AbortSignal& /*signal*/,
                                 Router::NextFn& next) -> RawResponse {
        middleware_ran = true;
        auto resp = next();
        resp.headers["X-Middleware"] = "ran";
        return resp;
    });
    router.get<EchoResponse>("/api/echo", [](const RequestHead& /*head*/) -> HandlerResult<EchoResponse> {
        return EchoResponse{"ok"};
    });

    auto stream = body_stream("");
    auto head = make_head(HttpMethod::Get, "/api/echo");
    auto resp = router.dispatch(head, stream);

    EXPECT_TRUE(middleware_ran);
    EXPECT_EQ(resp.headers["X-Middleware"], "ran");
    EXPECT_EQ(resp.status, 200);
}

TEST(WebRouter, MiddlewareCanShortCircuitBeforeRouteHandler)
{
    Router router;
    router.use([](RequestHead& /*head*/, ByteStream& /*stream*/, const AbortSignal& /*signal*/,
                  Router::NextFn& /*next*/) -> RawResponse {
        return json_response(401, R"({"error":"Unauthorized"})");
    });
    router.get<EchoResponse>("/api/echo", [](const RequestHead& /*head*/) -> HandlerResult<EchoResponse> {
        ADD_FAILURE() << "route handler must not run when middleware short-circuits";
        return EchoResponse{"ok"};
    });

    auto stream = body_stream("");
    auto head = make_head(HttpMethod::Get, "/api/echo");
    auto resp = router.dispatch(head, stream);

    EXPECT_EQ(resp.status, 401);
}

TEST(WebRouter, OpenapiSpecAccessorMatchesAutoRouteBody)
{
    Router router;
    router.get<EchoResponse>("/api/user", [](const RequestHead& /*head*/) -> HandlerResult<EchoResponse> {
        return EchoResponse{"alice"};
    });

    auto stream = body_stream("");
    auto head = make_head(HttpMethod::Get, "/openapi.json");
    auto via_route = router.dispatch(head, stream);
    auto via_accessor = router.openapi_spec();

    EXPECT_EQ(via_route.status, 200);
    EXPECT_EQ(via_route.body, via_accessor);
}

TEST(WebRouter, AbortSignalDefaultNoopOverloadDispatchesFine)
{
    Router router;
    router.get<EchoResponse>("/api/echo", [](const RequestHead& /*head*/) -> HandlerResult<EchoResponse> {
        return EchoResponse{"ok"};
    });

    // dispatch(head, stream) — no AbortSignal argument at all.
    auto stream = body_stream("");
    auto head = make_head(HttpMethod::Get, "/api/echo");
    auto resp = router.dispatch(head, stream);

    EXPECT_EQ(resp.status, 200);
}

TEST(WebRouter, ContentTypeHeaderIsJsonOnEveryResponseKind)
{
    Router router;
    router.post<EchoRequest, EchoResponse>(
        "/api/echo", [](const RequestHead& /*head*/, const EchoRequest& req) -> HandlerResult<EchoResponse> {
            return EchoResponse{req.message};
        });

    auto stream = body_stream(R"({"message":"x"})");
    auto head = make_head(HttpMethod::Post, "/api/echo");
    auto resp = router.dispatch(head, stream);

    EXPECT_EQ(resp.headers.at("Content-Type"), "application/json");

    stream = body_stream(R"(broken)");
    head = make_head(HttpMethod::Post, "/api/echo");
    resp = router.dispatch(head, stream, AbortSignal{[](AbortReason) noexcept {}});
    EXPECT_EQ(resp.headers.at("Content-Type"), "application/json");
}

TEST(WebRouter, OpenapiJsonSchemaLabelsOptionalFieldElementTypes)
{
    Router router;
    router.post<OptionalRequest, OptionalResponse>(
        "/api/opt", [](const RequestHead& /*head*/, const OptionalRequest& req) -> HandlerResult<OptionalResponse> {
            return OptionalResponse{req.count};
        });

    auto stream = body_stream("");
    auto head = make_head(HttpMethod::Get, "/openapi.json");
    auto resp = router.dispatch(head, stream);

    ASSERT_EQ(resp.status, 200);
    // std::optional<int>/std::optional<bool> must inherit their element type,
    // not the hardcoded "string" fallback.
    EXPECT_NE(resp.body.find(R"("count":{"type":"integer"})"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("enabled":{"type":"boolean"})"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("label":{"type":"string"})"), std::string::npos);
    EXPECT_EQ(resp.body.find(R"("count":{"type":"string"})"), std::string::npos);
    EXPECT_EQ(resp.body.find(R"("enabled":{"type":"string"})"), std::string::npos);
}

TEST(WebRouter, DispatchIsThreadSafeForParallelConstCalls)
{
    Router router;
    router.use([](RequestHead& /*head*/, ByteStream& /*stream*/, const AbortSignal& /*signal*/,
                 Router::NextFn& next) -> RawResponse { return next(); });
    router.get<EchoResponse>("/api/echo", [](const RequestHead& /*head*/) -> HandlerResult<EchoResponse> {
        return EchoResponse{"ok"};
    });
    router.post<EchoRequest, EchoResponse>(
        "/api/echo", [](const RequestHead& /*head*/, const EchoRequest& req) -> HandlerResult<EchoResponse> {
            return EchoResponse{req.message};
        });

    constexpr int kThreads = 8;
    constexpr int kDispatchPerThread = 250;
    std::atomic<int> ok{0};
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&router, &ok, &failures] {
            for (int i = 0; i < kDispatchPerThread; ++i) {
                auto stream = body_stream(R"({"message":"parallel"})");
                auto head = make_head(HttpMethod::Post, "/api/echo");
                auto resp = router.dispatch(head, stream);
                if (resp.status == 201 && resp.body == R"({"message":"parallel"})") ok.fetch_add(1, std::memory_order_relaxed);
                else failures.fetch_add(1, std::memory_order_relaxed);

                auto spec_stream = body_stream("");
                auto spec_head = make_head(HttpMethod::Get, "/openapi.json");
                auto spec_resp = router.dispatch(spec_head, spec_stream);
                if (spec_resp.status == 200 && spec_resp.body.find(R"("openapi":"3.1.0")") != std::string::npos)
                    ok.fetch_add(1, std::memory_order_relaxed);
                else failures.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& th : threads) th.join();

    EXPECT_EQ(failures.load(), 0);
    EXPECT_EQ(ok.load(), kThreads * kDispatchPerThread * 2);
}