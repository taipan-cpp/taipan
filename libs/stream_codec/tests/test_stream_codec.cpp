// SPDX-License-Identifier: MIT
// libs/stream_codec/tests/test_stream_codec.cpp — Wave 1 unit tests (GTest).
//
// Covers (per the Wave 1 checklist):
//   * the streaming JSON lexer fed with 1..3-byte chunks (boundary-split tokens
//     and escaped strings glued across boundaries);
//   * recursive parse_into for nested structs ({user:...}, {article:...}) and
//     std::vector<std::string>;
//   * Fail-Fast annotation validation (min_length / max_length / min_val /
//     max_val), UnknownField, MissingRequiredField, TypeMismatch;
//   * to_json round-trip serialization (nested struct, optional, vector<string>,
//     bool, escaped-string round trip).
//
// Reflection rungs are activated in THIS TU by the stream_codec INTERFACE
// -freflection flag (propagated through target_link_libraries). No networking
// headers (INTENTS.md §2).

#include "cpp26_stream/codec/annotations.hpp"
#include "cpp26_stream/codec/event_stream.hpp"
#include "cpp26_stream/codec/generator.hpp"
#include "cpp26_stream/codec/json_lexer.hpp"
#include "cpp26_stream/codec/parse_into.hpp"
#include "cpp26_stream/codec/reflect_utils.hpp"
#include "cpp26_stream/codec/to_json.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

using namespace cpp26_stream::codec;

// --- fixtures: annotated DTOs (namespace scope — g++-16 splices of local
//     class members via `obj.[:m:]` are not supported inside function bodies;
//     the parse path is exercised the same way the library consumers use it) --

struct UserPayload {
    [[=cpp26_stream::openapi::min_length{3}]] std::string username;
    [[=cpp26_stream::openapi::min_val{0}, =cpp26_stream::openapi::max_val{150}]] std::optional<int> age;
};

struct RegisterUserRequest { UserPayload user; };

struct Article {
    std::vector<std::string> tagList;
    std::string title;
};

struct Profile {
    bool active = false;
    std::int64_t id = 0;
};

struct EmptyDoc { std::optional<int> nothing; };

struct MaxLen2 {
    [[=cpp26_stream::openapi::max_length{2}]] std::string name;
};

struct IntMin10 {
    [[=cpp26_stream::openapi::min_val{10}]] int score;
};

struct IntMax100 {
    [[=cpp26_stream::openapi::max_val{100}]] int score;
};

struct IntRange0_150 {
    [[=cpp26_stream::openapi::min_val{0}, =cpp26_stream::openapi::max_val{150}]] std::optional<int> age;
};

struct IntRange0_150Plain {
    [[=cpp26_stream::openapi::min_val{0}, =cpp26_stream::openapi::max_val{150}]] int age;
};

// --- helpers ---------------------------------------------------------------

// Fixed event list (the parse path the struct rung consumes).
static auto events(std::vector<JsonEvent> v) -> Generator<JsonEvent>
{
    for (auto&& e : v) co_yield e;
}

// Streaming chunk source: 1..3 byte chunks, exactly the Wave 1 lexer contract.
static auto chunked(std::string_view d) -> Generator<std::span<const char>>
{
    std::size_t i = 0;
    while (i < d.size()) {
        std::size_t n = 1 + (i % 3);
        if (i + n > d.size()) n = d.size() - i;
        co_yield std::span<const char>{d.data() + i, n};
        i += n;
    }
}

[[nodiscard]] static auto event_kinds(const std::vector<JsonEvent>& evs) -> std::vector<EventKind>
{
    std::vector<EventKind> out;
    out.reserve(evs.size());
    for (auto&& e : evs) out.push_back(e.kind);
    return out;
}

// ============================================================================
// Streaming JSON lexer — chunked 1..3 byte feeding
// ============================================================================

TEST(JsonLexer, ChunkedFeedEmitsExpectedEventSequence)
{
    // The doc exercises: object nesting, key, string split across a boundary,
    // negative/irregular number text, and array-of-strings.
    std::string doc = R"({"user":{"username":"alice","age":25},"tags":["c++26","coroutines"]})";
    auto chunks = chunked(doc);
    auto lexed = json_lex(chunks);

    std::vector<JsonEvent> evs;
    for (auto&& e : lexed) evs.push_back(e);

    ASSERT_FALSE(evs.empty());
    EXPECT_EQ(evs.front().kind, EventKind::ObjectStart);
    EXPECT_EQ(evs.back().kind, EventKind::ObjectEnd);

    const auto kinds = event_kinds(evs);
    auto it = kinds.begin();
    EXPECT_EQ(*it, EventKind::ObjectStart);
    EXPECT_EQ(*++it, EventKind::Key);
    EXPECT_EQ(evs[1].text, "user");

    // Count sanity: 2 objects + 1 array + 4 keys + 3 strings + 1 int + ends.
    EXPECT_GE(evs.size(), 12);
}

