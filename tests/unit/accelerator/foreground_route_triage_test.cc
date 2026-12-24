// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/accelerator/foreground_route_triage_test.cc
#include "agentflow/accelerator/foreground_route_triage.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/use_future.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "agentflow/core/cancel.h"
#include "agentflow/inference/decision_backend.h"

namespace agentflow::accelerator {
namespace {

using json = nlohmann::json;

class FakeDecisionBackend : public IDecisionBackend {
 public:
  using Handler = std::function<asio::awaitable<DecisionResult>(
      DecisionRequest, const CancelToken&)>;

  explicit FakeDecisionBackend(Handler handler)
      : handler_(std::move(handler)) {}

  asio::awaitable<DecisionResult> Evaluate(
      DecisionRequest req, const CancelToken& cancel) override {
    ++call_count_;
    last_request_ = req;
    co_return co_await handler_(std::move(req), cancel);
  }

  std::string_view Describe() const override { return "fake-decision"; }

  int call_count() const { return call_count_.load(); }
  const DecisionRequest& last_request() const { return last_request_; }

 private:
  Handler handler_;
  std::atomic<int> call_count_{0};
  DecisionRequest last_request_;
};

DecisionResult MakeChoiceDecision(std::string question_id, std::string choice,
                                  double confidence,
                                  std::map<std::string, double> probs = {},
                                  int64_t input_tokens = 128) {
  DecisionResult res;
  res.degraded = false;
  res.model = "gemini-decision-1";
  res.usage.input_tokens = input_tokens;
  res.usage.output_tokens = 0;
  ChoiceAnswer ans;
  ans.choice = std::move(choice);
  ans.confidence = confidence;
  ans.probabilities = std::move(probs);
  res.answers.emplace(std::move(question_id), DecisionAnswer{.payload = ans});
  return res;
}

ForegroundRouteResult RunTriage(const ForegroundRouteTriage& triage,
                                const ForegroundRouteInput& input,
                                const CancelToken& cancel = {}) {
  asio::io_context io;
  auto fut = asio::co_spawn(
      io,
      [&]() -> asio::awaitable<ForegroundRouteResult> {
        co_return co_await triage.Evaluate(input, cancel);
      },
      asio::use_future);
  io.run();
  return fut.get();
}

TEST(ForegroundRouteTriageTest,
     RoutesContinueDelegateAndIncludesDynamicExitCriteria) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return MakeChoiceDecision(
            "foreground_route_triage",
            std::string(kForegroundRouteChoiceContinueDelegate), 0.94,
            {{"continue_delegate", 0.92},
             {"complete_to_parent", 0.05},
             {"abort_to_parent", 0.03}},
            210);
      });

  ForegroundRouteRule rule;
  rule.timeout_override = std::chrono::milliseconds(160);
  ForegroundRouteTriage triage(backend, rule);

  ForegroundRouteInput input;
  input.delegated_goal = "Draft and refine the product launch copy";
  input.exit_criteria =
      "Return to parent once the copy file is finalized or the user asks to "
      "proceed to downstream publishing.";
  input.last_delegate_reply =
      "I updated the opening hook. Want me to tighten paragraph two?";
  input.user_input =
      DecisionInput::FromText("Yes, make paragraph two punchier and shorter.");

  const ForegroundRouteResult res = RunTriage(triage, input);
  EXPECT_EQ(backend->call_count(), 1);
  EXPECT_FALSE(res.degraded);
  EXPECT_EQ(res.action, ForegroundRouteAction::kContinueDelegate);
  EXPECT_EQ(ToString(res.action), "continue_delegate");
  EXPECT_EQ(res.fallback_reason, ForegroundRouteFallbackReason::kNone);
  EXPECT_EQ(ToString(res.fallback_reason), "none");
  EXPECT_DOUBLE_EQ(res.confidence, 0.94);
  EXPECT_DOUBLE_EQ(res.probability, 0.92);
  EXPECT_EQ(res.usage().input_tokens, 210);
  EXPECT_EQ(res.usage().output_tokens, 0);

  const DecisionRequest& sent = backend->last_request();
  ASSERT_TRUE(sent.timeout_override.has_value());
  EXPECT_EQ(*sent.timeout_override, std::chrono::milliseconds(160));
  ASSERT_TRUE(sent.input.is_raw_json);
  const json envelope = json::parse(sent.input.raw_json);
  EXPECT_EQ(envelope["delegated_goal"], input.delegated_goal);
  EXPECT_EQ(envelope["exit_criteria"], input.exit_criteria);
  EXPECT_EQ(envelope["last_delegate_reply"], input.last_delegate_reply);
  EXPECT_EQ(envelope["user_input"],
            "Yes, make paragraph two punchier and shorter.");
  ASSERT_EQ(sent.questions.size(), 1u);
  ASSERT_TRUE(sent.questions.contains("foreground_route_triage"));
  EXPECT_EQ(sent.questions.at("foreground_route_triage").kind(),
            DecisionQuestionKind::kChoice);

  auto wire_body = BuildDecisionRequestBody("gemini-decision-1", sent);
  ASSERT_TRUE(wire_body.ok()) << wire_body.status();
}

