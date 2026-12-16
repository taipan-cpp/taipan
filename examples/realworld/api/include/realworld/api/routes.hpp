// SPDX-License-Identifier: MIT
// examples/realworld/api — route bindings for taipan::core::Router.
//
// The api/ layer is the ONLY place the RealWorld application touches
// web_core (INTENTS.md §2.4: domain/application stay transport-free). It
// registers the typed routes and maps core::Error codes onto HTTP statuses:
//   Conflict     -> 422 (RealWorld profile uniqueness violation)
//   Unauthorized -> 401
//   NotFound     -> 404
//
// Handlers stay thin: extract transport facts (Authorization header, :slug
// path param), call a use case, return HandlerResult<Dto>. No JSON by hand.

#ifndef REALWORLD_API_ROUTES_HPP
#define REALWORLD_API_ROUTES_HPP

#include "realworld/core/dto.hpp"
#include "realworld/core/use_cases.hpp"

#include "taipan/web/ports.hpp"
#include "taipan/web/router.hpp"

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace realworld::api {

[[nodiscard]] inline auto to_handler_error(const core::Error& err) -> taipan::core::HandlerError
{
    int status = 422;
    switch (err.code) {
    case core::ErrorCode::Conflict:        status = 422; break;
    case core::ErrorCode::Unauthorized:   status = 401; break;
    case core::ErrorCode::NotFound:       status = 404; break;
    case core::ErrorCode::ValidationFailed: status = 422; break;
    }
    return taipan::core::HandlerError{status, err.message, ""};
}

// Extracts "Token <token>" from the Authorization header. Returns the empty
// string (-> 401 at the call site) when the header is missing or malformed.
[[nodiscard]] inline auto bearer_token(const taipan::core::RequestHead& head) -> std::string
{
    const auto auth = taipan::core::get_header(head, "Authorization");
    if (!auth) return {};
    std::string_view value = *auth;
    constexpr std::string_view prefix = "Token ";
    if (!value.starts_with(prefix)) return {};
    return std::string{value.substr(prefix.size())};
}

inline void register_realworld_routes(taipan::core::Router& router,
                                       std::shared_ptr<core::IUserRepository> users,
                                       std::shared_ptr<core::IArticleRepository> articles)
{
    using taipan::core::HandlerResult;

    // POST /api/users — registration with uniqueness checks -> 201
    router.post<core::dto::UserRegisterRequest, core::dto::UserResponse>(
        "/api/users",
        [users](const taipan::core::RequestHead& /*head*/,
                const core::dto::UserRegisterRequest& req) -> HandlerResult<core::dto::UserResponse> {
            core::RegisterUserUseCase uc{users};
            auto result = uc.execute(req);
            if (!result) return std::unexpected(to_handler_error(result.error()));
            return *result;
        },
        201);

    // POST /api/users/login -> 200
    router.post<core::dto::UserLoginRequest, core::dto::UserResponse>(
        "/api/users/login",
        [users](const taipan::core::RequestHead& /*head*/,
                const core::dto::UserLoginRequest& req) -> HandlerResult<core::dto::UserResponse> {
            core::LoginUserUseCase uc{users};
            auto result = uc.execute(req);
            if (!result) return std::unexpected(to_handler_error(result.error()));
            return *result;
        },
        200);

    // GET /api/user — Authorization: Token <token> check -> 200 / 401
    router.get<core::dto::UserResponse>(
        "/api/user", [users](const taipan::core::RequestHead& head) -> HandlerResult<core::dto::UserResponse> {
            const auto token = bearer_token(head);
            if (token.empty()) return std::unexpected(taipan::core::HandlerError{401, "Unauthorized", ""});
            core::GetCurrentUserUseCase uc{users};
            auto result = uc.execute(token);
            if (!result) return std::unexpected(to_handler_error(result.error()));
            return *result;
        });

    // POST /api/articles — requires authorization, slug from title, tagList -> 201
    router.post<core::dto::ArticleCreateRequest, core::dto::ArticleResponse>(
        "/api/articles",
        [users, articles](const taipan::core::RequestHead& head,
                          const core::dto::ArticleCreateRequest& req) -> HandlerResult<core::dto::ArticleResponse> {
            const auto token = bearer_token(head);
            if (token.empty()) return std::unexpected(taipan::core::HandlerError{401, "Unauthorized", ""});
            core::CreateArticleUseCase uc{users, articles};
            auto result = uc.execute(token, req);
            if (!result) return std::unexpected(to_handler_error(result.error()));
            return *result;
        },
        201);

    // GET /api/articles/:slug -> 200 / 404
    router.get<core::dto::ArticleResponse>(
        "/api/articles/:slug",
        [articles](const taipan::core::RequestHead& head) -> HandlerResult<core::dto::ArticleResponse> {
            const auto slug = taipan::core::path_param(head, "slug");
            if (!slug) return std::unexpected(taipan::core::HandlerError{404, "Not Found", "slug"});
            core::GetArticleBySlugUseCase uc{articles};
            auto result = uc.execute(*slug);
            if (!result) return std::unexpected(to_handler_error(result.error()));
            return *result;
        });
}

} // namespace realworld::api

#endif // REALWORLD_API_ROUTES_HPP