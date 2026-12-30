// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/accelerator/warmup_planner_test.cc
#include "agentflow/accelerator/warmup_planner.h"

#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "agentflow/accelerator/model_route_evaluator.h"
#include "agentflow/accelerator/warmup_candidates.h"

namespace agentflow::accelerator {
namespace {

using json = nlohmann::json;

TEST(ModelRouteEvaluatorTest, ValidatePreTurnRuleSetRejectsBadDependencies) {
  ToolWarmupRule upstream;
  upstream.id = "pick_target";
  upstream.instructions = "Pick target";

  ToolWarmupRule self_dep;
  self_dep.id = "loop";
  self_dep.depends_on = "loop";
  EXPECT_FALSE(ValidatePreTurnRuleSet(std::nullopt, {self_dep}).ok());

  ToolWarmupRule unknown_dep;
  unknown_dep.id = "child";
  unknown_dep.depends_on = "missing";
  EXPECT_FALSE(ValidatePreTurnRuleSet(std::nullopt, {unknown_dep}).ok());

  ToolWarmupRule child;
  child.id = "child";
  child.depends_on = "pick_target";

  ToolWarmupRule grandchild;
  grandchild.id = "grandchild";
  grandchild.depends_on = "child";
  EXPECT_FALSE(
      ValidatePreTurnRuleSet(std::nullopt, {upstream, child, grandchild}).ok());

  EXPECT_TRUE(ValidatePreTurnRuleSet(std::nullopt, {upstream, child}).ok());
}

TEST(ModelRouteEvaluatorTest, EvaluateScoreBandsAndChoiceProbabilityGate) {
  ModelRouteRule score_rule;
  score_rule.id = "route";
  score_rule.mode = ModelRouteMode::kScore;
  score_rule.instructions = "Rate complexity";
  score_rule.min_confidence = 0.7;
  score_rule.score_levels = {"low", "mid", "high"};
  score_rule.score_bands = {
      {.min_score = 0.0, .model = "fast-model"},
      {.min_score = 1.5, .model = "pro-model"},
  };

  DecisionResult dec;
  dec.answers.emplace(
      "route",
      DecisionAnswer{.payload = ScoreAnswer{.score = 1.8, .confidence = 0.9}});
  bool applied = false;
  EXPECT_EQ(EvaluateModelRouteRule(score_rule, "route", dec, &applied),
            "pro-model");
  EXPECT_TRUE(applied);

  // NaN score is ignored.
  dec.answers["route"] = DecisionAnswer{
      .payload = ScoreAnswer{
          .score = std::numeric_limits<double>::quiet_NaN(), .confidence = 0.9}};
  EXPECT_EQ(EvaluateModelRouteRule(score_rule, "route", dec, &applied), "");
  EXPECT_FALSE(applied);

  // Choice mode respects min_probability.
  ModelRouteRule choice_rule;
  choice_rule.id = "route_c";
  choice_rule.mode = ModelRouteMode::kChoice;
  choice_rule.instructions = "Choose tier";
  choice_rule.min_confidence = 0.7;
  choice_rule.min_probability = 0.8;
  choice_rule.choice_options = {{"fast", "simple"}, {"deep", "complex"}};
  choice_rule.choice_to_model = {{"deep", "pro-model"}};

  DecisionResult cdec;
  cdec.answers.emplace(
      "route_c",
      DecisionAnswer{.payload = ChoiceAnswer{
                         .choice = "deep",
                         .confidence = 0.9,
                         .probabilities = {{"deep", 0.75}, {"fast", 0.25}}}});
  EXPECT_EQ(EvaluateModelRouteRule(choice_rule, "route_c", cdec, &applied), "");
  EXPECT_FALSE(applied);
}

TEST(WarmupCandidatesTest, RenderJsonArgsTemplateAndDependentArgsPriority) {
  auto rendered = RenderJsonArgsTemplate(
      R"({"id":"{{warmup.pick.choice}}","nested":{"ref":"{{upstream.choice}}"},"list":["{{upstream.choice}}"]})",
      "pick", "item-42");
  ASSERT_TRUE(rendered.ok()) << rendered.status();
  const json parsed = json::parse(*rendered);
  EXPECT_EQ(parsed["id"], "item-42");
  EXPECT_EQ(parsed["nested"]["ref"], "item-42");
  EXPECT_EQ(parsed["list"][0], "item-42");

  EXPECT_FALSE(RenderJsonArgsTemplate("not-json", "pick", "item-42").ok());
  EXPECT_FALSE(RenderJsonArgsTemplate("[1,2,3]", "pick", "item-42").ok());

  WarmupCandidate upstream{.key = "k9", .description = "item 9"};
  auto from_param = BuildDependentArgs("", "target_id", nullptr, "pick", upstream);
  ASSERT_TRUE(from_param.ok());
  EXPECT_EQ(json::parse(*from_param)["target_id"], "k9");

  auto throwing_builder = [](const WarmupCandidate&) -> std::string {
    throw std::runtime_error("boom");
  };
  EXPECT_FALSE(
      BuildDependentArgs("", "", throwing_builder, "pick", upstream).ok());
}

TEST(WarmupPlannerTest, SelectWarmupsMarginBlockedAndCascadePlanning) {
  ToolWarmupRule upstream;
  upstream.id = "select_doc";
  upstream.instructions = "Pick document";
  upstream.min_confidence = 0.7;
  upstream.min_probability = 0.6;
  upstream.min_margin = 0.25;
  upstream.ambiguous_min_probability = 0.0;
  upstream.ambiguous_prompt_hint = "Clarify which document.";
  upstream.cascade_tools.push_back(CascadeToolSpec{
      .tool_name = "read_meta",
      .args_template_json = R"({"doc":"{{warmup.select_doc.choice}}"})",
  });

  PreparedWarmupRule prepared;
  prepared.rule_index = 0;
  prepared.question_id = "select_doc";
  prepared.is_noul = false;
  prepared.candidates = {
      {.key = "doc_a", .description = "Doc A"},
      {.key = "doc_b", .description = "Doc B"},
  };

  // Margin blocked (0.62 - 0.50 = 0.12 < 0.25) -> AmbiguousResolution emitted.
  {
    DecisionResult dec;
    dec.answers.emplace(
        "select_doc",
        DecisionAnswer{.payload = ChoiceAnswer{
                           .choice = "doc_a",
                           .confidence = 0.9,
                           .probabilities = {{"doc_a", 0.62}, {"doc_b", 0.50}}}});
    std::vector<SelectedWarmup> selected;
    std::map<std::string, UniqueUpstreamHit> unique_hits;
    std::vector<AmbiguousResolution> ambiguous;
    SelectWarmupsForRule(upstream, prepared, dec, &selected, &unique_hits,
                         &ambiguous);
    EXPECT_TRUE(selected.empty());
    EXPECT_TRUE(unique_hits.empty());
    ASSERT_EQ(ambiguous.size(), 1u);
    EXPECT_EQ(ambiguous[0].rule_id, "select_doc");
    EXPECT_EQ(ambiguous[0].candidates.size(), 2u);
    EXPECT_FALSE(FormatAmbiguousResolutionsPrompt(ambiguous).empty());
  }

  // Unique Direct Hit -> pure upstream selector skipped, cascade_tools expanded.
  {
    DecisionResult dec;
    dec.answers.emplace(
        "select_doc",
        DecisionAnswer{.payload = ChoiceAnswer{
                           .choice = "doc_a",
                           .confidence = 0.95,
                           .probabilities = {{"doc_a", 0.90}, {"doc_b", 0.10}}}});
    std::vector<SelectedWarmup> selected;
    std::map<std::string, UniqueUpstreamHit> unique_hits;
    std::vector<AmbiguousResolution> ambiguous;
    SelectWarmupsForRule(upstream, prepared, dec, &selected, &unique_hits,
                         &ambiguous);
    EXPECT_TRUE(ambiguous.empty());
    ASSERT_EQ(selected.size(), 1u);
    ASSERT_EQ(unique_hits.size(), 1u);

    std::vector<ToolWarmupRule> rules = {upstream};
    std::vector<PreparedWarmupRule> prepared_list = {prepared};
    std::unordered_set<std::string> with_deps;
    auto pending = PlanPendingWarmups(rules, prepared_list, with_deps, selected,
                                      unique_hits);
    ASSERT_EQ(pending.size(), 1u);
    EXPECT_EQ(pending[0].rule_id, "select_doc:read_meta");
    EXPECT_EQ(pending[0].upstream_rule_id, "select_doc");
    EXPECT_EQ(pending[0].tool_name, "read_meta");
    EXPECT_EQ(json::parse(pending[0].args_json)["doc"], "doc_a");
  }
}

}  // namespace
}  // namespace agentflow::accelerator