TEST(ForegroundRouteTriageTest,
     RoutesCompleteToParentAndOmitsEmptyExitCriteria) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return MakeChoiceDecision(
            "foreground_route_triage",
            std::string(kForegroundRouteChoiceCompleteToParent), 0.91,
            {{"continue_delegate", 0.06},
             {"complete_to_parent", 0.90},
             {"abort_to_parent", 0.04}});
      });

  ForegroundRouteTriage triage(backend);
  ForegroundRouteInput input;
  input.delegated_goal = "Draft prompt file";
  input.last_delegate_reply = "Saved final prompt to prompts/launch.md.";
  input.user_input =
      DecisionInput::FromText("Looks great, now trigger the render job.");

  const ForegroundRouteResult res = RunTriage(triage, input);
  EXPECT_FALSE(res.degraded);
  EXPECT_EQ(res.action, ForegroundRouteAction::kCompleteToParent);
  EXPECT_EQ(ToString(res.action), "complete_to_parent");
  EXPECT_DOUBLE_EQ(res.confidence, 0.91);
  EXPECT_DOUBLE_EQ(res.probability, 0.90);

  const json envelope = json::parse(backend->last_request().input.raw_json);
  EXPECT_FALSE(envelope.contains("exit_criteria"));
  EXPECT_EQ(envelope["delegated_goal"], input.delegated_goal);
  EXPECT_EQ(envelope["last_delegate_reply"], input.last_delegate_reply);
  EXPECT_EQ(envelope["user_input"], "Looks great, now trigger the render job.");
}

TEST(ForegroundRouteTriageTest, RoutesAbortToParentWithProbabilityGate) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return MakeChoiceDecision(
            "foreground_route_triage",
            std::string(kForegroundRouteChoiceAbortToParent), 0.95,
            {{"continue_delegate", 0.02},
             {"complete_to_parent", 0.03},
             {"abort_to_parent", 0.95}});
      });

  ForegroundRouteRule rule;
  rule.min_confidence = 0.80;
  rule.min_probability = 0.85;
  ForegroundRouteTriage triage(backend, rule);

  ForegroundRouteInput input;
  input.delegated_goal = "Refine SQL migration script";
  input.user_input = DecisionInput::FromText(
      "Never mind this migration, let's check production alerts instead.");

  const ForegroundRouteResult res = RunTriage(triage, input);
  EXPECT_FALSE(res.degraded);
  EXPECT_EQ(res.action, ForegroundRouteAction::kAbortToParent);
  EXPECT_EQ(ToString(res.action), "abort_to_parent");
  EXPECT_DOUBLE_EQ(res.confidence, 0.95);
  EXPECT_DOUBLE_EQ(res.probability, 0.95);
}

