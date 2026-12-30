// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/model_route_evaluator.h
//
// Pre-turn rule validation and ModelRouteRule question construction /
// evaluation helpers shared across PreTurnAccelerator sub-modules.
#ifndef AGENTFLOW_ACCELERATOR_MODEL_ROUTE_EVALUATOR_H_
#define AGENTFLOW_ACCELERATOR_MODEL_ROUTE_EVALUATOR_H_

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"

#include "agentflow/accelerator/pre_turn_rules.h"
#include "agentflow/inference/decision_backend.h"

namespace agentflow::accelerator {

inline constexpr std::size_t kMaxPreTurnDecisionQuestions = 1000;
inline constexpr std::size_t kMinPreTurnClosedSetItems = 2;
inline constexpr std::size_t kMaxPreTurnClosedSetItems = 255;

std::string EffectiveModelRouteId(const ModelRouteRule& rule);
std::string EffectiveWarmupRuleId(const ToolWarmupRule& rule,
                                  std::size_t index);

absl::Status ValidateModelRouteRule(const ModelRouteRule& rule);
absl::Status ValidateWarmupRule(const ToolWarmupRule& rule, std::size_t index);

// Validates uniqueness of rule IDs, two-phase `depends_on` references, and the
// maximum decision question ceiling across `model_route_rule` and
// `warmup_rules`.
absl::Status ValidatePreTurnRuleSet(
    const std::optional<ModelRouteRule>& model_route_rule,
    const std::vector<ToolWarmupRule>& warmup_rules);

DecisionQuestion BuildModelRouteQuestion(const ModelRouteRule& rule);

std::string EvaluateModelRouteRule(const ModelRouteRule& rule,
                                   std::string_view question_id,
                                   const DecisionResult& decision,
                                   bool* applied_out);

}  // namespace agentflow::accelerator

#endif  // AGENTFLOW_ACCELERATOR_MODEL_ROUTE_EVALUATOR_H_
