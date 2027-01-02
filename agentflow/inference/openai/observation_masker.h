// agentflow/inference/openai/observation_masker.h
//
// Stage 1 KV-Cache-friendly stepwise Observation Masking and duplicate
// read-only tool result folding.
#ifndef AGENTFLOW_INFERENCE_OPENAI_OBSERVATION_MASKER_H_
#define AGENTFLOW_INFERENCE_OPENAI_OBSERVATION_MASKER_H_

#include <cstddef>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agentflow/inference/openai/context_compactor.h"

namespace agentflow::openai::compaction_internal {

struct MaskedOriginalContent {
  std::size_t msg_index = 0;
  nlohmann::json original_content;
};

struct MaskingOutcome {
  std::size_t masked_count = 0;
  long long tokens_saved = 0;
  // Original raw tool message contents moved out during in-place masking, so
  // Stage 2 archiving can restore unmasked payloads on demand without an
  // unconditional full-history deep copy.
  std::vector<MaskedOriginalContent> original_contents;
};

MaskingOutcome ApplyObservationMasking(std::vector<nlohmann::json>* body,
                                       std::size_t scan_start,
                                       const ContextCompactionConfig& config);

}  // namespace agentflow::openai::compaction_internal

#endif  // AGENTFLOW_INFERENCE_OPENAI_OBSERVATION_MASKER_H_
