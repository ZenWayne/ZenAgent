// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/warmup_planner.h
//
// Warmup selection (Noul + 3-zone/Margin Choice disambiguation), ambiguity
// prompt formatting, and cascading / dependent pending-warmup expansion.
#ifndef AGENTFLOW_ACCELERATOR_WARMUP_PLANNER_H_
#define AGENTFLOW_ACCELERATOR_WARMUP_PLANNER_H_

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "absl/status/status.h"

#include "agentflow/accelerator/pre_turn_rules.h"
#include "agentflow/accelerator/warmup_candidates.h"
#include "agentflow/inference/decision_backend.h"
#include "agentflow/tools/tool.h"

namespace agentflow::accelerator {

struct SelectedWarmup {
  std::size_t rule_index = 0;
  std::string rule_id;
  WarmupCandidate candidate;
  double confidence = 0.0;
  double probability = 0.0;
};

struct UniqueUpstreamHit {
  std::size_t rule_index = 0;
  WarmupCandidate candidate;
  double confidence = 0.0;
  double probability = 0.0;
};

struct PendingWarmup {
  std::string rule_id;
  std::string upstream_rule_id;
  std::string candidate_key;
  std::string tool_name;
  std::string args_json;
  absl::Status pre_args_error = absl::OkStatus();
  double confidence = 0.0;
  double probability = 0.0;
  std::shared_ptr<Tool> direct_tool;
  std::function<std::string(const WarmupCandidate&)> args_builder;
  WarmupCandidate candidate_for_builder;
  std::function<bool(std::string_view)> result_validator;
};

// Evaluates a single prepared warmup rule against `decision`, appending
// selected hits, unique upstream hits, or ambiguous resolutions.
void SelectWarmupsForRule(
    const ToolWarmupRule& rule, const PreparedWarmupRule& prepared,
    const DecisionResult& decision, std::vector<SelectedWarmup>* out_selected,
    std::map<std::string, UniqueUpstreamHit>* out_unique_hits,
    std::vector<AmbiguousResolution>* out_ambiguous);

// Formats structured AmbiguousResolution records into a deterministic,
// business-agnostic temporary prompt block.
std::string FormatAmbiguousResolutionsPrompt(
    const std::vector<AmbiguousResolution>& ambiguous_resolutions);

// Expands primary selected warmups, inline `cascade_tools`, and downstream
// `depends_on` rules into a deterministic PendingWarmup execution list.
std::vector<PendingWarmup> PlanPendingWarmups(
    const std::vector<ToolWarmupRule>& warmup_rules,
    const std::vector<PreparedWarmupRule>& prepared_warmups,
    const std::unordered_set<std::string>& rules_with_dependents,
    const std::vector<SelectedWarmup>& selected,
    const std::map<std::string, UniqueUpstreamHit>& unique_hits);

}  // namespace agentflow::accelerator

#endif  // AGENTFLOW_ACCELERATOR_WARMUP_PLANNER_H_