TEST(ForegroundRouteTriageTest,
     BuildsMultimodalRequestWithDynamicExitCriteriaAndInvalidUtf8Safe) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return MakeChoiceDecision(
            "foreground_route_triage",
            std::string(kForegroundRouteChoiceContinueDelegate), 0.89);
      });

  ForegroundRouteTriage triage(backend);
  ForegroundRouteInput input;
  input.delegated_goal = "Iterate on poster layout";
  input.exit_criteria = "Return to parent when user approves final layout.";
  input.last_delegate_reply = std::string("truncated-\xFF\xFE-preview");
  input.user_input = DecisionInput::FromParts({
      DecisionInputPart::Text("Move the logo slightly left like this ref."),
      DecisionInputPart::ImageBase64("image/png", "iVBORw0KGgo=", "medium"),
  });

  const ForegroundRouteResult res = RunTriage(triage, input);
  EXPECT_FALSE(res.degraded);
  EXPECT_EQ(res.action, ForegroundRouteAction::kContinueDelegate);

  const DecisionRequest& sent = backend->last_request();
  ASSERT_FALSE(sent.input.is_raw_json);
  ASSERT_EQ(sent.input.parts.size(), 3u);
  EXPECT_EQ(sent.input.parts[0].kind, DecisionInputPart::Kind::kText);
  const json ctx = json::parse(sent.input.parts[0].text);
  EXPECT_EQ(ctx["delegated_goal"], input.delegated_goal);
  EXPECT_EQ(ctx["exit_criteria"], input.exit_criteria);
  EXPECT_TRUE(ctx.contains("last_delegate_reply"));
  EXPECT_EQ(sent.input.parts[1].kind, DecisionInputPart::Kind::kText);
  EXPECT_EQ(sent.input.parts[1].text,
            "Move the logo slightly left like this ref.");
  EXPECT_EQ(sent.input.parts[2].kind, DecisionInputPart::Kind::kInlineMedia);
  EXPECT_EQ(sent.input.parts[2].mime_type, "image/png");
  EXPECT_EQ(sent.input.parts[2].resolution, "medium");

  auto wire_body = BuildDecisionRequestBody("gemini-decision-1", sent);
  ASSERT_TRUE(wire_body.ok()) << wire_body.status();
}

TEST(ForegroundRouteTriageTest, BuildsRawJsonAndMultiTextUserInputs) {
  ForegroundRouteRule rule;

  // Raw JSON user_input.
  {
    ForegroundRouteInput input;
    input.delegated_goal = "Configure build matrix";
    input.user_input =
        DecisionInput::FromJson(R"({"action":"approve","artifact":"v2"})");
    auto req_or = ForegroundRouteTriage::BuildRequest(input, rule);
    ASSERT_TRUE(req_or.ok()) << req_or.status();
    ASSERT_TRUE(req_or->input.is_raw_json);
    const json env = json::parse(req_or->input.raw_json);
    EXPECT_EQ(env["delegated_goal"], "Configure build matrix");
    EXPECT_EQ(env["user_input"]["action"], "approve");
    EXPECT_EQ(env["user_input"]["artifact"], "v2");
  }

  // Multiple text-only parts get joined cleanly into the structured envelope.
  {
    ForegroundRouteInput input;
    input.delegated_goal = "Review PR comments";
    input.user_input = DecisionInput::FromParts({
        DecisionInputPart::Text("Line one"),
        DecisionInputPart::Text("Line two"),
    });
    auto req_or = ForegroundRouteTriage::BuildRequest(input, rule);
    ASSERT_TRUE(req_or.ok()) << req_or.status();
    ASSERT_TRUE(req_or->input.is_raw_json);
    const json env = json::parse(req_or->input.raw_json);
    EXPECT_EQ(env["user_input"], "Line one\nLine two");
  }
}