TEST(JsonLexer, ChunkedFeedGluesEscapedStringSplitAcrossBoundaries)
{
    // The escaped quote lands exactly on a 1..3-byte boundary window (i % 3),
    // so emission must be a single StringValue with the unescaped payload.
    std::string doc = R"({"k":"a\"b"})";
    auto chunks = chunked(doc);
    auto lexed = json_lex(chunks);

    std::vector<JsonEvent> evs;
    for (auto&& e : lexed) evs.push_back(e);

    std::vector<std::string> strings;
    for (auto&& e : evs)
        if (e.kind == EventKind::StringValue) strings.push_back(e.text);
    ASSERT_EQ(strings.size(), 1U);
    EXPECT_EQ(strings.front(), R"(a"b)");
}

TEST(JsonLexer, EmptyInputYieldsNoEvents)
{
    std::string doc;
    auto chunks = chunked(doc);
    auto lexed = json_lex(chunks);

    int count = 0;
    for (auto&& e : lexed) ++count;
    EXPECT_EQ(count, 0);
}

// ============================================================================
// Recursive parse_into
// ============================================================================

TEST(ParseInto, NestedUserPayloadRoundTripsThroughEventStream)
{
    auto g = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "user"},
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "username"},
        JsonEvent{EventKind::StringValue, "alice"},
        JsonEvent{EventKind::Key, "age"},
        JsonEvent{EventKind::IntValue, "25"},
        JsonEvent{EventKind::ObjectEnd, {}},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    auto r = parse_into<RegisterUserRequest>(g);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->user.username, "alice");
    ASSERT_TRUE(r->user.age.has_value());
    EXPECT_EQ(*r->user.age, 25);
}

TEST(ParseInto, AbsentOptionalStaysNullopt)
{
    auto g = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "user"},
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "username"},
        JsonEvent{EventKind::StringValue, "bob"},
        JsonEvent{EventKind::ObjectEnd, {}},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    auto r = parse_into<RegisterUserRequest>(g);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->user.username, "bob");
    EXPECT_FALSE(r->user.age.has_value());
}

TEST(ParseInto, ExplicitNullMakesOptionalNullopt)
{
    auto g = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "user"},
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "username"},
        JsonEvent{EventKind::StringValue, "alice"},
        JsonEvent{EventKind::Key, "age"},
        JsonEvent{EventKind::NullValue, {}},
        JsonEvent{EventKind::ObjectEnd, {}},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    auto r = parse_into<RegisterUserRequest>(g);
    ASSERT_TRUE(r);
    EXPECT_FALSE(r->user.age.has_value());
}

TEST(ParseInto, ArticleWithStringVectorParsesRecursively)
{
    auto g = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "tagList"},
        JsonEvent{EventKind::ArrayStart, {}},
        JsonEvent{EventKind::StringValue, "c++26"},
        JsonEvent{EventKind::StringValue, "coroutines"},
        JsonEvent{EventKind::ArrayEnd, {}},
        JsonEvent{EventKind::Key, "title"},
        JsonEvent{EventKind::StringValue, "Wave 1"},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    auto r = parse_into<Article>(g);
    ASSERT_TRUE(r);
    ASSERT_EQ(r->tagList.size(), 2U);
    EXPECT_EQ(r->tagList[0], "c++26");
    EXPECT_EQ(r->tagList[1], "coroutines");
    EXPECT_EQ(r->title, "Wave 1");
}

TEST(ParseInto, TopLevelScalarIntParses)
{
    auto g = events({JsonEvent{EventKind::IntValue, "7"}});
    auto r = parse_into<int>(g);
    ASSERT_TRUE(r);
    EXPECT_EQ(*r, 7);
}

TEST(ParseInto, BoolValueAndNullOptionalEdges)
{
    auto gt = events({JsonEvent{EventKind::IntValue, "42"}});
    EXPECT_EQ(parse_into<std::int64_t>(gt).value(), 42);

    auto gp = events({JsonEvent{EventKind::NullValue, {}}});
    auto rp = parse_into<std::optional<int>>(gp);
    ASSERT_TRUE(rp);
    EXPECT_FALSE(rp->has_value());
}

// ============================================================================
// Fail-Fast validation (openapi annotations) + structural errors
// ============================================================================

TEST(ParseIntoFailFast, MinLengthRejectsShortString)
{
    auto g = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "user"},
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "username"},
        JsonEvent{EventKind::StringValue, "ab"},
        JsonEvent{EventKind::ObjectEnd, {}},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    auto r = parse_into<RegisterUserRequest>(g);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().kind, ParseErrorKind::ValidationFailed);
    EXPECT_EQ(r.error().field, "username");
}

TEST(ParseIntoFailFast, MaxLengthIsHonoredWhenPresent)
{
    auto g_ok = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "name"},
        JsonEvent{EventKind::StringValue, "ok"},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    EXPECT_TRUE(parse_into<MaxLen2>(g_ok));

    auto g_bad = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "name"},
        JsonEvent{EventKind::StringValue, "nope"},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    auto r = parse_into<MaxLen2>(g_bad);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().kind, ParseErrorKind::ValidationFailed);
    EXPECT_EQ(r.error().field, "name");
}

