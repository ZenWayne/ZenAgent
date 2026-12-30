// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/warmup_planner.cc
#include "agentflow/accelerator/warmup_planner.h"

#include <algorithm>
#include <cstdio>
#include <utility>

#include "absl/strings/str_cat.h"

#include "agentflow/accelerator/model_route_evaluator.h"

namespace agentflow::accelerator {
namespace {

constexpr double kMarginEpsilon = 1e-9;

struct ScoredCandidate {
  std::size_t idx = 0;
  double prob = 0.0;
};

std::string FormatProb2(double v) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.2f", v);
  return std::string(buf);
}

void SelectNoulWarmup(const ToolWarmupRule& rule,
                      const PreparedWarmupRule& prepared,
                      const DecisionResult& decision,
                      std::vector<SelectedWarmup>* out_selected,
                      std::map<std::string, UniqueUpstreamHit>* out_unique_hits) {
  const NoulAnswer* ans =
      decision.FindNoul(prepared.question_id, rule.min_confidence);
  if (ans == nullptr || !IsValidUnitProbability(ans->confidence)) return;
  if (!IsValidUnitProbability(ans->probability) ||
      ans->probability < rule.min_probability) {
    return;
  }
  out_selected->push_back(SelectedWarmup{
      .rule_index = prepared.rule_index,
      .rule_id = prepared.question_id,
      .candidate = prepared.candidates[0],
      .confidence = ans->confidence,
      .probability = ans->probability,
  });
  out_unique_hits->emplace(prepared.question_id,
                           UniqueUpstreamHit{
                               .rule_index = prepared.rule_index,
                               .candidate = prepared.candidates[0],
                               .confidence = ans->confidence,
                               .probability = ans->probability,
                           });
}

std::vector<ScoredCandidate> RankChoiceCandidates(
    const PreparedWarmupRule& prepared, const ChoiceAnswer& ans) {
  std::vector<ScoredCandidate> ranked;
  ranked.reserve(prepared.candidates.size());
  if (!ans.probabilities.empty()) {
    for (std::size_t i = 0; i < prepared.candidates.size(); ++i) {
      const auto& key = prepared.candidates[i].key;
      auto it = ans.probabilities.find(key);
      if (it != ans.probabilities.end() && IsValidUnitProbability(it->second)) {
        ranked.push_back(ScoredCandidate{.idx = i, .prob = it->second});
      }
    }
    std::stable_sort(ranked.begin(), ranked.end(),
                     [](const ScoredCandidate& a, const ScoredCandidate& b) {
                       return a.prob > b.prob;
                     });
  } else {
    for (std::size_t i = 0; i < prepared.candidates.size(); ++i) {
      if (prepared.candidates[i].key == ans.choice) {
        ranked.push_back(ScoredCandidate{.idx = i, .prob = ans.confidence});
        break;
      }
    }
  }
  return ranked;
}

const WarmupCandidate* FindPreparedCandidate(const PreparedWarmupRule& prepared,
                                             std::string_view key) {
  for (const auto& c : prepared.candidates) {
    if (c.key == key) return &c;
  }
  return nullptr;
}

bool TrySelectSingleChoiceWarmup(
    const ToolWarmupRule& rule, const PreparedWarmupRule& prepared,
    const ChoiceAnswer& ans, const std::vector<ScoredCandidate>& ranked,
    double ranked_margin, std::vector<SelectedWarmup>* out_selected,
    std::map<std::string, UniqueUpstreamHit>* out_unique_hits,
    bool* margin_blocked) {
  const WarmupCandidate* chosen = FindPreparedCandidate(prepared, ans.choice);
  double chosen_prob = 0.0;
  bool has_valid_chosen_prob = false;
  if (chosen != nullptr) {
    if (!ans.probabilities.empty()) {
      auto it = ans.probabilities.find(ans.choice);
      if (it != ans.probabilities.end() && IsValidUnitProbability(it->second)) {
        chosen_prob = it->second;
        has_valid_chosen_prob = true;
      }
    } else {
      chosen_prob = ans.confidence;
      has_valid_chosen_prob = IsValidUnitProbability(chosen_prob);
    }
  }
  if (chosen == nullptr || !has_valid_chosen_prob) return false;

  const double chosen_margin =
      (prepared.candidates[ranked[0].idx].key == ans.choice)
          ? ranked_margin
          : (chosen_prob - ranked[0].prob);
  const bool chosen_margin_ok =
      (rule.min_margin <= 0.0) ||
      (chosen_margin + kMarginEpsilon >= rule.min_margin);
  if (ans.confidence < rule.min_confidence ||
      chosen_prob < rule.min_probability) {
    return false;
  }
  if (!chosen_margin_ok) {
    *margin_blocked = true;
    return false;
  }

  out_selected->push_back(SelectedWarmup{
      .rule_index = prepared.rule_index,
      .rule_id = prepared.question_id,
      .candidate = *chosen,
      .confidence = ans.confidence,
      .probability = chosen_prob,
  });
  out_unique_hits->emplace(prepared.question_id,
                           UniqueUpstreamHit{
                               .rule_index = prepared.rule_index,
                               .candidate = *chosen,
                               .confidence = ans.confidence,
                               .probability = chosen_prob,
                           });
  return true;
}

bool TrySelectMultiChoiceWarmup(
    const ToolWarmupRule& rule, const PreparedWarmupRule& prepared,
    const ChoiceAnswer& ans, const std::vector<ScoredCandidate>& ranked,
    bool ranked_margin_ok, std::vector<SelectedWarmup>* out_selected,
    std::map<std::string, UniqueUpstreamHit>* out_unique_hits,
    bool* margin_blocked) {
  std::vector<ScoredCandidate> hits;
  hits.reserve(ranked.size());
  for (const auto& sc : ranked) {
    if (sc.prob >= rule.min_probability) {
      hits.push_back(sc);
    }
  }
  if (ans.confidence < rule.min_confidence || hits.empty()) return false;
  if (!ranked_margin_ok) {
    *margin_blocked = true;
    return false;
  }

  const std::size_t limit = std::min(rule.max_selected, hits.size());
  for (std::size_t i = 0; i < limit; ++i) {
    out_selected->push_back(SelectedWarmup{
        .rule_index = prepared.rule_index,
        .rule_id = prepared.question_id,
        .candidate = prepared.candidates[hits[i].idx],
        .confidence = ans.confidence,
        .probability = hits[i].prob,
    });
  }
  if (limit == 1) {
    out_unique_hits->emplace(
        prepared.question_id,
        UniqueUpstreamHit{
            .rule_index = prepared.rule_index,
            .candidate = prepared.candidates[hits[0].idx],
            .confidence = ans.confidence,
            .probability = hits[0].prob,
        });
  }
  return true;
}

AmbiguousResolution BuildAmbiguousResolution(
    const ToolWarmupRule& rule, const PreparedWarmupRule& prepared,
    const ChoiceAnswer& ans, const std::vector<ScoredCandidate>& ranked,
    double ranked_margin) {
  AmbiguousResolution amb;
  amb.rule_id = prepared.question_id;
  amb.confidence = ans.confidence;
  amb.margin = std::max(0.0, ranked_margin);
  amb.prompt_hint = rule.ambiguous_prompt_hint;

  const std::size_t max_k =
      rule.ambiguous_max_candidates == 0 ? 3 : rule.ambiguous_max_candidates;
  amb.candidates.reserve(std::min(max_k, ranked.size()));
  for (const auto& sc : ranked) {
    if (amb.candidates.size() >= max_k) break;
    if (sc.prob <= 0.0 && !amb.candidates.empty()) break;
    const auto& c = prepared.candidates[sc.idx];
    amb.candidates.push_back(AmbiguousCandidate{
        .key = c.key,
        .description = c.description,
        .probability = sc.prob,
    });
  }
  return amb;
}

void AppendPrimaryWarmups(
    const std::vector<ToolWarmupRule>& warmup_rules,
    const std::unordered_set<std::string>& rules_with_dependents,
    const std::vector<SelectedWarmup>& selected,
    std::vector<PendingWarmup>* pending) {
  for (const auto& sel : selected) {
    const ToolWarmupRule& rule = warmup_rules[sel.rule_index];
    if (rule.action == WarmupAction::kSelectOnly) {
      continue;
    }
    const bool has_children = !rule.cascade_tools.empty() ||
                              rules_with_dependents.contains(sel.rule_id);
    // Pure upstream selector rules (no tool of their own, only driving
    // cascade_tools / depends_on) do not emit a self-execution record.
    if (sel.candidate.tool_name.empty() && !rule.tool && has_children) {
      continue;
    }
    pending->push_back(PendingWarmup{
        .rule_id = sel.rule_id,
        .candidate_key = sel.candidate.key,
        .tool_name = sel.candidate.tool_name,
        .args_json = sel.candidate.args_json,
        .confidence = sel.confidence,
        .probability = sel.probability,
        .direct_tool = rule.tool,
        .args_builder = rule.args_builder,
        .candidate_for_builder = sel.candidate,
        .result_validator = rule.result_validator,
    });
  }
}

void AppendCascadeToolWarmups(
    const std::vector<ToolWarmupRule>& warmup_rules,
    const std::vector<PreparedWarmupRule>& prepared_warmups,
    const std::map<std::string, UniqueUpstreamHit>& unique_hits,
    std::vector<PendingWarmup>* pending) {
  for (const auto& prepared : prepared_warmups) {
    auto hit_it = unique_hits.find(prepared.question_id);
    if (hit_it == unique_hits.end()) continue;
    const auto& hit = hit_it->second;
    const ToolWarmupRule& upstream_rule = warmup_rules[prepared.rule_index];
    if (upstream_rule.action == WarmupAction::kSelectOnly) continue;

    for (std::size_t ci = 0; ci < upstream_rule.cascade_tools.size(); ++ci) {
      const CascadeToolSpec& spec = upstream_rule.cascade_tools[ci];
      const std::string eff_tool =
          !spec.tool_name.empty()
              ? spec.tool_name
              : (spec.tool ? spec.tool->Schema().name : std::string());
      const std::string rec_rule_id =
          !spec.id.empty()
              ? spec.id
              : absl::StrCat(prepared.question_id, ":",
                             eff_tool.empty() ? absl::StrCat("cascade_", ci)
                                              : eff_tool);
      auto built_args = BuildDependentArgs(
          spec.args_template_json, spec.args_from_upstream_key_param,
          spec.args_builder, prepared.question_id, hit.candidate);
      PendingWarmup pw;
      pw.rule_id = rec_rule_id;
      pw.upstream_rule_id = prepared.question_id;
      pw.candidate_key = hit.candidate.key;
      pw.tool_name = eff_tool;
      if (built_args.ok()) {
        pw.args_json = std::move(*built_args);
      } else {
        pw.args_json = spec.args_template_json;
        pw.pre_args_error = built_args.status();
      }
      pw.confidence = hit.confidence;
      pw.probability = hit.probability;
      pw.direct_tool = spec.tool;
      pw.result_validator = spec.result_validator;
      pending->push_back(std::move(pw));
    }
  }
}

void AppendDependentRuleWarmups(
    const std::vector<ToolWarmupRule>& warmup_rules,
    const std::map<std::string, UniqueUpstreamHit>& unique_hits,
    std::vector<PendingWarmup>* pending) {
  for (std::size_t i = 0; i < warmup_rules.size(); ++i) {
    const ToolWarmupRule& dep_rule = warmup_rules[i];
    if (dep_rule.depends_on.empty()) continue;
    if (dep_rule.action == WarmupAction::kSelectOnly) continue;
    if (!ValidateWarmupRule(dep_rule, i).ok()) continue;

    auto hit_it = unique_hits.find(dep_rule.depends_on);
    if (hit_it == unique_hits.end()) continue;
    const auto& hit = hit_it->second;
    if (warmup_rules[hit.rule_index].action == WarmupAction::kSelectOnly) {
      continue;
    }

    const std::string dep_qid = EffectiveWarmupRuleId(dep_rule, i);
    const std::string fallback_tool =
        !dep_rule.tool_name.empty()
            ? dep_rule.tool_name
            : (dep_rule.tool ? dep_rule.tool->Schema().name : std::string());

    auto push_dependent = [&](std::string candidate_key, std::string tool_name,
                              absl::StatusOr<std::string> built_args,
                              std::string raw_args_fallback) {
      PendingWarmup pw;
      pw.rule_id = dep_qid;
      pw.upstream_rule_id = dep_rule.depends_on;
      pw.candidate_key = std::move(candidate_key);
      pw.tool_name = std::move(tool_name);
      if (built_args.ok()) {
        pw.args_json = std::move(*built_args);
      } else {
        pw.args_json = std::move(raw_args_fallback);
        pw.pre_args_error = built_args.status();
      }
      pw.confidence = hit.confidence;
      pw.probability = hit.probability;
      pw.direct_tool = dep_rule.tool;
      pw.result_validator = dep_rule.result_validator;
      pending->push_back(std::move(pw));
    };

    if (dep_rule.static_candidates.empty()) {
      push_dependent(
          hit.candidate.key, fallback_tool,
          BuildDependentArgs(dep_rule.args_template_json,
                             dep_rule.args_from_upstream_key_param,
                             dep_rule.args_builder, dep_rule.depends_on,
                             hit.candidate),
          dep_rule.args_template_json);
    } else {
      for (const auto& c : dep_rule.static_candidates) {
        const std::string eff_tool =
            c.tool_name.empty() ? fallback_tool : c.tool_name;
        absl::StatusOr<std::string> built_args =
            !c.args_json.empty()
                ? RenderJsonArgsTemplate(c.args_json, dep_rule.depends_on,
                                         hit.candidate.key)
                : BuildDependentArgs(dep_rule.args_template_json,
                                     dep_rule.args_from_upstream_key_param,
                                     dep_rule.args_builder, dep_rule.depends_on,
                                     hit.candidate);
        push_dependent(c.key.empty() ? hit.candidate.key : c.key, eff_tool,
                       std::move(built_args),
                       !c.args_json.empty() ? c.args_json
                                            : dep_rule.args_template_json);
      }
    }
  }
}

}  // namespace