TEST(ForegroundRouteTriageTest, FailOpenOnLowConfidenceAndLowProbability) {
  // Below min_confidence -> falls back to rule.fallback_action.
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&)
            -> asio::awaitable<DecisionResult> {
          co_return MakeChoiceDecision(
              "foreground_route_triage",
              std::string(kForegroundRouteChoiceAbortToParent), 0.55,
              {{"abort_to_parent", 0.80}});
        });
    ForegroundRouteRule rule;
    rule.min_confidence = 0.70;
    ForegroundRouteTriage triage(backend, rule);
    ForegroundRouteInput input;
    input.delegated_goal = "Draft spec";
    input.user_input = DecisionInput::FromText("hmm maybe");

    const ForegroundRouteResult res = RunTriage(triage, input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.action, ForegroundRouteAction::kContinueDelegate);
    EXPECT_EQ(res.fallback_reason,
              ForegroundRouteFallbackReason::kLowConfidence);
    EXPECT_DOUBLE_EQ(res.confidence, 0.55);
    EXPECT_DOUBLE_EQ(res.probability, 0.80);
  }

  // Below min_probability -> falls back to custom fallback_action.
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&)
            -> asio::awaitable<DecisionResult> {
          co_return MakeChoiceDecision(
              "foreground_route_triage",
              std::string(kForegroundRouteChoiceCompleteToParent), 0.90,
              {{"complete_to_parent", 0.62}});
        });
    ForegroundRouteRule rule;
    rule.min_confidence = 0.70;
    rule.min_probability = 0.75;
    rule.fallback_action = ForegroundRouteAction::kAbortToParent;
    ForegroundRouteTriage triage(backend, rule);
    ForegroundRouteInput input;
    input.delegated_goal = "Draft spec";
    input.user_input = DecisionInput::FromText("ok");

    const ForegroundRouteResult res = RunTriage(triage, input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.action, ForegroundRouteAction::kAbortToParent);
    EXPECT_EQ(res.fallback_reason,
              ForegroundRouteFallbackReason::kLowProbability);
    EXPECT_DOUBLE_EQ(res.confidence, 0.90);
    EXPECT_DOUBLE_EQ(res.probability, 0.62);
  }
}

TEST(ForegroundRouteTriageTest,
     FailOpenOnBackendDegradationExceptionsAndUnknownChoice) {
  ForegroundRouteInput input;
  input.delegated_goal = "Refine design doc";
  input.user_input = DecisionInput::FromText("Keep section 3.");

  // Timeout from backend.
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&)
            -> asio::awaitable<DecisionResult> {
          DecisionResult res;
          res.degraded = true;
          res.fallback_reason = DecisionFallbackReason::kTimeout;
          res.status = absl::DeadlineExceededError("180ms budget exceeded");
          co_return res;
        });
    ForegroundRouteTriage triage(backend);
    const ForegroundRouteResult res = RunTriage(triage, input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.action, ForegroundRouteAction::kContinueDelegate);
    EXPECT_EQ(res.fallback_reason, ForegroundRouteFallbackReason::kTimeout);
    EXPECT_EQ(ToString(res.fallback_reason), "timeout");
  }

  // Transport error from backend.
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&)
            -> asio::awaitable<DecisionResult> {
          DecisionResult res;
          res.degraded = true;
          res.fallback_reason = DecisionFallbackReason::kTransportError;
          res.status = absl::UnavailableError("connection reset");
          co_return res;
        });
    ForegroundRouteTriage triage(backend);
    const ForegroundRouteResult res = RunTriage(triage, input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.action, ForegroundRouteAction::kContinueDelegate);
    EXPECT_EQ(res.fallback_reason,
              ForegroundRouteFallbackReason::kTransportError);
  }

  // Backend throws std::runtime_error -> never escapes Evaluate().
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&)
            -> asio::awaitable<DecisionResult> {
          throw std::runtime_error("unexpected backend crash");
          co_return DecisionResult{};
        });
    ForegroundRouteTriage triage(backend);
    const ForegroundRouteResult res = RunTriage(triage, input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.action, ForegroundRouteAction::kContinueDelegate);
    EXPECT_EQ(res.fallback_reason,
              ForegroundRouteFallbackReason::kTransportError);
  }

  // Unknown choice label -> kUnknownChoice.
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&)
            -> asio::awaitable<DecisionResult> {
          co_return MakeChoiceDecision("foreground_route_triage",
                                       "unexpected_route", 0.99);
        });
    ForegroundRouteTriage triage(backend);
    const ForegroundRouteResult res = RunTriage(triage, input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.action, ForegroundRouteAction::kContinueDelegate);
    EXPECT_EQ(res.fallback_reason,
              ForegroundRouteFallbackReason::kUnknownChoice);
  }

  // Missing answer -> kMissingAnswer.
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&)
            -> asio::awaitable<DecisionResult> {
          DecisionResult res;
          res.degraded = false;
          co_return res;
        });
    ForegroundRouteTriage triage(backend);
    const ForegroundRouteResult res = RunTriage(triage, input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.action, ForegroundRouteAction::kContinueDelegate);
    EXPECT_EQ(res.fallback_reason,
              ForegroundRouteFallbackReason::kMissingAnswer);
  }
}

