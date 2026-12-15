// SPDX-License-Identifier: MIT
// examples/realworld/core — request/response DTOs for the RealWorld routes.
//
// The `[[=cpp26_stream::openapi::...]]` annotations drive codec Fail-Fast
// validation (parse_into) AND feed the minimal OpenAPI schema snippets the
// router reflects off the registered DTOs. No web_core dependency here — the
// app domain may depend on cpp26_stream::codec (INTENTS.md §2.4: manual JSON
// parse/serialize in the app is forbidden; codec owns it).

#ifndef REALWORLD_CORE_DTO_HPP
#define REALWORLD_CORE_DTO_HPP

#include "cpp26_stream/codec/annotations.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace realworld::core::dto {

struct UserRegisterRequest {
    [[=cpp26_stream::openapi::min_length{3}, =cpp26_stream::openapi::max_length{64}]] std::string username;
    [[=cpp26_stream::openapi::min_length{1}]] std::string email;
    [[=cpp26_stream::openapi::min_length{1}]] std::string password;
};

struct UserLoginRequest {
    [[=cpp26_stream::openapi::min_length{1}]] std::string email;
    [[=cpp26_stream::openapi::min_length{1}]] std::string password;
};

struct UserResponse {
    std::string username;
    std::string email;
    std::string bio;
    std::string image;
    std::string token;
};

struct ArticleCreateRequest {
    [[=cpp26_stream::openapi::min_length{1}]] std::string title;
    std::string description;
    [[=cpp26_stream::openapi::min_length{1}]] std::string body;
    std::vector<std::string> tagList;
};

struct ArticleResponse {
    std::string slug;
    std::string title;
    std::string description;
    std::string body;
    std::vector<std::string> tagList;
};

} // namespace realworld::core::dto

#endif // REALWORLD_CORE_DTO_HPP