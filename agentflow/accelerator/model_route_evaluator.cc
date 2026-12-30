// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/model_route_evaluator.cc
#include "agentflow/accelerator/model_route_evaluator.h"

#include <cmath>
#include <set>
#include <unordered_map>

#include "absl/strings/str_cat.h"

#include "agentflow/inference/model_name.h"

namespace agentflow::accelerator {

std::string EffectiveModelRouteId(const ModelRouteRule& rule) {
  return rule.id.empty() ? std::string("model_route") : rule.id;
}

std::string EffectiveWarmupRuleId(const ToolWarmupRule& rule,
                                  std::size_t index) {
  return rule.id.empty() ? absl::StrCat("warmup_", index) : rule.id;
}

absl::Status ValidateModelRouteRule(const ModelRouteRule& rule) {
  if (rule.instructions.empty()) {
    return absl::InvalidArgumentError(
        "model_route_rule instructions must not be empty");
  }
  if (!IsValidUnitProbability(rule.min_confidence)) {
    return absl::InvalidArgumentError(
        "model_route_rule min_confidence must be finite in [0.0, 1.0]");
  }
  if (!IsValidUnitProbability(rule.min_probability)) {
    return absl::InvalidArgumentError(
        "model_route_rule min_probability must be finite in [0.0, 1.0]");
  }
  if (rule.mode == ModelRouteMode::kScore) {
    if (rule.score_levels.size() < kMinPreTurnClosedSetItems ||
        rule.score_levels.size() > kMaxPreTurnClosedSetItems) {
      return absl::InvalidArgumentError(
          "model_route_rule score_levels must contain 2 to 255 entries");
    }
    for (const auto& lvl : rule.score_levels) {
      if (lvl.empty()) {
        return absl::InvalidArgumentError(
            "model_route_rule score_levels entries must be non-empty");
      }
    }
    for (const auto& band : rule.score_bands) {
      if (!std::isfinite(band.min_score)) {
        return absl::InvalidArgumentError(
            "model_route_rule score_bands min_score must be finite");
      }
      if (!band.model.empty()) {
        if (auto s = ValidateModelName(band.model); !s.ok()) return s;
      }
    }
  } else {
    if (rule.choice_options.size() < kMinPreTurnClosedSetItems ||
        rule.choice_options.size() > kMaxPreTurnClosedSetItems) {
      return absl::InvalidArgumentError(
          "model_route_rule choice_options must contain 2 to 255 entries");
    }
    for (const auto& [key, desc] : rule.choice_options) {
      if (key.empty() || desc.empty()) {
        return absl::InvalidArgumentError(
            "model_route_rule choice_options keys and descriptions must be "
            "non-empty");
      }
    }
    for (const auto& [opt, model] : rule.choice_to_model) {
      if (!model.empty()) {
        if (auto s = ValidateModelName(model); !s.ok()) return s;
      }
      (void)opt;
    }
  }
  return absl::OkStatus();
}

absl::Status ValidateWarmupRule(const ToolWarmupRule& rule, std::size_t index) {
  const std::string qid = EffectiveWarmupRuleId(rule, index);
  const bool is_dependent = !rule.depends_on.empty();
  if (!is_dependent && rule.instructions.empty()) {
    return absl::InvalidArgumentError(
        absl::StrCat("warmup rule '", qid, "' instructions must not be empty"));
  }
  if (!IsValidUnitProbability(rule.min_confidence)) {
    return absl::InvalidArgumentError(absl::StrCat(
        "warmup rule '", qid, "' min_confidence must be finite in [0.0, 1.0]"));
  }
  if (!IsValidUnitProbability(rule.min_probability)) {
    return absl::InvalidArgumentError(absl::StrCat(
        "warmup rule '", qid, "' min_probability must be finite in [0.0, 1.0]"));
  }
  if (!IsValidUnitProbability(rule.ambiguous_min_probability)) {
    return absl::InvalidArgumentError(absl::StrCat(
        "warmup rule '", qid,
        "' ambiguous_min_probability must be finite in [0.0, 1.0]"));
  }
  if (!IsValidUnitProbability(rule.min_margin)) {
    return absl::InvalidArgumentError(absl::StrCat(
        "warmup rule '", qid, "' min_margin must be finite in [0.0, 1.0]"));
  }
  if ((rule.ambiguous_min_probability > 0.0 || rule.min_margin > 0.0) &&
      rule.ambiguous_max_candidates == 0) {
    return absl::InvalidArgumentError(absl::StrCat(
        "warmup rule '", qid, "' ambiguous_max_candidates must be >= 1"));
  }
  if (!is_dependent && rule.include_none_option &&
      (rule.none_option_key.empty() || rule.none_option_description.empty())) {
    return absl::InvalidArgumentError(absl::StrCat(
        "warmup rule '", qid,
        "' none_option_key and none_option_description must be non-empty"));
  }
  if (is_dependent && !rule.cascade_tools.empty()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "warmup rule '", qid,
        "' cannot declare both depends_on and cascade_tools"));
  }
  return absl::OkStatus();
}