TEST(ForegroundRouteTriageTest,
     ShortCircuitsOnNullBackendCancelInvalidInputAndInvalidRule) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return MakeChoiceDecision(
            "foreground_route_triage",
            std::string(kForegroundRouteChoiceCompleteToParent), 0.99);
      });

  ForegroundRouteInput valid_input;
  valid_input.delegated_goal = "Draft notes";
  valid_input.user_input = DecisionInput::FromText("Looks good");

  // Null backend -> kBackendUnavailable.
  {
    ForegroundRouteTriage triage(nullptr);
    const ForegroundRouteResult res = RunTriage(triage, valid_input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.action, ForegroundRouteAction::kContinueDelegate);
    EXPECT_EQ(res.fallback_reason,
              ForegroundRouteFallbackReason::kBackendUnavailable);
  }

  // Pre-cancelled token -> 0 backend calls.
  {
    CancelSource src;
    src.Cancel();
    ForegroundRouteTriage triage(backend);
    const ForegroundRouteResult res =
        RunTriage(triage, valid_input, src.Token());
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.fallback_reason, ForegroundRouteFallbackReason::kCancelled);
    EXPECT_EQ(backend->call_count(), 0);
  }

  // Empty user_input -> 0 backend calls.
  {
    ForegroundRouteTriage triage(backend);
    ForegroundRouteInput empty_input;
    empty_input.delegated_goal = "Draft notes";
    const ForegroundRouteResult res = RunTriage(triage, empty_input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.fallback_reason,
              ForegroundRouteFallbackReason::kInvalidInput);
    EXPECT_EQ(backend->call_count(), 0);
  }

  // Invalid raw_json user_input -> 0 backend calls.
  {
    ForegroundRouteTriage triage(backend);
    ForegroundRouteInput bad_json_input;
    bad_json_input.user_input = DecisionInput::FromJson("{not-valid-json");
    const ForegroundRouteResult res = RunTriage(triage, bad_json_input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.fallback_reason,
              ForegroundRouteFallbackReason::kInvalidInput);
    EXPECT_EQ(backend->call_count(), 0);
  }

  // Incomplete inline media part -> 0 backend calls.
  {
    ForegroundRouteTriage triage(backend);
    ForegroundRouteInput bad_media_input;
    bad_media_input.user_input = DecisionInput::FromParts(
        {DecisionInputPart::ImageBase64("image/png", "")});
    const ForegroundRouteResult res = RunTriage(triage, bad_media_input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.fallback_reason,
              ForegroundRouteFallbackReason::kInvalidInput);
    EXPECT_EQ(backend->call_count(), 0);
  }

  // Invalid rule (NaN threshold) -> 0 backend calls.
  {
    ForegroundRouteRule bad_rule;
    bad_rule.min_confidence = std::numeric_limits<double>::quiet_NaN();
    EXPECT_FALSE(ForegroundRouteTriage::ValidateRule(bad_rule).ok());
    ForegroundRouteTriage triage(backend, bad_rule);
    const ForegroundRouteResult res = RunTriage(triage, valid_input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.fallback_reason,
              ForegroundRouteFallbackReason::kInvalidRule);
    EXPECT_EQ(backend->call_count(), 0);
  }
}

