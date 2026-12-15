// SPDX-License-Identifier: MIT
// examples/realworld/core — thread-safe InMemory repository implementations
// (Wave-2 persistence adapter). Guarded by std::shared_mutex; safe to share
// across threads (the full-scenario API test exercises concurrent dispatch).

#ifndef REALWORLD_CORE_IN_MEMORY_HPP
#define REALWORLD_CORE_IN_MEMORY_HPP

#include "realworld/core/repositories.hpp"

#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <utility>

namespace realworld::core {

class InMemoryUserRepository final : public IUserRepository {
  public:
    [[nodiscard]] auto next_id() -> std::int64_t override
    {
        std::unique_lock lock{mutex_};
        return next_id_++;
    }

    [[nodiscard]] auto find_by_id(std::int64_t id) const -> std::optional<User> override
    {
        std::shared_lock lock{mutex_};
        auto it = users_.find(id);
        return it != users_.end() ? std::optional<User>{it->second} : std::nullopt;
    }

    [[nodiscard]] auto find_by_username(std::string_view username) const -> std::optional<User> override
    {
        std::shared_lock lock{mutex_};
        auto it = by_username_.find(username);
        if (it == by_username_.end()) return std::nullopt;
        auto row = users_.find(it->second);
        return row != users_.end() ? std::optional<User>{row->second} : std::nullopt;
    }

    [[nodiscard]] auto find_by_email(std::string_view email) const -> std::optional<User> override
    {
        std::shared_lock lock{mutex_};
        auto it = by_email_.find(email);
        if (it == by_email_.end()) return std::nullopt;
        auto row = users_.find(it->second);
        return row != users_.end() ? std::optional<User>{row->second} : std::nullopt;
    }

    [[nodiscard]] auto save(const User& user) -> std::optional<Error> override
    {
        std::unique_lock lock{mutex_};
        for (const auto& [id, row] : users_) {
            if (row.email == user.email && row.id != user.id)
                return Error{ErrorCode::Conflict, "email already taken"};
            if (row.username == user.username && row.id != user.id)
                return Error{ErrorCode::Conflict, "username already taken"};
        }
        const auto id = user.id;
        if (id == 0) return Error{ErrorCode::Conflict, "user has no id"};
        users_[id] = user;
        by_username_[user.username] = id;
        by_email_[user.email] = id;
        return std::nullopt;
    }

  private:
    mutable std::shared_mutex mutex_;
    std::map<std::int64_t, User> users_;
    std::map<std::string, std::int64_t, std::less<>> by_username_;
    std::map<std::string, std::int64_t, std::less<>> by_email_;
    std::int64_t next_id_{1};
};

class InMemoryArticleRepository final : public IArticleRepository {
  public:
    [[nodiscard]] auto next_id() -> std::int64_t override
    {
        std::unique_lock lock{mutex_};
        return next_id_++;
    }

    [[nodiscard]] auto find_by_slug(std::string_view slug) const -> std::optional<Article> override
    {
        std::shared_lock lock{mutex_};
        auto it = by_slug_.find(slug);
        if (it == by_slug_.end()) return std::nullopt;
        auto row = articles_.find(it->second);
        return row != articles_.end() ? std::optional<Article>{row->second} : std::nullopt;
    }

    [[nodiscard]] auto save(const Article& article) -> std::optional<Error> override
    {
        std::unique_lock lock{mutex_};
        articles_[article.id] = article;
        by_slug_[article.slug] = article.id;
        return std::nullopt;
    }

  private:
    mutable std::shared_mutex mutex_;
    std::map<std::int64_t, Article> articles_;
    std::map<std::string, std::int64_t, std::less<>> by_slug_;
    std::int64_t next_id_{1};
};

} // namespace realworld::core

#endif // REALWORLD_CORE_IN_MEMORY_HPP