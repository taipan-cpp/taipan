// SPDX-License-Identifier: MIT
// examples/realworld/tests/test_realworld_api.cpp — Wave 2 GTest suite for the
// RealWorld HTTP surface.
//
// Drives Router::dispatch(...) purely in memory (RequestHead + ByteStream
// chunks + a recording AbortSignal — no sockets): the full RealWorld scenario
// (register -> login -> current user -> create article with tags -> read by
// slug -> 401 without a token) plus the router-level abort behaviour and the
// /openapi.json route.

#include "cpp26_stream/web/ports.hpp"
#include "cpp26_stream/web/router.hpp"

#include "cpp26_stream/codec/generator.hpp"
#include "cpp26_stream/codec/json_lexer.hpp"
#include "cpp26_stream/codec/parse_into.hpp"
#include "cpp26_stream/codec/to_json.hpp"

#include "realworld/api/routes.hpp"
#include "realworld/core/dto.hpp"
#include "realworld/core/in_memory.hpp"
#include "realworld/core/use_cases.hpp"

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace cpp26_stream::web;
namespace core = realworld::core;

// --- ByteStream helpers (in memory, chunked like a real adapter would feed) --

[[nodiscard]] static auto body_stream(std::string_view body) -> ByteStream
{
    co_yield std::span<const char>{body.data(), body.size()};
}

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

[[nodiscard]] static auto auth_head(HttpMethod method, std::string_view path, std::string_view token) -> RequestHead
{
    return make_head(method, path, {{"Authorization", std::string{"Token "} + std::string{token}}});
}

// codec round-trip helper to pull the token out of a JSON response body without
// hand-parsing (INTENTS.md §2.4: the app never parses JSON by hand).
[[nodiscard]] static auto extract_token(std::string_view body) -> std::string
{
    auto stream = body_stream(body);
    auto lexed = cpp26_stream::codec::json_lex(stream);
    cpp26_stream::codec::event_stream es{lexed};
    auto parsed = cpp26_stream::codec::parse_into<core::dto::UserResponse>(es);
    return parsed ? std::move(parsed->token) : std::string{};
}

// --- fixture ----------------------------------------------------------------

class RealWorldApi : public ::testing::Test {
  protected:
    void SetUp() override
    {
        users_ = std::make_shared<core::InMemoryUserRepository>();
        articles_ = std::make_shared<core::InMemoryArticleRepository>();
        realworld::api::register_realworld_routes(router_, users_, articles_);
    }

    [[nodiscard]] auto register_alice() -> std::string
    {
        auto stream = body_stream(R"({"username":"alice","email":"alice@example.com","password":"secret"})");
        auto head = make_head(HttpMethod::Post, "/api/users");
        auto resp = router_.dispatch(head, stream);
        EXPECT_EQ(resp.status, 201);
        return extract_token(resp.body);
    }

    std::shared_ptr<core::InMemoryUserRepository> users_;
    std::shared_ptr<core::InMemoryArticleRepository> articles_;
    cpp26_stream::web::Router router_;
};

// --- full RealWorld scenario ------------------------------------------------

TEST_F(RealWorldApi, FullScenarioRegisterLoginArticleAndReadBySlug)
{
    // 1. POST /api/users -> 201 with token
    const auto token = register_alice();
    ASSERT_FALSE(token.empty());

    // 2. POST /api/users/login -> 200 with a (new) token
    auto login_stream = body_stream(R"({"email":"alice@example.com","password":"secret"})");
    auto login_head = make_head(HttpMethod::Post, "/api/users/login");
    auto login_resp = router_.dispatch(login_head, login_stream);
    EXPECT_EQ(login_resp.status, 200);
    const auto login_token = extract_token(login_resp.body);
    ASSERT_FALSE(login_token.empty());

    // 3. GET /api/user with Authorization: Token <token> -> 200
    auto user_stream = body_stream("");
    auto user_head = auth_head(HttpMethod::Get, "/api/user", login_token);
    auto user_resp = router_.dispatch(user_head, user_stream);
    EXPECT_EQ(user_resp.status, 200);
    EXPECT_NE(user_resp.body.find(R"("username":"alice")"), std::string::npos);

    // 4. GET /api/user without a header -> 401
    auto noauth_stream = body_stream("");
    auto noauth_head = make_head(HttpMethod::Get, "/api/user");
    auto noauth_resp = router_.dispatch(noauth_head, noauth_stream);
    EXPECT_EQ(noauth_resp.status, 401);
    EXPECT_NE(noauth_resp.body.find(R"("error":"Unauthorized")"), std::string::npos);

    // 5. POST /api/articles with token, title + tagList -> 201, slug generated
    auto article_stream =
        body_stream(R"({"title":"Hello World","description":"short","body":"text","tagList":["c++26","coroutines"]})");
    auto article_head = auth_head(HttpMethod::Post, "/api/articles", login_token);
    auto article_resp = router_.dispatch(article_head, article_stream);
    EXPECT_EQ(article_resp.status, 201);
    EXPECT_NE(article_resp.body.find(R"("slug":"hello-world")"), std::string::npos);
    EXPECT_NE(article_resp.body.find(R"("tagList":["c++26","coroutines"])"), std::string::npos);

    // 6. GET /api/articles/hello-world -> 200 with slug + tags
    auto read_stream = body_stream("");
    auto read_head = make_head(HttpMethod::Get, "/api/articles/hello-world");
    auto read_resp = router_.dispatch(read_head, read_stream);
    EXPECT_EQ(read_resp.status, 200);
    EXPECT_NE(read_resp.body.find(R"("slug":"hello-world")"), std::string::npos);
    EXPECT_NE(read_resp.body.find(R"("tagList":["c++26","coroutines"])"), std::string::npos);

    // 7. GET /api/articles/does-not-exist -> 404
    auto miss_stream = body_stream("");
    auto miss_head = make_head(HttpMethod::Get, "/api/articles/does-not-exist");
    auto miss_resp = router_.dispatch(miss_head, miss_stream);
    EXPECT_EQ(miss_resp.status, 404);

    // 8. duplicate registration of alice -> 422 (email uniqueness)
    auto dup_stream = body_stream(R"({"username":"alice2","email":"alice@example.com","password":"secret"})");
    auto dup_head = make_head(HttpMethod::Post, "/api/users");
    auto dup_resp = router_.dispatch(dup_head, dup_stream);
    EXPECT_EQ(dup_resp.status, 422);

    // 9. POST /api/articles with no Authorization header -> 401
    auto noauth_article_stream =
        body_stream(R"({"title":"No Auth","description":"d","body":"b","tagList":[]})");
    auto noauth_article_head = make_head(HttpMethod::Post, "/api/articles");
    auto noauth_article_resp = router_.dispatch(noauth_article_head, noauth_article_stream);
    EXPECT_EQ(noauth_article_resp.status, 401);
}

