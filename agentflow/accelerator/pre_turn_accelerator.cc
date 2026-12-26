// agentflow/accelerator/pre_turn_accelerator.cc
#include "agentflow/accelerator/pre_turn_accelerator.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <exception>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/str_split.h"
#include <nlohmann/json.hpp>

#include "agentflow/core/json_text.h"
#include "agentflow/inference/model_name.h"
#include "agentflow/runtime/session_mailbox.h"

namespace agentflow::accelerator {
namespace {

using json = nlohmann::json;

constexpr std::size_t kMaxDecisionQuestions = 1000;
constexpr std::size_t kMinClosedSetItems = 2;
constexpr std::size_t kMaxClosedSetItems = 255;
// OpenAI /v1/chat/completions enforces a 40-char ceiling on tool_call_id.
constexpr std::size_t kMaxSyntheticCallIdLen = 40;

bool IsValidUnitThreshold(double v) noexcept {
  return std::isfinite(v) && v >= 0.0 && v <= 1.0;
}

std::string EffectiveModelRouteId(const ModelRouteRule& rule) {
  return rule.id.empty() ? std::string("model_route") : rule.id;
}

std::string EffectiveWarmupRuleId(const ToolWarmupRule& rule,
                                  std::size_t index) {
  return rule.id.empty() ? absl::StrCat("warmup_", index) : rule.id;
}

bool HasValidDecisionInput(const DecisionInput& input) {
  if (input.is_raw_json) {
    return !input.raw_json.empty();
  }
  if (input.parts.empty()) return false;
  if (input.parts.size() == 1 &&
      input.parts[0].kind == DecisionInputPart::Kind::kText) {
    return !input.parts[0].text.empty();
  }
  return true;
}

bool InputHasImage(const DecisionInput& input) {
  if (input.is_raw_json) return false;
  for (const auto& part : input.parts) {
    if (part.kind == DecisionInputPart::Kind::kInlineMedia ||
        part.kind == DecisionInputPart::Kind::kFileUri) {
      if (part.media_type == "image" ||
          absl::StartsWith(part.mime_type, "image/")) {
        return true;
      }
    }
  }
  return false;
}

std::string SanitizeTurnTag(std::string_view turn_id, std::size_t max_len) {
  std::string out;
  out.reserve(std::min(turn_id.size(), max_len));
  for (unsigned char c : turn_id) {
    if (out.size() >= max_len) break;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_') {
      out.push_back(static_cast<char>(c));
    }
  }
  return out;
}

absl::Status ValidateModelRouteRule(const ModelRouteRule& rule) {
  if (rule.instructions.empty()) {
    return absl::InvalidArgumentError(
        "model_route_rule instructions must not be empty");
  }
  if (!IsValidUnitThreshold(rule.min_confidence)) {
    return absl::InvalidArgumentError(
        "model_route_rule min_confidence must be finite in [0.0, 1.0]");
  }
  if (!IsValidUnitThreshold(rule.min_probability)) {
    return absl::InvalidArgumentError(
        "model_route_rule min_probability must be finite in [0.0, 1.0]");
  }
  if (rule.mode == ModelRouteMode::kScore) {
    if (rule.score_levels.size() < kMinClosedSetItems ||
        rule.score_levels.size() > kMaxClosedSetItems) {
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
    if (rule.choice_options.size() < kMinClosedSetItems ||
        rule.choice_options.size() > kMaxClosedSetItems) {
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

constexpr double kMarginEpsilon = 1e-9;

std::string FormatProb2(double v) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.2f", v);
  return std::string(buf);
}

void SubstitutePlaceholdersInJson(json* node, std::string_view full_placeholder,
                                  std::string_view short_placeholder,
                                  std::string_view value) {
  if (node == nullptr) return;
  if (node->is_string()) {
    std::string s = node->get<std::string>();
    std::string replaced = absl::StrReplaceAll(
        s, {{full_placeholder, value}, {short_placeholder, value}});
    if (replaced != s) {
      *node = std::move(replaced);
    }
  } else if (node->is_object()) {
    for (auto& [k, v] : node->items()) {
      SubstitutePlaceholdersInJson(&v, full_placeholder, short_placeholder,
                                   value);
    }
  } else if (node->is_array()) {
    for (auto& elem : *node) {
      SubstitutePlaceholdersInJson(&elem, full_placeholder, short_placeholder,
                                   value);
    }
  }
}

absl::StatusOr<std::string> RenderJsonArgsTemplate(
    std::string_view template_json, std::string_view upstream_rule_id,
    std::string_view upstream_choice) {
  json parsed = json::parse(template_json, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return absl::InvalidArgumentError(
        "warmup args_template_json must be a valid JSON object string");
  }
  const std::string full_placeholder =
      absl::StrCat("{{warmup.", upstream_rule_id, ".choice}}");
  constexpr std::string_view kShortPlaceholder = "{{upstream.choice}}";
  SubstitutePlaceholdersInJson(&parsed, full_placeholder, kShortPlaceholder,
                               upstream_choice);
  return DumpJsonLenient(parsed);
}

absl::StatusOr<std::string> BuildDependentArgs(
    std::string_view args_template_json,
    std::string_view args_from_upstream_key_param,
    const std::function<std::string(const WarmupCandidate&)>& args_builder,
    std::string_view upstream_rule_id,
    const WarmupCandidate& upstream_candidate) {
  if (!args_template_json.empty()) {
    return RenderJsonArgsTemplate(args_template_json, upstream_rule_id,
                                  upstream_candidate.key);
  }
  if (!args_from_upstream_key_param.empty()) {
    return DumpJsonLenient(
        json{{std::string(args_from_upstream_key_param),
              upstream_candidate.key}});
  }
  if (args_builder) {
    try {
      std::string built = args_builder(upstream_candidate);
      if (built.empty()) {
        return absl::InvalidArgumentError(
            "warmup args_json must be a valid JSON object string");
      }
      return built;
    } catch (const std::exception& e) {
      return absl::InvalidArgumentError(
          absl::StrCat("args_builder threw: ", e.what()));
    } catch (...) {
      return absl::InvalidArgumentError("args_builder threw unknown exception");
    }
  }
  return std::string("{}");
}

absl::Status ValidateWarmupRule(const ToolWarmupRule& rule, std::size_t index) {
  const std::string qid = EffectiveWarmupRuleId(rule, index);
  const bool is_dependent = !rule.depends_on.empty();
  if (!is_dependent && rule.instructions.empty()) {
    return absl::InvalidArgumentError(
        absl::StrCat("warmup rule '", qid, "' instructions must not be empty"));
  }
  if (!IsValidUnitThreshold(rule.min_confidence)) {
    return absl::InvalidArgumentError(absl::StrCat(
        "warmup rule '", qid, "' min_confidence must be finite in [0.0, 1.0]"));
  }
  if (!IsValidUnitThreshold(rule.min_probability)) {
    return absl::InvalidArgumentError(absl::StrCat(
        "warmup rule '", qid, "' min_probability must be finite in [0.0, 1.0]"));
  }
  if (!IsValidUnitThreshold(rule.ambiguous_min_probability)) {
    return absl::InvalidArgumentError(absl::StrCat(
        "warmup rule '", qid,
        "' ambiguous_min_probability must be finite in [0.0, 1.0]"));
  }
  if (!IsValidUnitThreshold(rule.min_margin)) {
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

const nlohmann::ordered_json* ResolveJsonPath(
    const nlohmann::ordered_json& root, std::string_view dotted_path) {
  if (dotted_path.empty()) return &root;
  const nlohmann::ordered_json* cur = &root;
  for (std::string_view seg : absl::StrSplit(dotted_path, '.')) {
    if (seg.empty() || !cur->is_object()) return nullptr;
    auto it = cur->find(std::string(seg));
    if (it == cur->end()) return nullptr;
    cur = &(*it);
  }
  return cur;
}

void ExtractFromStateJson(const State& state,
                          const StateJsonCandidateSource& src,
                          std::vector<WarmupCandidate>* out) {
  const nlohmann::ordered_json* root = AsJson(state);
  if (root == nullptr) return;
  const nlohmann::ordered_json* arr = ResolveJsonPath(*root, src.array_path);
  if (arr == nullptr || !arr->is_array()) return;

  for (const auto& elem : *arr) {
    if (elem.is_string()) {
      const std::string key = elem.get<std::string>();
      if (key.empty()) continue;
      WarmupCandidate c;
      c.key = key;
      c.description = key;
      c.tool_name = src.tool_name;
      if (!src.args_key_param.empty()) {
        c.args_json = DumpJsonLenient(json{{src.args_key_param, key}});
      }
      out->push_back(std::move(c));
    } else if (elem.is_object()) {
      auto key_it = elem.find(src.key_field);
      if (key_it == elem.end() || !key_it->is_string()) continue;
      const std::string key = key_it->get<std::string>();
      if (key.empty()) continue;

      WarmupCandidate c;
      c.key = key;
      if (!src.description_field.empty()) {
        auto desc_it = elem.find(src.description_field);
        if (desc_it != elem.end() && desc_it->is_string()) {
          c.description = desc_it->get<std::string>();
        }
      }
      if (c.description.empty()) c.description = key;
      c.tool_name = src.tool_name;

      if (!src.args_field.empty()) {
        auto args_it = elem.find(src.args_field);
        if (args_it != elem.end() && args_it->is_object()) {
          c.args_json = args_it->dump(/*indent=*/-1, /*indent_char=*/' ',
                                      /*ensure_ascii=*/false,
                                      nlohmann::json::error_handler_t::replace);
        }
      }
      if (c.args_json.empty() && !src.args_key_param.empty()) {
        c.args_json = DumpJsonLenient(json{{src.args_key_param, key}});
      }
      out->push_back(std::move(c));
    }
  }
}

void ExtractFromSkillLibrary(const SkillLibraryCandidateSource& src,
                             std::vector<WarmupCandidate>* out) {
  if (!src.library) return;
  const std::string tool_name =
      src.tool_name.empty() ? std::string(skills::kLoadSkillToolName)
                            : src.tool_name;

  auto append_skill = [&](const skills::Skill* s) {
    if (s == nullptr || s->name.empty()) return;
    WarmupCandidate c;
    c.key = s->name;
    c.description = s->description.empty() ? s->name : s->description;
    c.tool_name = tool_name;
    c.args_json = DumpJsonLenient(json{{"name", s->name}});
    out->push_back(std::move(c));
  };

  if (!src.visible_skills.empty()) {
    for (const auto& name : src.visible_skills) {
      append_skill(src.library->Find(name));
    }
  } else {
    for (const skills::Skill* s : src.library->All()) {
      append_skill(s);
    }
  }
}

struct PreparedWarmupRule {
  std::size_t rule_index = 0;
  std::string question_id;
  bool is_noul = false;
  std::vector<WarmupCandidate> candidates;
};

std::vector<WarmupCandidate> CollectRuleCandidates(const ToolWarmupRule& rule,
                                                   const State* state) {
  std::vector<WarmupCandidate> raw;
  raw.insert(raw.end(), rule.static_candidates.begin(),
             rule.static_candidates.end());

  if (state != nullptr && rule.state_json_source.has_value()) {
    ExtractFromStateJson(*state, *rule.state_json_source, &raw);
  }
  if (state != nullptr && rule.state_extractor) {
    try {
      auto extracted = rule.state_extractor(*state);
      raw.insert(raw.end(), std::make_move_iterator(extracted.begin()),
                 std::make_move_iterator(extracted.end()));
    } catch (...) {
      // Fail-Open: swallow exceptions from user state extractor.
    }
  }
  if (rule.skill_source.has_value()) {
    ExtractFromSkillLibrary(*rule.skill_source, &raw);
  }

  const std::string fallback_tool_name =
      !rule.tool_name.empty()
          ? rule.tool_name
          : (rule.tool ? rule.tool->Schema().name : std::string());

  const bool uses_none_sentinel =
      rule.include_none_option &&
      rule.question_mode != WarmupQuestionMode::kNoul;
  const std::size_t cap =
      uses_none_sentinel ? (kMaxClosedSetItems - 1) : kMaxClosedSetItems;

  std::vector<WarmupCandidate> deduped;
  deduped.reserve(std::min(raw.size(), cap));
  std::unordered_set<std::string> seen_keys;

  for (auto& c : raw) {
    if (deduped.size() >= cap) break;
    if (c.key.empty()) continue;
    if (uses_none_sentinel && c.key == rule.none_option_key) continue;
    if (!seen_keys.insert(c.key).second) continue;

    if (c.description.empty()) c.description = c.key;
    if (c.tool_name.empty()) c.tool_name = fallback_tool_name;
    deduped.push_back(std::move(c));
  }
  return deduped;
}

std::optional<DecisionQuestion> BuildWarmupQuestion(
    const ToolWarmupRule& rule, const std::vector<WarmupCandidate>& candidates,
    bool* is_noul_out) {
  if (candidates.empty() || rule.max_selected == 0 ||
      rule.instructions.empty()) {
    return std::nullopt;
  }

  const bool use_noul =
      (rule.question_mode == WarmupQuestionMode::kNoul) ||
      (rule.question_mode == WarmupQuestionMode::kAuto &&
       candidates.size() == 1 && !rule.include_none_option);

  if (use_noul) {
    if (candidates.size() != 1) return std::nullopt;
    *is_noul_out = true;
    const std::string true_criteria =
        rule.noul_true_criteria.empty() ? candidates[0].description
                                        : rule.noul_true_criteria;
    return DecisionQuestion::Noul(rule.instructions, true_criteria,
                                  rule.noul_false_criteria);
  }

  std::map<std::string, std::string> options;
  for (const auto& c : candidates) {
    options.emplace(c.key, c.description);
  }
  if (rule.include_none_option) {
    if (rule.none_option_key.empty() || rule.none_option_description.empty()) {
      return std::nullopt;
    }
    options.emplace(rule.none_option_key, rule.none_option_description);
  }
  if (options.size() < kMinClosedSetItems ||
      options.size() > kMaxClosedSetItems) {
    return std::nullopt;
  }
  *is_noul_out = false;
  return DecisionQuestion::Choice(rule.instructions, std::move(options));
}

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

void SelectWarmupsForRule(
    const ToolWarmupRule& rule, const PreparedWarmupRule& prepared,
    const DecisionResult& decision, std::vector<SelectedWarmup>* out_selected,
    std::map<std::string, UniqueUpstreamHit>* out_unique_hits,
    std::vector<AmbiguousResolution>* out_ambiguous) {
  if (prepared.is_noul) {
    const NoulAnswer* ans =
        decision.FindNoul(prepared.question_id, rule.min_confidence);
    if (ans == nullptr || !IsValidUnitThreshold(ans->confidence)) return;
    if (!IsValidUnitThreshold(ans->probability) ||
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
    return;
  }

  const ChoiceAnswer* ans =
      decision.FindChoice(prepared.question_id, /*min_confidence=*/0.0);
  if (ans == nullptr || !IsValidUnitThreshold(ans->confidence)) return;

  // Respect explicit "none" decline across all modes (Miss -> silent fail-open).
  if (rule.include_none_option && ans->choice == rule.none_option_key) {
    return;
  }

  auto find_candidate = [&](std::string_view key) -> const WarmupCandidate* {
    for (const auto& c : prepared.candidates) {
      if (c.key == key) return &c;
    }
    return nullptr;
  };

  struct ScoredCandidate {
    std::size_t idx = 0;
    double prob = 0.0;
  };
  std::vector<ScoredCandidate> ranked;
  ranked.reserve(prepared.candidates.size());
  if (!ans->probabilities.empty()) {
    for (std::size_t i = 0; i < prepared.candidates.size(); ++i) {
      const auto& key = prepared.candidates[i].key;
      auto it = ans->probabilities.find(key);
      if (it != ans->probabilities.end() && IsValidUnitThreshold(it->second)) {
        ranked.push_back(ScoredCandidate{.idx = i, .prob = it->second});
      }
    }
    std::stable_sort(ranked.begin(), ranked.end(),
                     [](const ScoredCandidate& a, const ScoredCandidate& b) {
                       return a.prob > b.prob;
                     });
  } else {
    for (std::size_t i = 0; i < prepared.candidates.size(); ++i) {
      if (prepared.candidates[i].key == ans->choice) {
        ranked.push_back(ScoredCandidate{.idx = i, .prob = ans->confidence});
        break;
      }
    }
  }
  if (ranked.empty()) return;

  const double top1_prob = ranked[0].prob;
  const double top2_prob = (ranked.size() >= 2) ? ranked[1].prob : 0.0;
  const double ranked_margin = top1_prob - top2_prob;
  const bool ranked_margin_ok =
      (rule.min_margin <= 0.0) ||
      (ranked_margin + kMarginEpsilon >= rule.min_margin);

  bool margin_blocked = false;

  if (rule.max_selected <= 1 || ans->probabilities.empty()) {
    const WarmupCandidate* chosen = find_candidate(ans->choice);
    double chosen_prob = 0.0;
    bool has_valid_chosen_prob = false;
    if (chosen != nullptr) {
      if (!ans->probabilities.empty()) {
        auto it = ans->probabilities.find(ans->choice);
        if (it != ans->probabilities.end() &&
            IsValidUnitThreshold(it->second)) {
          chosen_prob = it->second;
          has_valid_chosen_prob = true;
        }
      } else {
        chosen_prob = ans->confidence;
        has_valid_chosen_prob = IsValidUnitThreshold(chosen_prob);
      }
    }

    if (chosen != nullptr && has_valid_chosen_prob) {
      const double chosen_margin =
          (prepared.candidates[ranked[0].idx].key == ans->choice)
              ? ranked_margin
              : (chosen_prob - top1_prob);
      const bool chosen_margin_ok =
          (rule.min_margin <= 0.0) ||
          (chosen_margin + kMarginEpsilon >= rule.min_margin);
      if (ans->confidence >= rule.min_confidence &&
          chosen_prob >= rule.min_probability) {
        if (chosen_margin_ok) {
          out_selected->push_back(SelectedWarmup{
              .rule_index = prepared.rule_index,
              .rule_id = prepared.question_id,
              .candidate = *chosen,
              .confidence = ans->confidence,
              .probability = chosen_prob,
          });
          out_unique_hits->emplace(prepared.question_id,
                                   UniqueUpstreamHit{
                                       .rule_index = prepared.rule_index,
                                       .candidate = *chosen,
                                       .confidence = ans->confidence,
                                       .probability = chosen_prob,
                                   });
          return;
        }
        margin_blocked = true;
      }
    }
  } else {
    // Multi-hit Choice selection: rank non-none candidates meeting
    // min_probability by probability descending, breaking ties by declaration
    // order.
    std::vector<ScoredCandidate> hits;
    hits.reserve(ranked.size());
    for (const auto& sc : ranked) {
      if (sc.prob >= rule.min_probability) {
        hits.push_back(sc);
      }
    }
    if (ans->confidence >= rule.min_confidence && !hits.empty()) {
      if (ranked_margin_ok) {
        const std::size_t limit = std::min(rule.max_selected, hits.size());
        for (std::size_t i = 0; i < limit; ++i) {
          out_selected->push_back(SelectedWarmup{
              .rule_index = prepared.rule_index,
              .rule_id = prepared.question_id,
              .candidate = prepared.candidates[hits[i].idx],
              .confidence = ans->confidence,
              .probability = hits[i].prob,
          });
        }
        if (limit == 1) {
          out_unique_hits->emplace(
              prepared.question_id,
              UniqueUpstreamHit{
                  .rule_index = prepared.rule_index,
                  .candidate = prepared.candidates[hits[0].idx],
                  .confidence = ans->confidence,
                  .probability = hits[0].prob,
              });
        }
        return;
      }
      margin_blocked = true;
    }
  }

  // Not a Direct Hit: check Ambiguous zone.
  const bool emit_ambiguous =
      (rule.ambiguous_min_probability > 0.0 &&
       top1_prob >= rule.ambiguous_min_probability) ||
      (rule.ambiguous_min_probability == 0.0 && margin_blocked);
  if (!emit_ambiguous) {
    return;
  }

  AmbiguousResolution amb;
  amb.rule_id = prepared.question_id;
  amb.confidence = ans->confidence;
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
  out_ambiguous->push_back(std::move(amb));
}

std::shared_ptr<Tool> ResolveTool(const std::shared_ptr<Tool>& direct_tool,
                                  const PreTurnRequest& request,
                                  std::string_view tool_name) {
  if (direct_tool &&
      (tool_name.empty() || direct_tool->Schema().name == tool_name)) {
    return direct_tool;
  }
  for (const auto& extra : request.extra_tools) {
    if (extra && extra->Schema().name == tool_name) {
      return extra;
    }
  }
  if (request.tool_registry) {
    return request.tool_registry->Find(tool_name);
  }
  return nullptr;
}

std::string EvaluateModelRouteRule(const ModelRouteRule& rule,
                                   std::string_view question_id,
                                   const DecisionResult& decision,
                                   bool* applied_out) {
  *applied_out = false;
  if (decision.degraded) return {};

  if (rule.mode == ModelRouteMode::kScore) {
    const ScoreAnswer* ans = decision.FindScore(question_id, rule.min_confidence);
    if (ans == nullptr || !IsValidUnitThreshold(ans->confidence) ||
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
  if (ans == nullptr || !IsValidUnitThreshold(ans->confidence)) return {};
  if (rule.min_probability > 0.0) {
    auto pit = ans->probabilities.find(ans->choice);
    if (pit == ans->probabilities.end() || !IsValidUnitThreshold(pit->second) ||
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

}  // namespace

std::string_view ToString(WarmupStatus status) noexcept {
  switch (status) {
    case WarmupStatus::kExecutedAndInjected:
      return "executed_and_injected";
    case WarmupStatus::kExecutedWithoutConversation:
      return "executed_without_conversation";
    case WarmupStatus::kSkippedNotReadOnly:
      return "skipped_not_read_only";
    case WarmupStatus::kSkippedToolNotFound:
      return "skipped_tool_not_found";
    case WarmupStatus::kSkippedInvalidArgs:
      return "skipped_invalid_args";
    case WarmupStatus::kSkippedDuplicate:
      return "skipped_duplicate";
    case WarmupStatus::kSkippedInjectionUnsupported:
      return "skipped_injection_unsupported";
    case WarmupStatus::kExecutionFailed:
      return "execution_failed";
    case WarmupStatus::kExecutionTimedOut:
      return "execution_timed_out";
    case WarmupStatus::kExecutionCancelled:
      return "execution_cancelled";
    case WarmupStatus::kRejectedByValidator:
      return "rejected_by_validator";
    case WarmupStatus::kInjectionFailed:
      return "injection_failed";
  }
  return "unknown";
}

std::string PreTurnResult::FormatAmbiguousContextPrompt() const {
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

SendOptions PreTurnResult::BuildSendOptions(std::string_view sticky_model,
                                            bool allow_tools) const {
  SendOptions opts;
  opts.allow_tools = allow_tools;
  if (!model_resolution.effective_model.empty() &&
      model_resolution.effective_model != sticky_model) {
    opts.model_override = model_resolution.effective_model;
  }
  return opts;
}

PreTurnAccelerator::PreTurnAccelerator(PreTurnAcceleratorConfig config)
    : config_(std::move(config)) {}

absl::Status PreTurnAccelerator::ValidateConfig(
    const PreTurnAcceleratorConfig& config) {
  if (config.decision_timeout_override.has_value() &&
      *config.decision_timeout_override <= std::chrono::milliseconds::zero()) {
    return absl::InvalidArgumentError(
        "decision_timeout_override must be positive when set");
  }
  if (config.warmup_timeout < std::chrono::milliseconds::zero()) {
    return absl::InvalidArgumentError("warmup_timeout must be non-negative");
  }

  std::set<std::string> seen_ids;
  if (config.model_route_rule.has_value()) {
    if (auto s = ValidateModelRouteRule(*config.model_route_rule); !s.ok()) {
      return s;
    }
    seen_ids.insert(EffectiveModelRouteId(*config.model_route_rule));
  }

  std::unordered_map<std::string, std::size_t> warmup_rule_index;
  std::size_t decision_question_count =
      config.model_route_rule.has_value() ? 1 : 0;

  for (std::size_t i = 0; i < config.warmup_rules.size(); ++i) {
    if (auto s = ValidateWarmupRule(config.warmup_rules[i], i); !s.ok()) {
      return s;
    }
    const std::string qid = EffectiveWarmupRuleId(config.warmup_rules[i], i);
    if (!seen_ids.insert(qid).second) {
      return absl::InvalidArgumentError(
          absl::StrCat("duplicate rule question id '", qid, "'"));
    }
    warmup_rule_index.emplace(qid, i);
    if (config.warmup_rules[i].depends_on.empty()) {
      ++decision_question_count;
    }
  }

  for (std::size_t i = 0; i < config.warmup_rules.size(); ++i) {
    const auto& rule = config.warmup_rules[i];
    if (rule.depends_on.empty()) continue;
    const std::string qid = EffectiveWarmupRuleId(rule, i);
    if (rule.depends_on == qid) {
      return absl::InvalidArgumentError(absl::StrCat(
          "warmup rule '", qid, "' cannot depend on itself"));
    }
    auto it = warmup_rule_index.find(rule.depends_on);
    if (it == warmup_rule_index.end()) {
      return absl::InvalidArgumentError(absl::StrCat(
          "warmup rule '", qid, "' depends_on unknown warmup rule '",
          rule.depends_on, "'"));
    }
    if (!config.warmup_rules[it->second].depends_on.empty()) {
      return absl::InvalidArgumentError(absl::StrCat(
          "warmup rule '", qid, "' depends_on dependent rule '",
          rule.depends_on, "' (only two-phase cascading is supported)"));
    }
  }

  if (decision_question_count > kMaxDecisionQuestions) {
    return absl::InvalidArgumentError(
        "total configured rules exceed maximum of 1000 decision questions");
  }
  return absl::OkStatus();
}

std::string PreTurnAccelerator::NextCallId(std::string_view turn_id,
                                           std::size_t index) {
  static std::atomic<std::uint64_t> global_seq{0};
  const std::uint64_t seq =
      global_seq.fetch_add(1, std::memory_order_relaxed) + 1;
  constexpr std::string_view kPrefix = "warmup_";
  const std::string suffix = absl::StrCat("_", seq, "_", index);

  if (kPrefix.size() + suffix.size() < kMaxSyntheticCallIdLen) {
    // Budget for "<tag>_" between "warmup_" and "_<seq>_<index>".
    const std::size_t max_tag =
        kMaxSyntheticCallIdLen - kPrefix.size() - suffix.size();
    const std::string tag = SanitizeTurnTag(turn_id, max_tag);
    if (!tag.empty()) {
      return absl::StrCat(kPrefix, tag, suffix);
    }
  }

  std::string id = absl::StrCat("w", suffix);
  if (id.size() > kMaxSyntheticCallIdLen) {
    id.resize(kMaxSyntheticCallIdLen);
  }
  return id;
}

asio::awaitable<PreTurnResult> PreTurnAccelerator::Run(
    const PreTurnRequest& request, const CancelToken& cancel) const {
  const auto started = std::chrono::steady_clock::now();
  PreTurnResult result;

  const ModelCatalog kEmptyCatalog;
  const ModelCatalog& catalog =
      config_.model_catalog ? *config_.model_catalog : kEmptyCatalog;

  auto finalize_elapsed = [&]() {
    result.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
  };

  result.has_image = request.has_image || InputHasImage(request.decision_input);

  // Early cancellation check: zero RPCs, zero attachment work, zero warmups.
  if (cancel.IsCancelled()) {
    result.decision_result.degraded = true;
    result.decision_result.fallback_reason = DecisionFallbackReason::kCancelled;
    result.decision_result.status =
        absl::CancelledError("pre-turn accelerator cancelled");
    result.model_resolution = ResolveEffectiveModel(
        catalog, request.user_locked_model, /*turn_model_override=*/"",
        request.default_model, result.has_image);
    finalize_elapsed();
    co_return result;
  }

  // ── Assemble single merged DecisionRequest ────────────────────────────────
  DecisionRequest decision_req;
  decision_req.input = request.decision_input;
  if (config_.decision_timeout_override.has_value() &&
      *config_.decision_timeout_override > std::chrono::milliseconds::zero()) {
    decision_req.timeout_override = config_.decision_timeout_override;
  }

  bool route_question_added = false;
  std::string route_question_id;
  if (config_.model_route_rule.has_value()) {
    const ModelRouteRule& rule = *config_.model_route_rule;
    const bool locked_skip =
        rule.skip_when_user_locked && !request.user_locked_model.empty();
    if (!locked_skip && ValidateModelRouteRule(rule).ok()) {
      route_question_id = EffectiveModelRouteId(rule);
      if (rule.mode == ModelRouteMode::kScore) {
        decision_req.questions.emplace(
            route_question_id,
            DecisionQuestion::Score(rule.instructions, rule.score_levels));
      } else {
        decision_req.questions.emplace(
            route_question_id,
            DecisionQuestion::Choice(rule.instructions, rule.choice_options));
      }
      route_question_added = true;
    }
  }

  std::vector<PreparedWarmupRule> prepared_warmups;
  prepared_warmups.reserve(config_.warmup_rules.size());
  std::unordered_set<std::string> rules_with_dependents;
  for (std::size_t i = 0; i < config_.warmup_rules.size(); ++i) {
    const ToolWarmupRule& rule = config_.warmup_rules[i];
    if (!rule.depends_on.empty()) {
      if (ValidateWarmupRule(rule, i).ok()) {
        rules_with_dependents.insert(rule.depends_on);
      }
      continue;
    }
    if (decision_req.questions.size() >= kMaxDecisionQuestions) break;
    if (!ValidateWarmupRule(rule, i).ok()) continue;

    const std::string qid = EffectiveWarmupRuleId(rule, i);
    if (decision_req.questions.contains(qid)) continue;

    auto candidates = CollectRuleCandidates(rule, request.state);
    bool is_noul = false;
    auto question = BuildWarmupQuestion(rule, candidates, &is_noul);
    if (!question.has_value()) continue;

    decision_req.questions.emplace(qid, std::move(*question));
    prepared_warmups.push_back(PreparedWarmupRule{
        .rule_index = i,
        .question_id = qid,
        .is_noul = is_noul,
        .candidates = std::move(candidates),
    });
  }

  const bool has_questions = !decision_req.questions.empty();
  const bool valid_input = HasValidDecisionInput(request.decision_input);
  const bool should_eval =
      config_.decision_backend != nullptr && has_questions && valid_input;
  const bool has_attachment_resolver =
      static_cast<bool>(request.attachment_resolver);

  if (has_questions && !valid_input) {
    result.decision_result.degraded = true;
    result.decision_result.fallback_reason =
        DecisionFallbackReason::kInvalidRequest;
    result.decision_result.status =
        absl::InvalidArgumentError("pre-turn decision_input is empty");
  } else if (has_questions && !config_.decision_backend) {
    result.decision_result.degraded = true;
    result.decision_result.fallback_reason =
        DecisionFallbackReason::kTransportError;
    result.decision_result.status =
        absl::UnavailableError("pre-turn decision backend not configured");
  }

  // ── Phase 1: Concurrent Turn-Start Fan-Out ────────────────────────────────
  auto eval_task = [backend = config_.decision_backend,
                    req = std::move(decision_req)](
                       CancelToken task_cancel) mutable
      -> asio::awaitable<DecisionResult> {
    try {
      co_return co_await backend->Evaluate(std::move(req), task_cancel);
    } catch (const std::exception& e) {
      DecisionResult degraded;
      degraded.degraded = true;
      degraded.fallback_reason = DecisionFallbackReason::kTransportError;
      degraded.status = absl::InternalError(
          absl::StrCat("decision backend threw exception: ", e.what()));
      co_return degraded;
    } catch (...) {
      DecisionResult degraded;
      degraded.degraded = true;
      degraded.fallback_reason = DecisionFallbackReason::kTransportError;
      degraded.status =
          absl::InternalError("decision backend threw unknown exception");
      co_return degraded;
    }
  };

  auto attach_task = [resolver = request.attachment_resolver](
                         CancelToken task_cancel)
      -> asio::awaitable<absl::StatusOr<AttachmentResolveResult>> {
    try {
      co_return co_await resolver(task_cancel);
    } catch (const std::exception& e) {
      co_return absl::InternalError(
          absl::StrCat("attachment resolver threw exception: ", e.what()));
    } catch (...) {
      co_return absl::InternalError(
          "attachment resolver threw unknown exception");
    }
  };

  if (should_eval && has_attachment_resolver) {
    result.decision_invoked = true;
    try {
      auto [dec_res, att_res] = co_await runtime::GatherTuple(
          cancel, std::move(eval_task), std::move(attach_task));
      result.decision_result = std::move(dec_res);
      result.attachment_result = std::move(att_res);
    } catch (const std::exception& e) {
      result.decision_result.degraded = true;
      result.decision_result.fallback_reason =
          DecisionFallbackReason::kCancelled;
      result.decision_result.status = absl::CancelledError(e.what());
      result.attachment_result = absl::CancelledError(e.what());
    } catch (...) {
      result.decision_result.degraded = true;
      result.decision_result.fallback_reason =
          DecisionFallbackReason::kCancelled;
      result.decision_result.status =
          absl::CancelledError("turn-start fan-out aborted");
      result.attachment_result =
          absl::CancelledError("turn-start fan-out aborted");
    }
  } else if (should_eval) {
    result.decision_invoked = true;
    result.decision_result = co_await eval_task(cancel);
  } else if (has_attachment_resolver) {
    result.attachment_result = co_await attach_task(cancel);
  }

  if (result.attachment_result.has_value() && result.attachment_result->ok() &&
      (*result.attachment_result)->has_image) {
    result.has_image = true;
  }

  // ── Phase 2: ModelRouteRule + ModelCatalog Arbitration ────────────────────
  if (route_question_added && result.decision_invoked &&
      !result.decision_result.degraded) {
    result.turn_model_override = EvaluateModelRouteRule(
        *config_.model_route_rule, route_question_id, result.decision_result,
        &result.route_applied);
  }

  result.model_resolution = ResolveEffectiveModel(
      catalog, request.user_locked_model, result.turn_model_override,
      request.default_model, result.has_image);

  // ── Phase 3: ToolWarmupRule Selection, Concurrent Execution & Injection ───
  if (cancel.IsCancelled() || !result.decision_invoked ||
      result.decision_result.degraded || prepared_warmups.empty()) {
    finalize_elapsed();
    co_return result;
  }

  std::vector<SelectedWarmup> selected;
  std::map<std::string, UniqueUpstreamHit> unique_hits;
  for (const auto& prepared : prepared_warmups) {
    SelectWarmupsForRule(config_.warmup_rules[prepared.rule_index], prepared,
                         result.decision_result, &selected, &unique_hits,
                         &result.ambiguous_resolutions);
  }

  for (const auto& [qid, hit] : unique_hits) {
    result.resolved_choices.emplace(qid, hit.candidate.key);
  }
  if (!result.ambiguous_resolutions.empty()) {
    result.ambiguous_context_prompt = result.FormatAmbiguousContextPrompt();
  }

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

  std::vector<PendingWarmup> pending;
  pending.reserve(selected.size());

  // Phase 3a: Primary (independent / upstream) warmups.
  for (const auto& sel : selected) {
    const ToolWarmupRule& rule = config_.warmup_rules[sel.rule_index];
    const bool has_children = !rule.cascade_tools.empty() ||
                              rules_with_dependents.contains(sel.rule_id);
    // Pure upstream selector rules (no tool of their own, only driving
    // cascade_tools / depends_on) do not emit a self-execution record.
    if (sel.candidate.tool_name.empty() && !rule.tool && has_children) {
      continue;
    }
    pending.push_back(PendingWarmup{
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

  // Phase 3b: Inline `cascade_tools` for uniquely-hit upstream rules.
  for (const auto& prepared : prepared_warmups) {
    auto hit_it = unique_hits.find(prepared.question_id);
    if (hit_it == unique_hits.end()) continue;
    const auto& hit = hit_it->second;
    const ToolWarmupRule& upstream_rule =
        config_.warmup_rules[prepared.rule_index];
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
      pending.push_back(std::move(pw));
    }
  }

  // Phase 3c: Downstream `depends_on` rules for uniquely-hit upstream rules.
  for (std::size_t i = 0; i < config_.warmup_rules.size(); ++i) {
    const ToolWarmupRule& dep_rule = config_.warmup_rules[i];
    if (dep_rule.depends_on.empty()) continue;
    if (!ValidateWarmupRule(dep_rule, i).ok()) continue;

    auto hit_it = unique_hits.find(dep_rule.depends_on);
    if (hit_it == unique_hits.end()) continue;
    const auto& hit = hit_it->second;

    const std::string dep_qid = EffectiveWarmupRuleId(dep_rule, i);
    const std::string fallback_tool =
        !dep_rule.tool_name.empty()
            ? dep_rule.tool_name
            : (dep_rule.tool ? dep_rule.tool->Schema().name : std::string());

    if (dep_rule.static_candidates.empty()) {
      auto built_args = BuildDependentArgs(
          dep_rule.args_template_json, dep_rule.args_from_upstream_key_param,
          dep_rule.args_builder, dep_rule.depends_on, hit.candidate);
      PendingWarmup pw;
      pw.rule_id = dep_qid;
      pw.upstream_rule_id = dep_rule.depends_on;
      pw.candidate_key = hit.candidate.key;
      pw.tool_name = fallback_tool;
      if (built_args.ok()) {
        pw.args_json = std::move(*built_args);
      } else {
        pw.args_json = dep_rule.args_template_json;
        pw.pre_args_error = built_args.status();
      }
      pw.confidence = hit.confidence;
      pw.probability = hit.probability;
      pw.direct_tool = dep_rule.tool;
      pw.result_validator = dep_rule.result_validator;
      pending.push_back(std::move(pw));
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
        PendingWarmup pw;
        pw.rule_id = dep_qid;
        pw.upstream_rule_id = dep_rule.depends_on;
        pw.candidate_key = c.key.empty() ? hit.candidate.key : c.key;
        pw.tool_name = eff_tool;
        if (built_args.ok()) {
          pw.args_json = std::move(*built_args);
        } else {
          pw.args_json = !c.args_json.empty() ? c.args_json
                                              : dep_rule.args_template_json;
          pw.pre_args_error = built_args.status();
        }
        pw.confidence = hit.confidence;
        pw.probability = hit.probability;
        pw.direct_tool = dep_rule.tool;
        pw.result_validator = dep_rule.result_validator;
        pending.push_back(std::move(pw));
      }
    }
  }

  if (pending.empty()) {
    finalize_elapsed();
    co_return result;
  }

  const bool injection_unsupported =
      request.conversation != nullptr &&
      !request.conversation->SupportsSyntheticToolExchange();

  struct RunnableWarmup {
    std::size_t record_index = 0;
    std::shared_ptr<Tool> tool;
    std::function<bool(std::string_view)> result_validator;
  };

  result.warmups.reserve(pending.size());
  std::vector<RunnableWarmup> runnable;
  runnable.reserve(pending.size());
  std::set<std::pair<std::string, std::string>> seen_exec_keys;

  for (std::size_t i = 0; i < pending.size(); ++i) {
    auto& pw = pending[i];

    WarmupExecutionRecord rec;
    rec.rule_id = pw.rule_id;
    rec.upstream_rule_id = pw.upstream_rule_id;
    rec.candidate_key = pw.candidate_key;
    rec.tool_name = pw.tool_name;
    rec.confidence = pw.confidence;
    rec.probability = pw.probability;

    if (!pw.pre_args_error.ok()) {
      rec.args_json = std::move(pw.args_json);
      rec.outcome = WarmupStatus::kSkippedInvalidArgs;
      rec.status = std::move(pw.pre_args_error);
      result.warmups.push_back(std::move(rec));
      continue;
    }

    // Build / validate args_json (must be a valid JSON object string).
    std::string args_str = std::move(pw.args_json);
    if (args_str.empty()) {
      if (pw.args_builder) {
        try {
          args_str = pw.args_builder(pw.candidate_for_builder);
        } catch (const std::exception& e) {
          rec.outcome = WarmupStatus::kSkippedInvalidArgs;
          rec.status = absl::InvalidArgumentError(
              absl::StrCat("args_builder threw: ", e.what()));
          result.warmups.push_back(std::move(rec));
          continue;
        } catch (...) {
          rec.outcome = WarmupStatus::kSkippedInvalidArgs;
          rec.status =
              absl::InvalidArgumentError("args_builder threw unknown exception");
          result.warmups.push_back(std::move(rec));
          continue;
        }
      } else {
        args_str = "{}";
      }
    }
    const json parsed_args = json::parse(args_str, nullptr, false);
    if (parsed_args.is_discarded() || !parsed_args.is_object()) {
      rec.args_json = std::move(args_str);
      rec.outcome = WarmupStatus::kSkippedInvalidArgs;
      rec.status = absl::InvalidArgumentError(
          "warmup args_json must be a valid JSON object string");
      result.warmups.push_back(std::move(rec));
      continue;
    }
    const std::string canonical_args = DumpJsonLenient(parsed_args);
    rec.args_json = std::move(args_str);

    if (auto name_status = ValidatePrintableToken(rec.tool_name, "tool_name");
        !name_status.ok()) {
      rec.outcome = WarmupStatus::kSkippedInvalidArgs;
      rec.status = std::move(name_status);
      result.warmups.push_back(std::move(rec));
      continue;
    }

    if (injection_unsupported) {
      rec.outcome = WarmupStatus::kSkippedInjectionUnsupported;
      rec.status = absl::UnimplementedError(
          "target conversation does not support synthetic tool exchange");
      result.warmups.push_back(std::move(rec));
      continue;
    }

    if (config_.is_read_only_tool) {
      bool allowed = false;
      std::string err_msg;
      try {
        allowed = config_.is_read_only_tool(rec.tool_name);
      } catch (const std::exception& e) {
        allowed = false;
        err_msg = absl::StrCat("is_read_only_tool predicate threw: ", e.what());
      } catch (...) {
        allowed = false;
        err_msg = "is_read_only_tool predicate threw unknown exception";
      }
      if (!allowed) {
        rec.outcome = WarmupStatus::kSkippedNotReadOnly;
        rec.status = absl::PermissionDeniedError(
            err_msg.empty()
                ? absl::StrCat("tool '", rec.tool_name,
                               "' is not authorized read-only")
                : err_msg);
        result.warmups.push_back(std::move(rec));
        continue;
      }
    }

    std::shared_ptr<Tool> tool =
        ResolveTool(pw.direct_tool, request, rec.tool_name);
    if (!tool) {
      rec.outcome = WarmupStatus::kSkippedToolNotFound;
      rec.status = absl::NotFoundError(
          absl::StrCat("warmup tool '", rec.tool_name, "' not found"));
      result.warmups.push_back(std::move(rec));
      continue;
    }

    if (!seen_exec_keys.emplace(rec.tool_name, canonical_args).second) {
      rec.outcome = WarmupStatus::kSkippedDuplicate;
      rec.status = absl::AlreadyExistsError("duplicate warmup tool invocation");
      result.warmups.push_back(std::move(rec));
      continue;
    }

    rec.call_id = NextCallId(request.turn_id, i);
    const std::size_t rec_idx = result.warmups.size();
    result.warmups.push_back(std::move(rec));
    runnable.push_back(RunnableWarmup{
        .record_index = rec_idx,
        .tool = std::move(tool),
        .result_validator = std::move(pw.result_validator),
    });
  }

  if (runnable.empty()) {
    finalize_elapsed();
    co_return result;
  }

  // Dispatch all runnable read-only warmup tools concurrently via FanOutGather.
  std::vector<runtime::FanOutTask<std::string>> tasks;
  tasks.reserve(runnable.size());
  for (const auto& item : runnable) {
    const auto& rec = result.warmups[item.record_index];
    tasks.push_back(
        [tool = item.tool, args_json = rec.args_json, call_id = rec.call_id](
            CancelToken task_cancel) -> asio::awaitable<absl::StatusOr<std::string>> {
          try {
            std::string output =
                co_await tool->Invoke(args_json, call_id, task_cancel);
            if (task_cancel.IsCancelled()) {
              co_return absl::CancelledError("warmup tool cancelled");
            }
            co_return output;
          } catch (const std::exception& e) {
            if (task_cancel.IsCancelled()) {
              co_return absl::CancelledError("warmup tool cancelled");
            }
            co_return absl::InternalError(e.what());
          } catch (...) {
            if (task_cancel.IsCancelled()) {
              co_return absl::CancelledError("warmup tool cancelled");
            }
            co_return absl::InternalError(
                "unknown exception in warmup tool execution");
          }
        });
  }

  runtime::FanOutOptions fan_opts;
  fan_opts.max_concurrency = config_.warmup_max_concurrency;
  fan_opts.timeout = config_.warmup_timeout;
  fan_opts.fail_fast = false;  // Strict Fail-Open across sibling warmups.

  auto outcomes =
      co_await runtime::FanOutGather<std::string>(std::move(tasks), fan_opts,
                                                  cancel);

  const std::string_view event_node_id =
      config_.event_node_id.empty() ? std::string_view("pre_turn_accelerator")
                                    : std::string_view(config_.event_node_id);

  // Inject successful warmup exchanges in deterministic order and fire hooks.
  for (std::size_t i = 0; i < runnable.size(); ++i) {
    auto& rec = result.warmups[runnable[i].record_index];
    const auto& validator = runnable[i].result_validator;
    auto& outcome = outcomes[i];

    if (!outcome.ok()) {
      rec.status = outcome.status();
      if (absl::IsDeadlineExceeded(outcome.status())) {
        rec.outcome = WarmupStatus::kExecutionTimedOut;
      } else if (absl::IsCancelled(outcome.status())) {
        rec.outcome = WarmupStatus::kExecutionCancelled;
      } else {
        rec.outcome = WarmupStatus::kExecutionFailed;
      }
      continue;
    }

    if (cancel.IsCancelled()) {
      rec.outcome = WarmupStatus::kExecutionCancelled;
      rec.status = absl::CancelledError("turn cancelled before warmup injection");
      continue;
    }

    rec.result_json = std::move(*outcome);

    if (validator) {
      bool accepted = false;
      try {
        accepted = validator(rec.result_json);
      } catch (...) {
        accepted = false;
      }
      if (!accepted) {
        rec.outcome = WarmupStatus::kRejectedByValidator;
        rec.status =
            absl::FailedPreconditionError("warmup result rejected by validator");
        continue;
      }
    }

    if (request.conversation) {
      absl::Status inject_status =
          request.conversation->InjectSyntheticToolExchange(
              rec.call_id, rec.tool_name, rec.args_json, rec.result_json);
      if (!inject_status.ok()) {
        rec.outcome = WarmupStatus::kInjectionFailed;
        rec.status = std::move(inject_status);
        rec.injected = false;
        continue;
      }
      rec.outcome = WarmupStatus::kExecutedAndInjected;
      rec.status = absl::OkStatus();
      rec.injected = true;
      ++result.injected_warmup_count;
    } else {
      rec.outcome = WarmupStatus::kExecutedWithoutConversation;
      rec.status = absl::OkStatus();
      rec.injected = false;
    }

    if (request.event_emitter != nullptr) {
      try {
        request.event_emitter->EmitToolCall(event_node_id, rec.tool_name,
                                            rec.args_json, rec.call_id);
        request.event_emitter->EmitToolReturn(event_node_id, rec.tool_name,
                                              rec.result_json, rec.call_id);
      } catch (...) {
        // Fail-Open: observer errors never abort the turn.
      }
    }

    if (request.tool_hooks.on_tool_call) {
      try {
        request.tool_hooks.on_tool_call(WarmupToolCallEvent{
            .rule_id = rec.rule_id,
            .candidate_key = rec.candidate_key,
            .call_id = rec.call_id,
            .tool_name = rec.tool_name,
            .args_json = rec.args_json,
        });
      } catch (...) {
      }
    }

    if (request.tool_hooks.on_tool_return) {
      try {
        request.tool_hooks.on_tool_return(WarmupToolReturnEvent{
            .rule_id = rec.rule_id,
            .candidate_key = rec.candidate_key,
            .call_id = rec.call_id,
            .tool_name = rec.tool_name,
            .args_json = rec.args_json,
            .result_json = rec.result_json,
            .injected = rec.injected,
        });
      } catch (...) {
      }
    }
  }

  finalize_elapsed();
  co_return result;
}

}  // namespace agentflow::accelerator
