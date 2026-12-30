// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/warmup_candidate_recall.h
//
// Phase 0 concurrent asynchronous candidate pre-recall for ToolWarmupRule
// (supporting both declarative ToolCandidateSource and custom
// AsyncCandidateResolver) via runtime::FanOutGather, with per-rule independent
// timeout control and strict Fail-Open isolation.
#ifndef AGENTFLOW_ACCELERATOR_WARMUP_CANDIDATE_RECALL_H_
#define AGENTFLOW_ACCELERATOR_WARMUP_CANDIDATE_RECALL_H_

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "absl/status/statusor.h"
#include <asio/awaitable.hpp>

#include "agentflow/accelerator/pre_turn_rules.h"
#include "agentflow/core/cancel.h"
#include "agentflow/core/state.h"
#include "agentflow/inference/decision_backend.h"
#include "agentflow/tools/tool.h"
#include "agentflow/tools/tool_registry.h"

namespace agentflow::accelerator {

struct CandidateRecallBatchResult {
  // Maps warmup_rules index -> recalled candidates (populated on ok() with
  // non-empty results).
  std::unordered_map<std::size_t, std::vector<WarmupCandidate>>
      recalled_by_rule;
  // Deterministic audit trail ordered by declaration index of eligible rules.
  std::vector<CandidateRecallRecord> records;
};

struct CandidateRecallToolContext {
  const std::vector<std::shared_ptr<Tool>>* extra_tools = nullptr;
  std::shared_ptr<ToolRegistry> tool_registry;
  std::function<bool(std::string_view)> is_read_only_tool;
};

// Extracts a plain-text query string from DecisionInput:
//   - Returns empty string when `input.is_raw_json` is true (callers may read
//     `ctx.decision_input.raw_json` directly without extra copies).
//   - Otherwise joins all non-empty kText parts with "\n".
std::string ExtractDecisionQueryText(const DecisionInput& input);

// Unwraps MCP envelopes (`structuredContent` / `content[].text`) and parses
// candidate entries according to `source`.
absl::StatusOr<std::vector<WarmupCandidate>> ParseToolCandidateResponse(
    std::string_view raw_json, const ToolCandidateSource& source);

// Concurrently executes all eligible ToolWarmupRule Phase 0 candidate sources
// (`tool_candidate_source` and `async_candidate_resolver`) via
// runtime::FanOutGather with per-rule independent timeout and strict Fail-Open.
asio::awaitable<CandidateRecallBatchResult> RecallAsyncCandidates(
    const std::vector<ToolWarmupRule>& warmup_rules,
    const DecisionInput& decision_input, const State* state,
    std::string_view turn_id, const CancelToken& cancel,
    const CandidateRecallToolContext& tool_ctx = {});

}  // namespace agentflow::accelerator

#endif  // AGENTFLOW_ACCELERATOR_WARMUP_CANDIDATE_RECALL_H_
