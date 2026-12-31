// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/warmup_candidates.cc
#include "agentflow/accelerator/warmup_candidates.h"

#include <algorithm>
#include <exception>
#include <iterator>
#include <map>
#include <unordered_set>
#include <utility>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/str_split.h"
#include <nlohmann/json.hpp>

#include "agentflow/accelerator/model_route_evaluator.h"
#include "agentflow/core/json_text.h"

namespace agentflow::accelerator {
namespace {

using json = nlohmann::json;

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

}  // namespace

std::vector<WarmupCandidate> CollectRuleCandidates(
    const ToolWarmupRule& rule, const State* state,
    const std::vector<WarmupCandidate>* async_recalled) {
  std::vector<WarmupCandidate> raw;
  raw.insert(raw.end(), rule.static_candidates.begin(),
             rule.static_candidates.end());
  if (async_recalled != nullptr && !async_recalled->empty()) {
    raw.insert(raw.end(), async_recalled->begin(), async_recalled->end());
  }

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
  const std::size_t cap = uses_none_sentinel ? (kMaxPreTurnClosedSetItems - 1)
                                             : kMaxPreTurnClosedSetItems;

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
  if (options.size() < kMinPreTurnClosedSetItems ||
      options.size() > kMaxPreTurnClosedSetItems) {
    return std::nullopt;
  }
  *is_noul_out = false;
  return DecisionQuestion::Choice(rule.instructions, std::move(options));
}

PreparedWarmupBatch PrepareWarmupRules(
    const std::vector<ToolWarmupRule>& warmup_rules, const State* state,
    DecisionRequest* decision_req,
    const std::unordered_map<std::size_t, std::vector<WarmupCandidate>>*
        recalled_by_rule) {
  PreparedWarmupBatch batch;
  batch.prepared_rules.reserve(warmup_rules.size());
  for (std::size_t i = 0; i < warmup_rules.size(); ++i) {
    const ToolWarmupRule& rule = warmup_rules[i];
    if (!rule.depends_on.empty()) {
      if (ValidateWarmupRule(rule, i).ok()) {
        batch.rules_with_dependents.insert(rule.depends_on);
      }
      continue;
    }
    if (decision_req->questions.size() >= kMaxPreTurnDecisionQuestions) break;
    if (!ValidateWarmupRule(rule, i).ok()) continue;

    const std::string qid = EffectiveWarmupRuleId(rule, i);
    if (decision_req->questions.contains(qid)) continue;

    const std::vector<WarmupCandidate>* recalled = nullptr;
    if (recalled_by_rule != nullptr) {
      if (auto it = recalled_by_rule->find(i); it != recalled_by_rule->end()) {
        recalled = &it->second;
      }
    }

    auto candidates = CollectRuleCandidates(rule, state, recalled);
    bool is_noul = false;
    auto question = BuildWarmupQuestion(rule, candidates, &is_noul);
    if (!question.has_value()) continue;

    decision_req->questions.emplace(qid, std::move(*question));
    batch.prepared_rules.push_back(PreparedWarmupRule{
        .rule_index = i,
        .question_id = qid,
        .is_noul = is_noul,
        .candidates = std::move(candidates),
    });
  }
  return batch;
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

std::shared_ptr<Tool> ResolveWarmupTool(
    const std::shared_ptr<Tool>& direct_tool,
    const std::vector<std::shared_ptr<Tool>>& extra_tools,
    const std::shared_ptr<ToolRegistry>& tool_registry,
    std::string_view tool_name) {
  if (direct_tool &&
      (tool_name.empty() || direct_tool->Schema().name == tool_name)) {
    return direct_tool;
  }
  for (const auto& extra : extra_tools) {
    if (extra && extra->Schema().name == tool_name) {
      return extra;
    }
  }
  if (tool_registry) {
    return tool_registry->Find(tool_name);
  }
  return nullptr;
}

bool ValidateWarmupReadOnlyPolicy(
    const std::function<bool(std::string_view)>& is_read_only_tool,
    std::string_view tool_name, absl::Status* out_status) {
  if (!is_read_only_tool) return true;
  bool allowed = false;
  std::string err_msg;
  try {
    allowed = is_read_only_tool(tool_name);
  } catch (const std::exception& e) {
    allowed = false;
    err_msg = absl::StrCat("is_read_only_tool predicate threw: ", e.what());
  } catch (...) {
    allowed = false;
    err_msg = "is_read_only_tool predicate threw unknown exception";
  }
  if (!allowed) {
    *out_status = absl::PermissionDeniedError(
        err_msg.empty()
            ? absl::StrCat("tool '", tool_name, "' is not authorized read-only")
            : err_msg);
    return false;
  }
  return true;
}

}  // namespace agentflow::accelerator