void SelectWarmupsForRule(
    const ToolWarmupRule& rule, const PreparedWarmupRule& prepared,
    const DecisionResult& decision, std::vector<SelectedWarmup>* out_selected,
    std::map<std::string, UniqueUpstreamHit>* out_unique_hits,
    std::vector<AmbiguousResolution>* out_ambiguous) {
  if (prepared.is_noul) {
    SelectNoulWarmup(rule, prepared, decision, out_selected, out_unique_hits);
    return;
  }

  const ChoiceAnswer* ans =
      decision.FindChoice(prepared.question_id, /*min_confidence=*/0.0);
  if (ans == nullptr || !IsValidUnitProbability(ans->confidence)) return;

  // Respect explicit "none" decline across all modes (Miss -> silent fail-open).
  if (rule.include_none_option && ans->choice == rule.none_option_key) {
    return;
  }

  const std::vector<ScoredCandidate> ranked =
      RankChoiceCandidates(prepared, *ans);
  if (ranked.empty()) return;

  const double top1_prob = ranked[0].prob;
  const double top2_prob = (ranked.size() >= 2) ? ranked[1].prob : 0.0;
  const double ranked_margin = top1_prob - top2_prob;
  const bool ranked_margin_ok =
      (rule.min_margin <= 0.0) ||
      (ranked_margin + kMarginEpsilon >= rule.min_margin);

  bool margin_blocked = false;
  const bool direct_hit =
      (rule.max_selected <= 1 || ans->probabilities.empty())
          ? TrySelectSingleChoiceWarmup(rule, prepared, *ans, ranked,
                                        ranked_margin, out_selected,
                                        out_unique_hits, &margin_blocked)
          : TrySelectMultiChoiceWarmup(rule, prepared, *ans, ranked,
                                       ranked_margin_ok, out_selected,
                                       out_unique_hits, &margin_blocked);
  if (direct_hit) return;

  const bool emit_ambiguous =
      (rule.ambiguous_min_probability > 0.0 &&
       top1_prob >= rule.ambiguous_min_probability) ||
      (rule.ambiguous_min_probability == 0.0 && margin_blocked);
  if (emit_ambiguous) {
    out_ambiguous->push_back(
        BuildAmbiguousResolution(rule, prepared, *ans, ranked, ranked_margin));
  }
}