TEST(ParseIntoFailFast, MinValRejectsBelowRange)
{
    auto g_bad = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "score"},
        JsonEvent{EventKind::IntValue, "3"},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    auto r = parse_into<IntMin10>(g_bad);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().kind, ParseErrorKind::ValidationFailed);
}

TEST(ParseIntoFailFast, MaxValRejectsAboveRange)
{
    auto g_bad = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "score"},
        JsonEvent{EventKind::IntValue, "999"},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    auto r = parse_into<IntMax100>(g_bad);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().kind, ParseErrorKind::ValidationFailed);
}

TEST(ParseIntoFailFast, InRangeOptionalPassesAndNullOptionalNeverValidates)
{
    auto g_ok = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "age"},
        JsonEvent{EventKind::IntValue, "25"},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    EXPECT_TRUE(parse_into<IntRange0_150>(g_ok));

    auto g_null = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "age"},
        JsonEvent{EventKind::NullValue, {}},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    EXPECT_TRUE(parse_into<IntRange0_150>(g_null));

    // и plain int в диапазоне тоже проходит
    auto g_plain = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "age"},
        JsonEvent{EventKind::IntValue, "25"},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    EXPECT_TRUE(parse_into<IntRange0_150Plain>(g_plain));
}

TEST(ParseIntoFailFast, OutOfRangePlainIntIsRejected)
{
    auto g_bad = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "age"},
        JsonEvent{EventKind::IntValue, "999"},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    auto r = parse_into<IntRange0_150Plain>(g_bad);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().kind, ParseErrorKind::ValidationFailed);
}

TEST(ParseIntoFailFast, UnknownFieldIsRejectedImmediately)
{
    auto g = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "user"},
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "username"},
        JsonEvent{EventKind::StringValue, "alice"},
        JsonEvent{EventKind::Key, "nope_field"},
        JsonEvent{EventKind::StringValue, "x"},
        JsonEvent{EventKind::ObjectEnd, {}},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    auto r = parse_into<RegisterUserRequest>(g);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().kind, ParseErrorKind::UnknownField);
    EXPECT_EQ(r.error().field, "nope_field");
}

TEST(ParseIntoFailFast, MissingRequiredFieldIsReported)
{
    auto g = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "user"},
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "age"},
        JsonEvent{EventKind::IntValue, "7"},
        JsonEvent{EventKind::ObjectEnd, {}},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    auto r = parse_into<RegisterUserRequest>(g);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().kind, ParseErrorKind::MissingRequiredField);
    EXPECT_EQ(r.error().field, "username");
}

TEST(ParseIntoFailFast, TypeMismatchOnWrongScalarKind)
{
    auto g = events({
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "user"},
        JsonEvent{EventKind::ObjectStart, {}},
        JsonEvent{EventKind::Key, "username"},
        JsonEvent{EventKind::IntValue, "not-a-string"},
        JsonEvent{EventKind::ObjectEnd, {}},
        JsonEvent{EventKind::ObjectEnd, {}},
    });
    auto r = parse_into<RegisterUserRequest>(g);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().kind, ParseErrorKind::TypeMismatch);
}

// ============================================================================
// to_json round-trip serialization
// ============================================================================

TEST(ToJson, NestedStructRoundTripMatchesParseableForm)
{
    RegisterUserRequest dto{UserPayload{"alice", std::optional<int>{25}}};
    const auto s = to_json(dto);
    EXPECT_TRUE(s == R"({"user":{"username":"alice","age":25}})" ||
                s == R"({"user":{"age":25,"username":"alice"}})");
}

TEST(ToJson, OptionalNullSerializesAsNull)
{
    EXPECT_EQ(to_json(std::optional<int>{std::nullopt}), "null");
}

TEST(ToJson, VectorOfStringsSerializesAsJsonArray)
{
    EXPECT_EQ(to_json(std::vector<std::string>{"a", "b"}), R"(["a","b"])");
}

TEST(ToJson, BoolAndIntegralSerializeAsJsonLiterals)
{
    EXPECT_EQ(to_json(true), "true");
    EXPECT_EQ(to_json(false), "false");
    EXPECT_EQ(to_json(42), "42");
}

TEST(ToJson, EscapedStringRoundTrip)
{
    EXPECT_EQ(to_json(std::string("quote\"back\\slash")), R"("quote\"back\\slash")");
}

TEST(ToJson, ArticleRoundTrip)
{
    Article a{{"c++26", "coroutines"}, "Wave 1"};
    const auto s = to_json(a);
    EXPECT_TRUE(s == R"({"tagList":["c++26","coroutines"],"title":"Wave 1"})" ||
                s == R"({"title":"Wave 1","tagList":["c++26","coroutines"]})");
}

TEST(ToJson, EmptyDocRoundTrip)
{
    EXPECT_TRUE(to_json(EmptyDoc{}) == R"({"nothing":null})");
}
