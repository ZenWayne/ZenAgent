// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/core/json_text.h
#ifndef AGENTFLOW_CORE_JSON_TEXT_H_
#define AGENTFLOW_CORE_JSON_TEXT_H_

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace agentflow {

// Serializes a payload that may embed text from a third party's error message.
// nlohmann's parse_error::what() can split a multi-byte UTF-8 sequence, and
// strict dump() throws on the stray bytes, hiding the original error. Invalid
// bytes are replaced instead, so the rest of the payload stays readable.
inline std::string DumpJsonLenient(const nlohmann::json& j) {
  return j.dump(/*indent=*/-1, /*indent_char=*/' ', /*ensure_ascii=*/false,
                nlohmann::json::error_handler_t::replace);
}

// Single-lookup read-only JSON accessors compatible with both nlohmann::json
// and nlohmann::ordered_json. Overloads returning pointers or string_views
// delete rvalue JsonT&& to prevent dangling references at compile time.

template <typename JsonT>
inline const JsonT* JsonField(const JsonT& obj, std::string_view key) {
  if (!obj.is_object()) return nullptr;
  const auto it = obj.find(key);
  return it == obj.end() ? nullptr : &(*it);
}

template <typename JsonT>
const JsonT* JsonField(const JsonT&&, std::string_view) = delete;

template <typename JsonT>
inline const JsonT* JsonObjectPtr(const JsonT& obj, std::string_view key) {
  const JsonT* field = JsonField(obj, key);
  return (field != nullptr && field->is_object()) ? field : nullptr;
}

template <typename JsonT>
const JsonT* JsonObjectPtr(const JsonT&&, std::string_view) = delete;

template <typename JsonT>
inline const JsonT* JsonArrayPtr(const JsonT& obj, std::string_view key) {
  const JsonT* field = JsonField(obj, key);
  return (field != nullptr && field->is_array()) ? field : nullptr;
}

template <typename JsonT>
const JsonT* JsonArrayPtr(const JsonT&&, std::string_view) = delete;

template <typename JsonT>
inline std::optional<std::string_view> JsonStringOpt(const JsonT& obj,
                                                     std::string_view key) {
  const JsonT* field = JsonField(obj, key);
  if (field == nullptr || !field->is_string()) return std::nullopt;
  return std::string_view(
      field->template get_ref<const typename JsonT::string_t&>());
}

template <typename JsonT>
std::optional<std::string_view> JsonStringOpt(const JsonT&&,
                                              std::string_view) = delete;

template <typename JsonT>
inline std::string_view JsonStringView(const JsonT& obj, std::string_view key,
                                       std::string_view fallback = {}) {
  return JsonStringOpt(obj, key).value_or(fallback);
}

template <typename JsonT>
std::string_view JsonStringView(const JsonT&&, std::string_view,
                                std::string_view = {}) = delete;

template <typename JsonT>
inline std::optional<bool> JsonBoolOpt(const JsonT& obj, std::string_view key) {
  const JsonT* field = JsonField(obj, key);
  if (field == nullptr || !field->is_boolean()) return std::nullopt;
  return field->template get<bool>();
}

template <typename JsonT>
inline bool JsonBool(const JsonT& obj, std::string_view key,
                     bool fallback = false) {
  return JsonBoolOpt(obj, key).value_or(fallback);
}

template <typename JsonT>
inline std::optional<std::int64_t> JsonInt64Opt(const JsonT& obj,
                                                std::string_view key) {
  const JsonT* field = JsonField(obj, key);
  if (field == nullptr) return std::nullopt;
  if (field->is_number_unsigned()) {
    const auto u = field->template get<std::uint64_t>();
    if (u > static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max())) {
      return std::nullopt;
    }
    return static_cast<std::int64_t>(u);
  }
  if (field->is_number_integer()) {
    return field->template get<std::int64_t>();
  }
  return std::nullopt;
}

}  // namespace agentflow

#endif  // AGENTFLOW_CORE_JSON_TEXT_H_
