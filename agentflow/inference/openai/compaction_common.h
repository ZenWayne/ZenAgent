// agentflow/inference/openai/compaction_common.h
//
// Internal shared primitives for context compaction: whitespace/snippet
// utilities, message classification, and token estimation. Single-lookup JSON
// accessors are shared from agentflow/core/json_text.h. Public APIs remain
// declared in context_compactor.h.
#ifndef AGENTFLOW_INFERENCE_OPENAI_COMPACTION_COMMON_H_
#define AGENTFLOW_INFERENCE_OPENAI_COMPACTION_COMMON_H_

#include <cstddef>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "agentflow/core/json_text.h"
#include "agentflow/inference/openai/context_compactor.h"

namespace agentflow::openai::compaction_internal {

inline constexpr std::string_view kSummaryHeader =
    "[Compacted Conversation Summary]";
inline constexpr std::string_view kToolImageAttachmentPrefix =
    "[Tool image attachment";
inline constexpr std::string_view kMaskedToolImagePrefix =
    "[Tool image masked";
inline constexpr std::string_view kArchivedUserImagePrefix =
    "[User image archived";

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
