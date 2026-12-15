// SPDX-License-Identifier: MIT
// examples/realworld/core — Domain entities (INTENTS.md §2.4, Sample Application
// Domain). Pure domain types: no web_core dependency, no networking headers,
// no manual JSON parsing (codec owns serialization).

#ifndef REALWORLD_CORE_ENTITIES_HPP
#define REALWORLD_CORE_ENTITIES_HPP

#include <cstdint>
#include <string>
#include <vector>

namespace realworld::core {

enum class ErrorCode { Conflict, Unauthorized, NotFound, ValidationFailed };

struct Error {
    ErrorCode code{ErrorCode::ValidationFailed};
    std::string message;
};

struct User {
    std::int64_t id{};
    std::string username;
    std::string email;
    std::string password_hash;
    std::string bio;
    std::string image;
};

struct Article {
    std::int64_t id{};
    std::string slug;
    std::string title;
    std::string description;
    std::string body;
    std::vector<std::string> tagList;
    std::int64_t author_id{};
};

} // namespace realworld::core

#endif // REALWORLD_CORE_ENTITIES_HPP