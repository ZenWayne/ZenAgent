// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/core/json_text_test.cc
#include "agentflow/core/json_text.h"

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace agentflow {
namespace {

// Compile-time SFINAE proof (C++17) that pointer- and view-returning accessors
// accept lvalues and reject rvalues to prevent dangling references.
template <typename T, typename = void>
struct CanCallJsonField : std::false_type {};
template <typename T>
struct CanCallJsonField<
    T, std::void_t<decltype(JsonField(std::declval<T>(), "k"))>>
    : std::true_type {};

template <typename T, typename = void>
struct CanCallJsonObjectPtr : std::false_type {};
template <typename T>
struct CanCallJsonObjectPtr<
    T, std::void_t<decltype(JsonObjectPtr(std::declval<T>(), "k"))>>
    : std::true_type {};

template <typename T, typename = void>
struct CanCallJsonArrayPtr : std::false_type {};
template <typename T>
struct CanCallJsonArrayPtr<
    T, std::void_t<decltype(JsonArrayPtr(std::declval<T>(), "k"))>>
    : std::true_type {};

template <typename T, typename = void>
struct CanCallJsonStringOpt : std::false_type {};
template <typename T>
struct CanCallJsonStringOpt<
    T, std::void_t<decltype(JsonStringOpt(std::declval<T>(), "k"))>>
    : std::true_type {};

template <typename T, typename = void>
struct CanCallJsonStringView : std::false_type {};
template <typename T>
struct CanCallJsonStringView<
    T, std::void_t<decltype(JsonStringView(std::declval<T>(), "k", "fb"))>>
    : std::true_type {};

static_assert(CanCallJsonField<const nlohmann::json&>::value);
static_assert(CanCallJsonField<nlohmann::json&>::value);
static_assert(!CanCallJsonField<nlohmann::json>::value);
static_assert(!CanCallJsonField<const nlohmann::json>::value);
static_assert(!CanCallJsonObjectPtr<nlohmann::json>::value);
static_assert(!CanCallJsonArrayPtr<nlohmann::json>::value);
static_assert(!CanCallJsonStringOpt<nlohmann::json>::value);
static_assert(!CanCallJsonStringView<nlohmann::json>::value);
static_assert(CanCallJsonStringView<const nlohmann::ordered_json&>::value);
static_assert(!CanCallJsonField<nlohmann::ordered_json>::value);
static_assert(!CanCallJsonStringView<nlohmann::ordered_json>::value);

TEST(JsonTextTest, KeepsValidUtf8Verbatim) {
  nlohmann::json j = {{"text", "搜索失败：尾帧"}};
  std::string out = DumpJsonLenient(j);
  EXPECT_NE(out.find("搜索失败：尾帧"), std::string::npos);
  EXPECT_EQ(nlohmann::json::parse(out), j);
}

TEST(JsonTextTest, MatchesStrictDumpForValidInput) {
  nlohmann::json j = {{"role", "tool"}, {"content", {{{"x", 1}}}}};
  EXPECT_EQ(DumpJsonLenient(j), j.dump());
}

TEST(JsonTextTest, ReplacesInvalidUtf8InsteadOfThrowing) {
  // A lone continuation-start byte, as produced by a split multi-byte char.
  nlohmann::json j = {{"error", std::string("parse error near \xE5' tail")}};
  ASSERT_THROW(j.dump(), nlohmann::json::type_error);

  std::string out;
  EXPECT_NO_THROW(out = DumpJsonLenient(j));
  nlohmann::json back = nlohmann::json::parse(out);
  EXPECT_NE(back["error"].get<std::string>().find("parse error near"),
            std::string::npos);
  EXPECT_NE(back["error"].get<std::string>().find("' tail"), std::string::npos);
}

template <typename JsonT>
class JsonAccessorsTypedTest : public ::testing::Test {};

using JsonTypes = ::testing::Types<nlohmann::json, nlohmann::ordered_json>;
TYPED_TEST_SUITE(JsonAccessorsTypedTest, JsonTypes);

TYPED_TEST(JsonAccessorsTypedTest, HandlesEmptyAndNonObjectRoots) {
  using JsonT = TypeParam;
  const JsonT empty_obj = JsonT::object();
  const JsonT arr = JsonT::array({1, 2});
  const JsonT str = "hello";
  const JsonT nul = nullptr;
  const JsonT num = 42;

  for (const JsonT* root : {&empty_obj, &arr, &str, &nul, &num}) {
    EXPECT_EQ(JsonField(*root, "k"), nullptr);
    EXPECT_EQ(JsonObjectPtr(*root, "k"), nullptr);
    EXPECT_EQ(JsonArrayPtr(*root, "k"), nullptr);
    EXPECT_EQ(JsonStringOpt(*root, "k"), std::nullopt);
    EXPECT_EQ(JsonStringView(*root, "k"), "");
    EXPECT_EQ(JsonStringView(*root, "k", "fb"), "fb");
    EXPECT_EQ(JsonBoolOpt(*root, "k"), std::nullopt);
    EXPECT_FALSE(JsonBool(*root, "k"));
    EXPECT_TRUE(JsonBool(*root, "k", true));
    EXPECT_EQ(JsonInt64Opt(*root, "k"), std::nullopt);
  }
}

TYPED_TEST(JsonAccessorsTypedTest, DistinguishesEmptyStringFromMissingOrWrongType) {
  using JsonT = TypeParam;
  const JsonT obj = {
      {"empty", ""},
      {"utf8", "你好，世界"},
      {"null_v", nullptr},
      {"int_v", 123},
      {"bool_v", true},
  };

  const auto empty_opt = JsonStringOpt(obj, "empty");
  ASSERT_TRUE(empty_opt.has_value());
  EXPECT_EQ(*empty_opt, "");
  EXPECT_EQ(JsonStringView(obj, "empty", "fallback"), "");

  const auto utf8_opt = JsonStringOpt(obj, "utf8");
  ASSERT_TRUE(utf8_opt.has_value());
  EXPECT_EQ(*utf8_opt, "你好，世界");
  // Zero-copy: returned string_view points directly into obj's stored string.
  EXPECT_EQ(utf8_opt->data(),
            obj.at("utf8").template get_ref<const std::string&>().data());
  EXPECT_EQ(JsonStringView(obj, "utf8", "fallback"), "你好，世界");

  EXPECT_EQ(JsonStringOpt(obj, "missing"), std::nullopt);
  EXPECT_EQ(JsonStringOpt(obj, "null_v"), std::nullopt);
  EXPECT_EQ(JsonStringOpt(obj, "int_v"), std::nullopt);
  EXPECT_EQ(JsonStringOpt(obj, "bool_v"), std::nullopt);
  EXPECT_EQ(JsonStringView(obj, "missing", "fb"), "fb");
  EXPECT_EQ(JsonStringView(obj, "null_v", "fb"), "fb");
  EXPECT_EQ(JsonStringView(obj, "int_v", "fb"), "fb");
}

TYPED_TEST(JsonAccessorsTypedTest, ReadsObjectArrayBoolAndInt64Fields) {
  using JsonT = TypeParam;
  const JsonT obj = {
      {"obj", {{"a", 1}}},
      {"arr", JsonT::array({"x", "y"})},
      {"t", true},
      {"f", false},
      {"zero", 0},
      {"neg", -42},
      {"pos", 99},
      {"max_i64", std::numeric_limits<std::int64_t>::max()},
      {"min_i64", std::numeric_limits<std::int64_t>::min()},
      {"overflow_u64", std::numeric_limits<std::uint64_t>::max()},
      {"flt", 3.5},
      {"str_num", "42"},
      {"nul", nullptr},
  };

  ASSERT_NE(JsonField(obj, "nul"), nullptr);
  EXPECT_TRUE(JsonField(obj, "nul")->is_null());

  ASSERT_NE(JsonObjectPtr(obj, "obj"), nullptr);
  EXPECT_EQ(JsonInt64Opt(*JsonObjectPtr(obj, "obj"), "a"), 1);
  EXPECT_EQ(JsonObjectPtr(obj, "arr"), nullptr);
  EXPECT_EQ(JsonObjectPtr(obj, "nul"), nullptr);

  ASSERT_NE(JsonArrayPtr(obj, "arr"), nullptr);
  EXPECT_EQ(JsonArrayPtr(obj, "arr")->size(), 2u);
  EXPECT_EQ(JsonArrayPtr(obj, "obj"), nullptr);
  EXPECT_EQ(JsonArrayPtr(obj, "nul"), nullptr);

  EXPECT_EQ(JsonBoolOpt(obj, "t"), true);
  EXPECT_EQ(JsonBoolOpt(obj, "f"), false);
  EXPECT_EQ(JsonBoolOpt(obj, "zero"), std::nullopt);
  EXPECT_EQ(JsonBoolOpt(obj, "missing"), std::nullopt);
  EXPECT_TRUE(JsonBool(obj, "t", false));
  EXPECT_FALSE(JsonBool(obj, "f", true));
  EXPECT_TRUE(JsonBool(obj, "missing", true));
  EXPECT_FALSE(JsonBool(obj, "zero", false));

  EXPECT_EQ(JsonInt64Opt(obj, "zero"), 0);
  EXPECT_EQ(JsonInt64Opt(obj, "neg"), -42);
  EXPECT_EQ(JsonInt64Opt(obj, "pos"), 99);
  EXPECT_EQ(JsonInt64Opt(obj, "max_i64"),
            std::numeric_limits<std::int64_t>::max());
  EXPECT_EQ(JsonInt64Opt(obj, "min_i64"),
            std::numeric_limits<std::int64_t>::min());
  EXPECT_EQ(JsonInt64Opt(obj, "overflow_u64"), std::nullopt);
  EXPECT_EQ(JsonInt64Opt(obj, "flt"), std::nullopt);
  EXPECT_EQ(JsonInt64Opt(obj, "str_num"), std::nullopt);
  EXPECT_EQ(JsonInt64Opt(obj, "t"), std::nullopt);
  EXPECT_EQ(JsonInt64Opt(obj, "nul"), std::nullopt);
  EXPECT_EQ(JsonInt64Opt(obj, "missing"), std::nullopt);
}

}  // namespace
}  // namespace agentflow
