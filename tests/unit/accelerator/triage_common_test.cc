// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/accelerator/triage_common_test.cc
#include "agentflow/accelerator/triage_common.h"

#include <chrono>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>

#include "absl/status/status.h"
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/use_future.hpp>
#include <gtest/gtest.h>

#include "agentflow/core/cancel.h"
#include "agentflow/inference/decision_backend.h"

namespace agentflow::accelerator {
namespace {

using namespace std::chrono_literals;

class ScriptedDecisionBackend final : public IDecisionBackend {
 public:
  enum class Mode { kReturnResult, kThrowStd, kThrowUnknown };

  explicit ScriptedDecisionBackend(Mode mode, DecisionResult result = {})
      : mode_(mode), result_(std::move(result)) {}

  asio::awaitable<DecisionResult> Evaluate(DecisionRequest /*req*/,
                                           const CancelToken& /*cancel*/) override {
    ++call_count;
    if (mode_ == Mode::kThrowStd) {
      throw std::runtime_error("simulated backend failure");
    }
    if (mode_ == Mode::kThrowUnknown) {
      throw 42;
    }
    co_return result_;
  }

  std::string_view Describe() const override { return "scripted"; }

  int call_count = 0;

 private:
  Mode mode_;
  DecisionResult result_;
};

TEST(DecisionValidationTest, IsValidUnitProbabilityBoundaries) {
  EXPECT_TRUE(IsValidUnitProbability(0.0));
  EXPECT_TRUE(IsValidUnitProbability(0.5));
  EXPECT_TRUE(IsValidUnitProbability(1.0));
  EXPECT_FALSE(IsValidUnitProbability(-0.001));
  EXPECT_FALSE(IsValidUnitProbability(1.001));
  EXPECT_FALSE(IsValidUnitProbability(std::numeric_limits<double>::quiet_NaN()));
  EXPECT_FALSE(IsValidUnitProbability(std::numeric_limits<double>::infinity()));
  EXPECT_FALSE(IsValidUnitProbability(-std::numeric_limits<double>::infinity()));
}

TEST(DecisionValidationTest, ValidateDecisionInputPartCoversAllKinds) {
  EXPECT_TRUE(ValidateDecisionInputPart(DecisionInputPart::Text("hello")).ok());
  EXPECT_FALSE(
      ValidateDecisionInputPart(DecisionInputPart::Text(""), "custom").ok());

  EXPECT_TRUE(
      ValidateDecisionInputPart(
          DecisionInputPart::ImageBase64("image/png", "YWJj"))
          .ok());
  EXPECT_FALSE(
      ValidateDecisionInputPart(DecisionInputPart::ImageBase64("", "YWJj"))
          .ok());
  EXPECT_FALSE(
      ValidateDecisionInputPart(DecisionInputPart::ImageBase64("image/png", ""))
          .ok());

  EXPECT_TRUE(
      ValidateDecisionInputPart(
          DecisionInputPart::FileUri("application/pdf", "https://example/a.pdf"))
          .ok());
  EXPECT_FALSE(
      ValidateDecisionInputPart(DecisionInputPart::FileUri("application/pdf", ""))
          .ok());
}

TEST(TriageCommonTest, ValidateChoiceTriageRuleRejectsInvalidFields) {
  ChoiceTriageRuleSpec valid{
      .operator_name = "test triage",
      .question_id = "q1",
      .instructions = "classify",
      .min_confidence = 0.7,
      .min_probability = 0.5,
      .timeout_override = 100ms,
  };
  EXPECT_TRUE(ValidateChoiceTriageRule(valid, {"opt_a", "opt_b"}).ok());

  auto bad = valid;
  bad.question_id = "";
  EXPECT_FALSE(ValidateChoiceTriageRule(bad, {"opt_a", "opt_b"}).ok());

  bad = valid;
  bad.instructions = "";
  EXPECT_FALSE(ValidateChoiceTriageRule(bad, {"opt_a", "opt_b"}).ok());

  EXPECT_FALSE(ValidateChoiceTriageRule(valid, {"opt_a", ""}).ok());

  bad = valid;
  bad.min_confidence = 1.5;
  EXPECT_FALSE(ValidateChoiceTriageRule(bad, {"opt_a", "opt_b"}).ok());

  bad = valid;
  bad.min_probability = -0.1;
  EXPECT_FALSE(ValidateChoiceTriageRule(bad, {"opt_a", "opt_b"}).ok());

  bad = valid;
  bad.timeout_override = 0ms;
  EXPECT_FALSE(ValidateChoiceTriageRule(bad, {"opt_a", "opt_b"}).ok());
}

TEST(TriageCommonTest, InterpretChoiceDecisionHandlesDegradedAndThresholds) {
  // Degraded with kNone normalizes to kTransportError.
  DecisionResult degraded;
  degraded.degraded = true;
  degraded.fallback_reason = DecisionFallbackReason::kNone;
  auto out = InterpretChoiceDecision(degraded, "q1", 0.7, 0.0);
  EXPECT_TRUE(out.degraded);
  EXPECT_EQ(out.fallback_reason, ChoiceTriageFallbackReason::kTransportError);

  // Degraded with kTimeout maps directly.
  degraded.fallback_reason = DecisionFallbackReason::kTimeout;
  out = InterpretChoiceDecision(degraded, "q1", 0.7, 0.0);
  EXPECT_TRUE(out.degraded);
  EXPECT_EQ(out.fallback_reason, ChoiceTriageFallbackReason::kTimeout);

  // Wrong answer kind -> kMissingAnswer.
  DecisionResult wrong_kind;
  wrong_kind.answers.emplace(
      "q1", DecisionAnswer{.payload = NoulAnswer{.probability = 0.9,
                                                 .confidence = 0.9}});
  out = InterpretChoiceDecision(wrong_kind, "q1", 0.7, 0.0);
  EXPECT_TRUE(out.degraded);
  EXPECT_EQ(out.fallback_reason, ChoiceTriageFallbackReason::kMissingAnswer);

  // Low confidence -> kLowConfidence while preserving observed metrics.
  DecisionResult low_conf;
  low_conf.answers.emplace(
      "q1",
      DecisionAnswer{.payload = ChoiceAnswer{
                         .choice = "a",
                         .confidence = 0.55,
                         .probabilities = {{"a", 0.85}, {"b", 0.15}}}});
  out = InterpretChoiceDecision(low_conf, "q1", 0.7, 0.5);
  EXPECT_TRUE(out.degraded);
  EXPECT_EQ(out.fallback_reason, ChoiceTriageFallbackReason::kLowConfidence);
  EXPECT_DOUBLE_EQ(out.confidence, 0.55);
  EXPECT_DOUBLE_EQ(out.probability, 0.85);

  // Low probability -> kLowProbability.
  DecisionResult low_prob;
  low_prob.answers.emplace(
      "q1",
      DecisionAnswer{.payload = ChoiceAnswer{
                         .choice = "a",
                         .confidence = 0.9,
                         .probabilities = {{"a", 0.45}, {"b", 0.55}}}});
  out = InterpretChoiceDecision(low_prob, "q1", 0.7, 0.6);
  EXPECT_TRUE(out.degraded);
  EXPECT_EQ(out.fallback_reason, ChoiceTriageFallbackReason::kLowProbability);

  // Accepted choice.
  DecisionResult ok;
  ok.answers.emplace(
      "q1",
      DecisionAnswer{.payload = ChoiceAnswer{
                         .choice = "a",
                         .confidence = 0.92,
                         .probabilities = {{"a", 0.88}, {"b", 0.12}}}});
  out = InterpretChoiceDecision(ok, "q1", 0.7, 0.6);
  EXPECT_FALSE(out.degraded);
  EXPECT_EQ(out.fallback_reason, ChoiceTriageFallbackReason::kNone);
  EXPECT_EQ(out.winning_choice, "a");
  EXPECT_DOUBLE_EQ(out.confidence, 0.92);
  EXPECT_DOUBLE_EQ(out.probability, 0.88);
}

TEST(TriageCommonTest, EvaluateChoiceTriageBackendFailOpenPaths) {
  asio::io_context ioc;
  auto run = [&](auto awaitable) {
    auto fut = asio::co_spawn(ioc, std::move(awaitable), asio::use_future);
    ioc.restart();
    ioc.run();
    return fut.get();
  };

  auto valid_req_builder = []() -> absl::StatusOr<DecisionRequest> {
    DecisionRequest req;
    req.input = DecisionInput::FromText("hi");
    return req;
  };

  // Pre-cancelled token never invokes backend.
  {
    auto backend = std::make_shared<ScriptedDecisionBackend>(
        ScriptedDecisionBackend::Mode::kReturnResult);
    CancelSource cs;
    cs.Cancel();
    auto step = run(EvaluateChoiceTriageBackend(
        backend, "test", absl::OkStatus(), valid_req_builder, cs.Token()));
    EXPECT_EQ(step.pre_error, ChoiceTriageFallbackReason::kCancelled);
    EXPECT_EQ(backend->call_count, 0);
  }

  // Null backend -> kBackendUnavailable.
  {
    auto step = run(EvaluateChoiceTriageBackend(
        nullptr, "test", absl::OkStatus(), valid_req_builder, CancelToken{}));
    EXPECT_EQ(step.pre_error, ChoiceTriageFallbackReason::kBackendUnavailable);
  }

  // Invalid rule -> kInvalidRule.
  {
    auto backend = std::make_shared<ScriptedDecisionBackend>(
        ScriptedDecisionBackend::Mode::kReturnResult);
    auto step = run(EvaluateChoiceTriageBackend(
        backend, "test", absl::InvalidArgumentError("bad rule"),
        valid_req_builder, CancelToken{}));
    EXPECT_EQ(step.pre_error, ChoiceTriageFallbackReason::kInvalidRule);
    EXPECT_EQ(backend->call_count, 0);
  }

  // Throwing std::exception -> degraded kTransportError.
  {
    auto backend = std::make_shared<ScriptedDecisionBackend>(
        ScriptedDecisionBackend::Mode::kThrowStd);
    auto step = run(EvaluateChoiceTriageBackend(
        backend, "test", absl::OkStatus(), valid_req_builder, CancelToken{}));
    EXPECT_EQ(step.pre_error, ChoiceTriageFallbackReason::kNone);
    EXPECT_TRUE(step.decision.degraded);
    EXPECT_EQ(step.decision.fallback_reason,
              DecisionFallbackReason::kTransportError);
  }

  // Throwing non-std exception -> degraded kTransportError.
  {
    auto backend = std::make_shared<ScriptedDecisionBackend>(
        ScriptedDecisionBackend::Mode::kThrowUnknown);
    auto step = run(EvaluateChoiceTriageBackend(
        backend, "test", absl::OkStatus(), valid_req_builder, CancelToken{}));
    EXPECT_EQ(step.pre_error, ChoiceTriageFallbackReason::kNone);
    EXPECT_TRUE(step.decision.degraded);
    EXPECT_EQ(step.decision.fallback_reason,
              DecisionFallbackReason::kTransportError);
  }
}

}  // namespace
}  // namespace agentflow::accelerator
