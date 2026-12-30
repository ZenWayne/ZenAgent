// agentflow/inference/openai/compaction_summary.h
//
// Stage 2 deterministic structured compaction summary builder and framed
// verbatim human user message codec (<<USER bytes=N>>...<</USER>>).
#ifndef AGENTFLOW_INFERENCE_OPENAI_COMPACTION_SUMMARY_H_
#define AGENTFLOW_INFERENCE_OPENAI_COMPACTION_SUMMARY_H_

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "agentflow/inference/openai/context_compactor.h"

namespace agentflow::openai::compaction_internal {

struct StructuredSummaryOutput {
  std::string summary;
  std::size_t preserved_user_messages = 0;
  long long preserved_user_tokens = 0;
};

StructuredSummaryOutput BuildStructuredCompactionSummaryWithStats(
    const std::vector<nlohmann::json>& compacted_messages,
    const ContextCompactionConfig& config, std::string_view archive_ref,
    std::size_t omitted_start_index, std::size_t omitted_end_index);

}  // namespace agentflow::openai::compaction_internal

#endif  // AGENTFLOW_INFERENCE_OPENAI_COMPACTION_SUMMARY_H_
