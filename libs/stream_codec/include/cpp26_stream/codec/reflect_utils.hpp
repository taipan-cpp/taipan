// SPDX-License-Identifier: MIT
// libs/stream_codec — reflection helpers (P2996 / P3394) for g++-16 `-freflection`.
//
// The library target `stream_codec` is built WITHOUT -freflection and never
// instantiates the reflection machinery on concrete types; it only comes
// alive in the consumer TU that passes `target_compile_options(... PRIVATE
// -freflection)` (tests / web_core / examples) — exactly the pattern AGENTS.md
// pins down.
//
// Layers:
//   (A) always-on `consteval`-free type traits: is_optional / is_vector /
//       mapped_type via plain specialisations (no <meta> needed, compiles in
//       TUs without -freflection);
//   (B) g++-16 `-freflection` active (announced as __cpp_impl_reflection in
//       this toolchain; __cpp_reflection and the CMake-pushed
//       CPP26_STREAM_CODEC_REFLECTION are also honoured). The AGENTS.md-verified
//       patterns (verified again with .probe/probe4.cpp on this exact toolchain;
//       namespace-scope promoted arrays + `template for` over them are REJECTED
//       by g++-16 trunk r16-8246 — "expected unqualified-id before ':'"):
//         * every helper that iterates reflected info promotes the
//           `vector<info>` ONCE, as a **local `constexpr auto arr` inside a
//           `consteval` function body** (`reflect_constant_array` right there),
//           and iterates `template for (constexpr auto x : [: arr :])`.
//         * `field_count_v<T>` is a constexpr value whose constant-initialiser
//           calls the consteval counter (probe4: compiles, EXIT=0);
//         * `type_of(annotation)` is `const T`; extract<T> works (re4/re7c);
//         * field names reach compile-time as `const char*` via
//           identifier_of(m).data() (std::string_view is NOT structural for
//           reflect_constant_array in this libstdc++ build).
// Canonical helper names shared by parse_into.hpp and to_json.hpp (Wave 1
// synchronisation): is_optional<> / is_vector<> / mapped_type_t (traits);
// field_count<T>() / field_count_v<T> / field_name<T>() (member introspection);
// has_annotation<T,Annot>() / annotation_value<T,Annot>(fallback). The
// per-member annotation promotion stays a local `constexpr auto` inside the
// caller's `template for` body (AGENTS.md: "info is a template-for variable
// inside the caller") — parse_into.hpp iterates the SAME field_count_v name
// that reflect_utils defines (no second promotion, no shadow names).
// (A)+(B) keep identical signatures in both builds; ODR-safe.

#ifndef CPP26_STREAM_CODEC_REFLECT_UTILS_HPP
#define CPP26_STREAM_CODEC_REFLECT_UTILS_HPP

#include "cpp26_stream/codec/annotations.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <string_view>
#include <type_traits>
#include <vector>

namespace cpp26_stream::codec::reflect {

// --- (A) container-shape traits --------------------------------------------
template <typename T, typename = void>
struct is_optional_impl : std::false_type {};

template <typename U>
struct is_optional_impl<std::optional<U>> : std::true_type {};

template <typename T>
[[nodiscard]] inline constexpr bool is_optional() noexcept
{
    return is_optional_impl<std::remove_cvref_t<T>>::value;
}

template <typename T, typename = void>
struct is_vector_impl : std::false_type {};

template <typename U, typename A>
struct is_vector_impl<std::vector<U, A>> : std::true_type {};

template <typename T>
[[nodiscard]] inline constexpr bool is_vector() noexcept
{
    return is_vector_impl<std::remove_cvref_t<T>>::value;
}

template <typename T>
struct mapped_type { using type = T; };

template <typename U>
struct mapped_type<std::optional<U>> { using type = U; };

template <typename U, typename A>
struct mapped_type<std::vector<U, A>> { using type = U; };

template <typename T>
using mapped_type_t = typename mapped_type<std::remove_cvref_t<T>>::type;

} // namespace cpp26_stream::codec::reflect

#if defined(__cpp_impl_reflection) || defined(__cpp_reflection) || defined(CPP26_STREAM_CODEC_REFLECTION)
#define CPP26_STREAM_CODEC_HAS_REFLECTION 1
#endif

#if CPP26_STREAM_CODEC_HAS_REFLECTION

#include <meta>

namespace cpp26_stream::codec::reflect {

// Single promotion point for the member list of T. g++-16 rejects the
// namespace-scope promoted array + `template for` over it; the local
// `constexpr auto` inside a consteval body is the form probe4 proved to work.
template <typename T>
[[nodiscard]] consteval auto members_array() -> auto
{
    return std::meta::reflect_constant_array(
        std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::current()));
}

// Same single-point rule for type-level annotations of T.
template <typename T, typename Annot>
[[nodiscard]] consteval auto type_annotations() -> auto
{
    return std::meta::reflect_constant_array(std::meta::annotations_of_with_type(^^T, ^^Annot));
}

template <typename T, typename Annot>
[[nodiscard]] consteval bool has_annotation() noexcept
{
    constexpr auto arr = type_annotations<T, Annot>();
    template for (constexpr auto a : [: arr :]) {
        (void)a;
        return true;
    }
    return false;
}

template <typename T, typename Annot>
[[nodiscard]] consteval int annotation_value(int fallback) noexcept
{
    constexpr auto arr = type_annotations<T, Annot>();
    int value = fallback;
    template for (constexpr auto a : [: arr :]) {
        if (value == fallback) {
            constexpr Annot v = std::meta::extract<Annot>(a);
            value = v.value;
        }
    }
    return value;
}

// consteval counter (local promoted array — the verified form).
template <typename T>
[[nodiscard]] consteval auto field_count() -> std::size_t
{
    constexpr auto arr = members_array<T>();
    std::size_t n = 0;
    template for (constexpr auto m : [: arr :]) { ++n; }
    return n;
}

// constexpr value usable from runtime code (constant-initialisation calls the
// consteval counter above; probe4 compiled this form with EXIT=0).
template <typename T>
inline constexpr std::size_t field_count_v = field_count<T>();

template <typename T>
[[nodiscard]] consteval auto field_name(std::size_t index) -> const char*
{
    constexpr auto arr = members_array<T>();
    std::size_t i = 0;
    const char* result = "";
    template for (constexpr auto m : [: arr :]) {
        if (i == index) result = std::meta::identifier_of(m).data();
        ++i;
    }
    return result;
}

} // namespace cpp26_stream::codec::reflect

#else

namespace cpp26_stream::codec::reflect {

template <typename T>
inline constexpr std::size_t field_count_v = 0;

template <typename T, typename Annot>
[[nodiscard]] consteval bool has_annotation() noexcept
{
    return false;
}

template <typename T, typename Annot>
[[nodiscard]] consteval int annotation_value(int fallback) noexcept
{
    return fallback;
}

template <typename T>
[[nodiscard]] inline auto field_count() -> std::size_t
{
    return 0;
}

template <typename T>
[[nodiscard]] inline auto field_name(std::size_t /*index*/) -> const char*
{
    return "";
}

} // namespace cpp26_stream::codec::reflect

#endif

#endif // CPP26_STREAM_CODEC_REFLECT_UTILS_HPP
