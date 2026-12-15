// SPDX-License-Identifier: MIT
// examples/realworld/core — slug generation (domain rule for articles).
// Deterministic: lowercase ASCII, runs of non-alphanumerics collapse into a
// single '-', leading/trailing '-' trimmed, "article" fallback for empty input.

#ifndef REALWORLD_CORE_SLUG_HPP
#define REALWORLD_CORE_SLUG_HPP

#include <cctype>
#include <string>
#include <string_view>

namespace realworld::core {

[[nodiscard]] inline auto slugify(std::string_view title) -> std::string
{
    std::string out;
    out.reserve(title.size());
    bool hyphen_pending = false;
    for (unsigned char c : title) {
        if (std::isalnum(c) != 0) {
            out += static_cast<char>(std::tolower(c));
            hyphen_pending = false;
        } else if (!out.empty() && !hyphen_pending) {
            out += '-';
            hyphen_pending = true;
        }
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    return out.empty() ? std::string{"article"} : out;
}

} // namespace realworld::core

#endif // REALWORLD_CORE_SLUG_HPP