TEST(ForegroundRouteTriageTest, ValidateRuleChecksAllFieldsAndBounds) {
  EXPECT_TRUE(ForegroundRouteTriage::ValidateRule(ForegroundRouteRule{}).ok());

  {
    ForegroundRouteRule r;
    r.question_id.clear();
    EXPECT_FALSE(ForegroundRouteTriage::ValidateRule(r).ok());
  }
  {
    ForegroundRouteRule r;
    r.instructions.clear();
    EXPECT_FALSE(ForegroundRouteTriage::ValidateRule(r).ok());
  }
  {
    ForegroundRouteRule r;
    r.continue_delegate_criteria.clear();
    EXPECT_FALSE(ForegroundRouteTriage::ValidateRule(r).ok());
  }
  {
    ForegroundRouteRule r;
    r.complete_to_parent_criteria.clear();
    EXPECT_FALSE(ForegroundRouteTriage::ValidateRule(r).ok());
  }
  {
    ForegroundRouteRule r;
    r.abort_to_parent_criteria.clear();
    EXPECT_FALSE(ForegroundRouteTriage::ValidateRule(r).ok());
  }
  {
    ForegroundRouteRule r;
    r.min_confidence = -0.01;
    EXPECT_FALSE(ForegroundRouteTriage::ValidateRule(r).ok());
  }
  {
    ForegroundRouteRule r;
    r.min_confidence = 1.01;
    EXPECT_FALSE(ForegroundRouteTriage::ValidateRule(r).ok());
  }
  {
    ForegroundRouteRule r;
    r.min_probability = std::numeric_limits<double>::infinity();
    EXPECT_FALSE(ForegroundRouteTriage::ValidateRule(r).ok());
  }
  {
    ForegroundRouteRule r;
    r.timeout_override = std::chrono::milliseconds(0);
    EXPECT_FALSE(ForegroundRouteTriage::ValidateRule(r).ok());
  }
  {
    ForegroundRouteRule r;
    r.timeout_override = std::chrono::milliseconds(-10);
    EXPECT_FALSE(ForegroundRouteTriage::ValidateRule(r).ok());
  }
}

TEST(ForegroundRouteTriageTest,
     InterpretResultRejectsNonFiniteAndOutOfRangeConfidence) {
  ForegroundRouteRule rule;
  rule.min_confidence = 0.0;

  const double bad_values[] = {
      std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::infinity(),
      -std::numeric_limits<double>::infinity(),
      -0.1,
      1.5,
  };
  for (double bad_conf : bad_values) {
    const DecisionResult decision = MakeChoiceDecision(
        "foreground_route_triage",
        std::string(kForegroundRouteChoiceAbortToParent), bad_conf);
    const ForegroundRouteResult res =
        ForegroundRouteTriage::InterpretResult(decision, rule);
    EXPECT_TRUE(res.degraded) << "conf=" << bad_conf;
    EXPECT_EQ(res.action, ForegroundRouteAction::kContinueDelegate);
    EXPECT_EQ(res.fallback_reason,
              ForegroundRouteFallbackReason::kLowConfidence);
  }
}

}  // namespace
}  // namespace agentflow::accelerator