// --- router-level abort behaviour (route binding, malformed body) -----------

TEST_F(RealWorldApi, MalformedArticleBodyFiresAbortSignalAndReturns400)
{
    auto stream = body_stream(R"({"title":"hi" broken json)");
    std::vector<AbortReason> aborts;
    auto head = auth_head(HttpMethod::Post, "/api/articles", "token-1");
    auto resp = router_.dispatch(head, stream, [&](AbortReason r) noexcept { aborts.push_back(r); });

    EXPECT_EQ(resp.status, 400);
    ASSERT_EQ(aborts.size(), 1U);
    EXPECT_EQ(aborts[0], AbortReason::MalformedJson);
}

TEST_F(RealWorldApi, ShortUsernameFiresValidationAbortSignalAndReturns422)
{
    auto stream = body_stream(R"({"username":"ab","email":"ab@example.com","password":"secret"})");
    std::vector<AbortReason> aborts;
    auto head = make_head(HttpMethod::Post, "/api/users");
    auto resp = router_.dispatch(head, stream, [&](AbortReason r) noexcept { aborts.push_back(r); });

    EXPECT_EQ(resp.status, 422);
    EXPECT_NE(resp.body.find(R"("error":"ValidationFailed")"), std::string::npos);
    ASSERT_EQ(aborts.size(), 1U);
    EXPECT_EQ(aborts[0], AbortReason::ValidationFailed);
}

// --- /openapi.json via the bound RealWorld router ---------------------------

TEST_F(RealWorldApi, OpenapiJsonContainsRegisteredRealWorldRoutes)
{
    auto stream = body_stream("");
    auto head = make_head(HttpMethod::Get, "/openapi.json");
    auto resp = router_.dispatch(head, stream);

    EXPECT_EQ(resp.status, 200);
    EXPECT_EQ(resp.headers.at("Content-Type"), "application/json");
    EXPECT_NE(resp.body.find(R"("openapi":"3.1.0")"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("/api/users")"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("/api/users/login")"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("/api/user")"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("/api/articles")"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("/api/articles/:slug")"), std::string::npos);
    EXPECT_NE(resp.body.find(R"("operationId":)"), std::string::npos);
}

TEST_F(RealWorldApi, ChunkedBodyRoundTripsThroughRouterAndCodec)
{
    // alice must exist before the login route can succeed.
    [[maybe_unused]] const auto token = register_alice();

    // The login JSON is split across 1..3-byte chunk boundaries end-to-end.
    auto stream = chunked_stream(R"({"email":"alice@example.com","password":"secret"})");
    auto head = make_head(HttpMethod::Post, "/api/users/login");
    std::vector<AbortReason> aborts;
    auto resp = router_.dispatch(head, stream, [&](AbortReason r) noexcept { aborts.push_back(r); });

    EXPECT_EQ(resp.status, 200);
    EXPECT_TRUE(aborts.empty());
    EXPECT_NE(resp.body.find(R"("username":"alice")"), std::string::npos);
}

TEST_F(RealWorldApi, UnknownRouteReturns404AndNeverFiresAbort)
{
    auto stream = body_stream("");
    auto head = make_head(HttpMethod::Get, "/api/unknown");
    std::vector<AbortReason> aborts;
    auto resp = router_.dispatch(head, stream, [&](AbortReason r) noexcept { aborts.push_back(r); });

    EXPECT_EQ(resp.status, 404);
    EXPECT_TRUE(aborts.empty());
}