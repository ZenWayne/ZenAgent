// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/warmup_candidate_recall.h
//
// Phase 0 concurrent asynchronous candidate pre-recall for ToolWarmupRule via
// runtime::FanOutGather, with per-rule independent timeout control and strict
// Fail-Open isolation.
#ifndef AGENTFLOW_ACCELERATOR_WARMUP_CANDIDATE_RECALL_H_
#define AGENTFLOW_ACCELERATOR_WARMUP_CANDIDATE_RECALL_H_

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <asio/awaitable.hpp>

#include "agentflow/accelerator/pre_turn_rules.h"
#include "agentflow/core/cancel.h"
#include "agentflow/core/state.h"
#include "agentflow/inference/decision_backend.h"

namespace agentflow::accelerator {

struct CandidateRecallBatchResult {
  // Maps warmup_rules index -> recalled candidates (populated on ok() with
  // non-empty results).
  std::unordered_map<std::size_t, std::vector<WarmupCandidate>>
      recalled_by_rule;
  // Deterministic audit trail ordered by declaration index of eligible rules.
  std::vector<CandidateRecallRecord> records;
};

// Extracts a plain-text query string from DecisionInput:
//   - Returns empty string when `input.is_raw_json` is true (callers may read
//     `ctx.decision_input.raw_json` directly without extra copies).
//   - Otherwise joins all non-empty kText parts with "\n".
std::string ExtractDecisionQueryText(const DecisionInput& input);

// Concurrently executes all eligible ToolWarmupRule::async_candidate_resolver
// callbacks via runtime::FanOutGather with per-rule independent timeout and
// strict Fail-Open isolation.
asio::awaitable<CandidateRecallBatchResult> RecallAsyncCandidates(
    const std::vector<ToolWarmupRule>& warmup_rules,
    const DecisionInput& decision_input, const State* state,
    std::string_view turn_id, const CancelToken& cancel);

}  // namespace agentflow::accelerator

#endif  // AGENTFLOW_ACCELERATOR_WARMUP_CANDIDATE_RECALL_H_
