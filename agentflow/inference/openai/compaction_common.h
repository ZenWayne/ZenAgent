// agentflow/inference/openai/compaction_common.h
//
// Internal shared primitives for context compaction: single-lookup JSON
// accessors, whitespace/snippet utilities, message classification, and token
// estimation. Public APIs remain declared in context_compactor.h.
#ifndef AGENTFLOW_INFERENCE_OPENAI_COMPACTION_COMMON_H_
#define AGENTFLOW_INFERENCE_OPENAI_COMPACTION_COMMON_H_

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "agentflow/inference/openai/context_compactor.h"

namespace agentflow::openai::compaction_internal {

inline constexpr std::string_view kSummaryHeader =
    "[Compacted Conversation Summary]";

inline const nlohmann::json* JsonFieldPtr(const nlohmann::json& obj,
                                          std::string_view key) {
  if (!obj.is_object()) return nullptr;
  const auto it = obj.find(key);
  return it == obj.end() ? nullptr : &(*it);
}

inline std::optional<std::string_view> JsonStringView(const nlohmann::json& obj,
                                                      std::string_view key) {
  const nlohmann::json* field = JsonFieldPtr(obj, key);
  if (field == nullptr || !field->is_string()) return std::nullopt;
  return std::string_view(field->get_ref<const std::string&>());
}

inline const nlohmann::json* JsonObjectPtr(const nlohmann::json& obj,
                                           std::string_view key) {
  const nlohmann::json* field = JsonFieldPtr(obj, key);
  return (field != nullptr && field->is_object()) ? field : nullptr;
}

inline const nlohmann::json* JsonArrayPtr(const nlohmann::json& obj,
                                          std::string_view key) {
  const nlohmann::json* field = JsonFieldPtr(obj, key);
  return (field != nullptr && field->is_array()) ? field : nullptr;
}

inline std::optional<bool> JsonBool(const nlohmann::json& obj,
                                    std::string_view key) {
  const nlohmann::json* field = JsonFieldPtr(obj, key);
  if (field == nullptr || !field->is_boolean()) return std::nullopt;
  return field->get<bool>();
}

inline std::optional<long long> JsonInt64(const nlohmann::json& obj,
                                          std::string_view key) {
  const nlohmann::json* field = JsonFieldPtr(obj, key);
  if (field == nullptr || !field->is_number_integer()) return std::nullopt;
  return field->get<long long>();
}

std::string_view FirstNonEmptyLine(std::string_view text);
std::string CollapseWhitespace(std::string_view text);
std::string Snippet(std::string_view text, std::size_t max_chars);

long long EstimateTextTokens(std::string_view text);

std::string_view RoleOf(const nlohmann::json& message);
std::string ExtractReadableContent(const nlohmann::json& message);
bool IsCompactionSummaryMessage(const nlohmann::json& message);
bool IsSyntheticUserMessage(const nlohmann::json& message,
                            const ContextCompactionConfig& config);

}  // namespace agentflow::openai::compaction_internal

#endif  // AGENTFLOW_INFERENCE_OPENAI_COMPACTION_COMMON_H_
