// SPDX-License-Identifier: MIT
// examples/realworld/core — Use Cases (Application layer, DDD).
//
// Pure C++: depend on the repository ports + domain entities + codec DTOs only.
// No web_core, no networking headers, no JSON by hand — the api/ layer binds
// these to cpp26_stream::web_core::Router (Wave 2) and transports bind later.

#ifndef REALWORLD_CORE_USE_CASES_HPP
#define REALWORLD_CORE_USE_CASES_HPP

#include "realworld/core/auth_token.hpp"
#include "realworld/core/dto.hpp"
#include "realworld/core/entities.hpp"
#include "realworld/core/repositories.hpp"
#include "realworld/core/slug.hpp"

#include <expected>
#include <memory>
#include <string>

namespace realworld::core {

// --- RegisterUser -----------------------------------------------------------
// Business rule: email and username must be unique across the repository.

class RegisterUserUseCase {
  public:
    explicit RegisterUserUseCase(std::shared_ptr<IUserRepository> users) noexcept
        : users_{std::move(users)}
    {}

    [[nodiscard]] auto execute(const dto::UserRegisterRequest& req) -> std::expected<dto::UserResponse, Error>
    {
        if (users_->find_by_email(req.email)) return std::unexpected(Error{ErrorCode::Conflict, "email already taken"});
        if (users_->find_by_username(req.username))
            return std::unexpected(Error{ErrorCode::Conflict, "username already taken"});

        User user{users_->next_id(), req.username, req.email, req.password, "", ""};
        if (auto err = users_->save(user)) return std::unexpected(*err);
        return dto::UserResponse{user.username, user.email, user.bio, user.image, make_token(user.id)};
    }

  private:
    std::shared_ptr<IUserRepository> users_;
};

// --- LoginUser --------------------------------------------------------------

class LoginUserUseCase {
  public:
    explicit LoginUserUseCase(std::shared_ptr<IUserRepository> users) noexcept : users_{std::move(users)} {}

    [[nodiscard]] auto execute(const dto::UserLoginRequest& req) -> std::expected<dto::UserResponse, Error>
    {
        auto maybe = users_->find_by_email(req.email);
        if (!maybe) return std::unexpected(Error{ErrorCode::Unauthorized, "invalid credentials"});
        const auto& user = *maybe;
        if (user.password_hash != req.password)
            return std::unexpected(Error{ErrorCode::Unauthorized, "invalid credentials"});
        return dto::UserResponse{user.username, user.email, user.bio, user.image, make_token(user.id)};
    }

  private:
    std::shared_ptr<IUserRepository> users_;
};

// --- GetCurrentUser ---------------------------------------------------------
// Token resolution only: "token-<id>" -> user row. The api/ layer owns HTTP
// header extraction (Authorization: Token <token>); this use case stays
// transport-agnostic.

class GetCurrentUserUseCase {
  public:
    explicit GetCurrentUserUseCase(std::shared_ptr<IUserRepository> users) noexcept
        : users_{std::move(users)}
    {}

    [[nodiscard]] auto execute(std::string_view token) -> std::expected<dto::UserResponse, Error>
    {
        const auto id = parse_token(token);
        if (!id) return std::unexpected(Error{ErrorCode::Unauthorized, "invalid token"});
        auto maybe = users_->find_by_id(*id);
        if (!maybe) return std::unexpected(Error{ErrorCode::Unauthorized, "user not found"});
        const auto& user = *maybe;
        return dto::UserResponse{user.username, user.email, user.bio, user.image, make_token(user.id)};
    }

  private:
    std::shared_ptr<IUserRepository> users_;
};

// --- CreateArticle ----------------------------------------------------------
// Requires an authenticated author; slug is generated from the title through
// the domain rule (slug.hpp), tagList flows through as-is (codec parses the
// std::vector<std::string>).

class CreateArticleUseCase {
  public:
    CreateArticleUseCase(std::shared_ptr<IUserRepository> users, std::shared_ptr<IArticleRepository> articles) noexcept
        : users_{std::move(users)}, articles_{std::move(articles)}
    {}

    [[nodiscard]] auto execute(std::string_view author_token, const dto::ArticleCreateRequest& req)
        -> std::expected<dto::ArticleResponse, Error>
    {
        const auto author_id = parse_token(author_token);
        if (!author_id) return std::unexpected(Error{ErrorCode::Unauthorized, "invalid token"});
        if (!users_->find_by_id(*author_id))
            return std::unexpected(Error{ErrorCode::Unauthorized, "author not found"});

        const auto slug = slugify(req.title);
        Article article{articles_->next_id(), slug, req.title, req.description, req.body, req.tagList, *author_id};
        if (auto err = articles_->save(article)) return std::unexpected(*err);
        return dto::ArticleResponse{article.slug, article.title, article.description, article.body, article.tagList};
    }

  private:
    std::shared_ptr<IUserRepository> users_;
    std::shared_ptr<IArticleRepository> articles_;
};

// --- GetArticleBySlug -------------------------------------------------------

class GetArticleBySlugUseCase {
  public:
    explicit GetArticleBySlugUseCase(std::shared_ptr<IArticleRepository> articles) noexcept
        : articles_{std::move(articles)}
    {}

    [[nodiscard]] auto execute(std::string_view slug) -> std::expected<dto::ArticleResponse, Error>
    {
        auto maybe = articles_->find_by_slug(slug);
        if (!maybe) return std::unexpected(Error{ErrorCode::NotFound, "article not found"});
        const auto& article = *maybe;
        return dto::ArticleResponse{article.slug, article.title, article.description, article.body, article.tagList};
    }

  private:
    std::shared_ptr<IArticleRepository> articles_;
};

} // namespace realworld::core

#endif // REALWORLD_CORE_USE_CASES_HPP