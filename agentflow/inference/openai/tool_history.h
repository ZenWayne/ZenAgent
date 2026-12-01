#ifndef AGENTFLOW_INFERENCE_OPENAI_TOOL_HISTORY_H_
#define AGENTFLOW_INFERENCE_OPENAI_TOOL_HISTORY_H_

#include <optional>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include <nlohmann/json.hpp>

namespace agentflow::openai {

enum class ModelFamily { kGeneric, kGemini3, kGemini4, kDeepSeek };

std::optional<ModelFamily> ParseModelFamily(std::string_view name);

struct ToolHistoryOrigin {
  ModelFamily family;
  std::string_view route;
  std::string_view model;
};

// These keys are private to conversation history and are removed before sending.
inline constexpr char kToolHistoryOrigin[] = "_agentflow_tool_origin";
inline constexpr char kToolHistoryMetadata[] = "_agentflow_tool_metadata";

nlohmann::json EncodeToolHistoryOrigin(const ToolHistoryOrigin& origin);
nlohmann::json ReadToolHistoryMetadata(ModelFamily family,
                                       const nlohmann::json& tool_call);
absl::Status AdaptToolHistory(const ToolHistoryOrigin& target,
                              std::vector<nlohmann::json>& messages);

}  // namespace agentflow::openai
#endif  // AGENTFLOW_INFERENCE_OPENAI_TOOL_HISTORY_H_
