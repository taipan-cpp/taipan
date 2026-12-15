// SPDX-License-Identifier: MIT
// examples/realworld/core — tiny token codec for the in-memory identity check
// (GET /api/user, POST /api/articles). "token-<id>" — enough to drive the
// RealWorld routes in Wave 2 without any crypto dependency; a real JWT adapter
// would slot in behind a port in a later wave.

#ifndef REALWORLD_CORE_AUTH_TOKEN_HPP
#define REALWORLD_CORE_AUTH_TOKEN_HPP

#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace realworld::core {

[[nodiscard]] inline auto make_token(std::int64_t id) -> std::string
{
    return "token-" + std::to_string(id);
}

[[nodiscard]] inline auto parse_token(std::string_view token) -> std::optional<std::int64_t>
{
    constexpr std::string_view prefix = "token-";
    if (!token.starts_with(prefix)) return std::nullopt;
    const auto rest = token.substr(prefix.size());
    if (rest.empty()) return std::nullopt;
    std::int64_t id{};
    const auto [ptr, ec] = std::from_chars(rest.data(), rest.data() + rest.size(), id);
    if (ec != std::errc{} || ptr != rest.data() + rest.size()) return std::nullopt;
    return id;
}

} // namespace realworld::core

#endif // REALWORLD_CORE_AUTH_TOKEN_HPP