// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/warmup_candidates.h
//
// Warmup candidate extraction (static / State JSON / State extractor /
// SkillLibrary), DecisionQuestion assembly, and JSON placeholder template
// rendering for cascading / dependent warmups.
#ifndef AGENTFLOW_ACCELERATOR_WARMUP_CANDIDATES_H_
#define AGENTFLOW_ACCELERATOR_WARMUP_CANDIDATES_H_

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "absl/status/statusor.h"

#include "agentflow/accelerator/pre_turn_rules.h"
#include "agentflow/core/state.h"
#include "agentflow/inference/decision_backend.h"

namespace agentflow::accelerator {

struct PreparedWarmupRule {
  std::size_t rule_index = 0;
  std::string question_id;
  bool is_noul = false;
  std::vector<WarmupCandidate> candidates;
};

struct PreparedWarmupBatch {
  std::vector<PreparedWarmupRule> prepared_rules;
  std::unordered_set<std::string> rules_with_dependents;
};

std::vector<WarmupCandidate> CollectRuleCandidates(
    const ToolWarmupRule& rule, const State* state,
    const std::vector<WarmupCandidate>* async_recalled = nullptr);

std::optional<DecisionQuestion> BuildWarmupQuestion(
    const ToolWarmupRule& rule, const std::vector<WarmupCandidate>& candidates,
    bool* is_noul_out);

// Collects candidates and appends warmup questions into `decision_req` (up to
// kMaxPreTurnDecisionQuestions), skipping dependent rules while recording
// which upstream rule IDs have valid dependents.
PreparedWarmupBatch PrepareWarmupRules(
    const std::vector<ToolWarmupRule>& warmup_rules, const State* state,
    DecisionRequest* decision_req,
    const std::unordered_map<std::size_t, std::vector<WarmupCandidate>>*
        recalled_by_rule = nullptr);

// Renders a JSON object template string by substituting
// `{{warmup.<upstream_rule_id>.choice}}` and `{{upstream.choice}}` inside JSON
// string values.
absl::StatusOr<std::string> RenderJsonArgsTemplate(
    std::string_view template_json, std::string_view upstream_rule_id,
    std::string_view upstream_choice);

// Resolves arguments for a cascaded or dependent warmup in priority order:
//   args_template_json -> args_from_upstream_key_param -> args_builder -> "{}".
absl::StatusOr<std::string> BuildDependentArgs(
    std::string_view args_template_json,
    std::string_view args_from_upstream_key_param,
    const std::function<std::string(const WarmupCandidate&)>& args_builder,
    std::string_view upstream_rule_id,
    const WarmupCandidate& upstream_candidate);

}  // namespace agentflow::accelerator

#endif  // AGENTFLOW_ACCELERATOR_WARMUP_CANDIDATES_H_