std::string FormatAmbiguousResolutionsPrompt(
    const std::vector<AmbiguousResolution>& ambiguous_resolutions) {
  if (ambiguous_resolutions.empty()) return {};
  std::string out =
      "[Pre-Turn Disambiguation Notice]\n"
      "The user's request may refer to one of multiple plausible candidates "
      "and could not be resolved uniquely. Before taking action or assuming a "
      "single target, ask the user a brief clarifying question using the "
      "candidates below:\n";
  for (const auto& amb : ambiguous_resolutions) {
    absl::StrAppend(&out, "- Rule `", amb.rule_id, "` (confidence=",
                    FormatProb2(amb.confidence),
                    ", margin=", FormatProb2(amb.margin), "):\n");
    if (!amb.prompt_hint.empty()) {
      absl::StrAppend(&out, "  Hint: ", amb.prompt_hint, "\n");
    }
    if (!amb.candidates.empty()) {
      absl::StrAppend(&out, "  Candidates:\n");
      for (std::size_t i = 0; i < amb.candidates.size(); ++i) {
        const auto& c = amb.candidates[i];
        absl::StrAppend(&out, "  ", i + 1, ". `", c.key, "` (",
                        FormatProb2(c.probability), "): ", c.description, "\n");
      }
    }
  }
  return out;
}

std::vector<PendingWarmup> PlanPendingWarmups(
    const std::vector<ToolWarmupRule>& warmup_rules,
    const std::vector<PreparedWarmupRule>& prepared_warmups,
    const std::unordered_set<std::string>& rules_with_dependents,
    const std::vector<SelectedWarmup>& selected,
    const std::map<std::string, UniqueUpstreamHit>& unique_hits) {
  std::vector<PendingWarmup> pending;
  pending.reserve(selected.size());
  AppendPrimaryWarmups(warmup_rules, rules_with_dependents, selected, &pending);
  AppendCascadeToolWarmups(warmup_rules, prepared_warmups, unique_hits,
                           &pending);
  AppendDependentRuleWarmups(warmup_rules, unique_hits, &pending);
  return pending;
}

}  // namespace agentflow::accelerator