absl::Status ValidatePreTurnRuleSet(
    const std::optional<ModelRouteRule>& model_route_rule,
    const std::vector<ToolWarmupRule>& warmup_rules) {
  std::set<std::string> seen_ids;
  if (model_route_rule.has_value()) {
    if (auto s = ValidateModelRouteRule(*model_route_rule); !s.ok()) {
      return s;
    }
    seen_ids.insert(EffectiveModelRouteId(*model_route_rule));
  }

  std::unordered_map<std::string, std::size_t> warmup_rule_index;
  std::size_t decision_question_count = model_route_rule.has_value() ? 1 : 0;

  for (std::size_t i = 0; i < warmup_rules.size(); ++i) {
    if (auto s = ValidateWarmupRule(warmup_rules[i], i); !s.ok()) {
      return s;
    }
    const std::string qid = EffectiveWarmupRuleId(warmup_rules[i], i);
    if (!seen_ids.insert(qid).second) {
      return absl::InvalidArgumentError(
          absl::StrCat("duplicate rule question id '", qid, "'"));
    }
    warmup_rule_index.emplace(qid, i);
    if (warmup_rules[i].depends_on.empty()) {
      ++decision_question_count;
    }
  }

  for (std::size_t i = 0; i < warmup_rules.size(); ++i) {
    const auto& rule = warmup_rules[i];
    if (rule.depends_on.empty()) continue;
    const std::string qid = EffectiveWarmupRuleId(rule, i);
    if (rule.depends_on == qid) {
      return absl::InvalidArgumentError(
          absl::StrCat("warmup rule '", qid, "' cannot depend on itself"));
    }
    auto it = warmup_rule_index.find(rule.depends_on);
    if (it == warmup_rule_index.end()) {
      return absl::InvalidArgumentError(absl::StrCat(
          "warmup rule '", qid, "' depends_on unknown warmup rule '",
          rule.depends_on, "'"));
    }
    if (!warmup_rules[it->second].depends_on.empty()) {
      return absl::InvalidArgumentError(absl::StrCat(
          "warmup rule '", qid, "' depends_on dependent rule '",
          rule.depends_on, "' (only two-phase cascading is supported)"));
    }
  }

  if (decision_question_count > kMaxPreTurnDecisionQuestions) {
    return absl::InvalidArgumentError(
        "total configured rules exceed maximum of 1000 decision questions");
  }
  return absl::OkStatus();
}

DecisionQuestion BuildModelRouteQuestion(const ModelRouteRule& rule) {
  if (rule.mode == ModelRouteMode::kScore) {
    return DecisionQuestion::Score(rule.instructions, rule.score_levels);
  }
  return DecisionQuestion::Choice(rule.instructions, rule.choice_options);
}

std::string EvaluateModelRouteRule(const ModelRouteRule& rule,
                                   std::string_view question_id,
                                   const DecisionResult& decision,
                                   bool* applied_out) {
  *applied_out = false;
  if (decision.degraded) return {};

  if (rule.mode == ModelRouteMode::kScore) {
    const ScoreAnswer* ans = decision.FindScore(question_id, rule.min_confidence);
    if (ans == nullptr || !IsValidUnitProbability(ans->confidence) ||
        !std::isfinite(ans->score)) {
      return {};
    }

    bool found = false;
    double best_min_score = 0.0;
    std::string best_model;
    for (const auto& band : rule.score_bands) {
      if (!std::isfinite(band.min_score)) continue;
      if (ans->score >= band.min_score &&
          (!found || band.min_score > best_min_score)) {
        found = true;
        best_min_score = band.min_score;
        best_model = band.model;
      }
    }
    if (!found || best_model.empty() || !ValidateModelName(best_model).ok()) {
      return {};
    }
    *applied_out = true;
    return best_model;
  }

  const ChoiceAnswer* ans =
      decision.FindChoice(question_id, rule.min_confidence);
  if (ans == nullptr || !IsValidUnitProbability(ans->confidence)) return {};
  if (rule.min_probability > 0.0) {
    auto pit = ans->probabilities.find(ans->choice);
    if (pit == ans->probabilities.end() ||
        !IsValidUnitProbability(pit->second) ||
        pit->second < rule.min_probability) {
      return {};
    }
  }
  auto mit = rule.choice_to_model.find(ans->choice);
  if (mit == rule.choice_to_model.end() || mit->second.empty() ||
      !ValidateModelName(mit->second).ok()) {
    return {};
  }
  *applied_out = true;
  return mit->second;
}

}  // namespace agentflow::accelerator
