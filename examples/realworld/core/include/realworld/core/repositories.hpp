// SPDX-License-Identifier: MIT
// examples/realworld/core — repository interfaces (persistence ports, DDD).
// The InMemory implementations (in_memory.hpp) are the Wave-2 adapter; a real
// SQL adapter would slot in here in a later wave without touching use cases.

#ifndef REALWORLD_CORE_REPOSITORIES_HPP
#define REALWORLD_CORE_REPOSITORIES_HPP

#include "realworld/core/entities.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

namespace realworld::core {

class IUserRepository {
  public:
    virtual ~IUserRepository() = default;

    [[nodiscard]] virtual auto next_id() -> std::int64_t = 0;
    [[nodiscard]] virtual auto find_by_id(std::int64_t id) const -> std::optional<User> = 0;
    [[nodiscard]] virtual auto find_by_username(std::string_view username) const -> std::optional<User> = 0;
    [[nodiscard]] virtual auto find_by_email(std::string_view email) const -> std::optional<User> = 0;
    // save returns std::nullopt on success, or an Error (Conflict) when a
    // uniqueness rule (email/username) would be violated by another row.
    [[nodiscard]] virtual auto save(const User& user) -> std::optional<Error> = 0;
};

class IArticleRepository {
  public:
    virtual ~IArticleRepository() = default;

    [[nodiscard]] virtual auto next_id() -> std::int64_t = 0;
    [[nodiscard]] virtual auto find_by_slug(std::string_view slug) const -> std::optional<Article> = 0;
    [[nodiscard]] virtual auto save(const Article& article) -> std::optional<Error> = 0;
};

} // namespace realworld::core

#endif // REALWORLD_CORE_REPOSITORIES_HPP