// tests/unit/accelerator/event_triage_test.cc
#include "agentflow/accelerator/event_triage.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <limits>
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

  explicit FakeDecisionBackend(Handler handler) : handler_(std::move(handler)) {}

  asio::awaitable<DecisionResult> Evaluate(DecisionRequest req,
                                           const CancelToken& cancel) override {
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
                                  std::map<std::string, double> probs = {}) {
  DecisionResult res;
  res.degraded = false;
  res.model = "gemini-decision-1";
  ChoiceAnswer ans;
  ans.choice = std::move(choice);
  ans.confidence = confidence;
  ans.probabilities = std::move(probs);
  res.answers.emplace(std::move(question_id), DecisionAnswer{.payload = ans});
  return res;
}

EventTriageResult RunTriage(const EventTriage& triage,
                            const EventTriageInput& input,
                            const CancelToken& cancel = {}) {
  asio::io_context io;
  auto fut = asio::co_spawn(
      io,
      [&]() -> asio::awaitable<EventTriageResult> {
        co_return co_await triage.Evaluate(input, cancel);
      },
      asio::use_future);
  io.run();
  return fut.get();
}

TEST(EventTriageTest, RoutesRunWithToolsAndBuildsStructuredEnvelope) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return MakeChoiceDecision(
            "event_triage", std::string(kTriageChoiceRunWithTools), 0.93,
            {{"run_with_tools", 0.91},
             {"run_text_only", 0.06},
             {"defer", 0.03}});
      });

  EventTriage triage(backend);
  EventTriageInput input;
  input.event_type = "async.job.completed";
  input.event_payload = R"({"job_id":"job-99","status":"failed","retryable":true})";
  input.goal_context = "Complete batch processing and recover from transient errors.";

  const EventTriageResult res = RunTriage(triage, input);
  EXPECT_EQ(backend->call_count(), 1);
  EXPECT_FALSE(res.degraded);
  EXPECT_FALSE(res.policy_downgraded);
  EXPECT_EQ(res.action, EventTriageAction::kRunWithTools);
  EXPECT_EQ(ToString(res.action), "run_with_tools");
  EXPECT_EQ(res.fallback_reason, EventTriageFallbackReason::kNone);
  EXPECT_DOUBLE_EQ(res.confidence, 0.93);
  EXPECT_DOUBLE_EQ(res.probability, 0.91);
  EXPECT_TRUE(res.ToSendOptions().allow_tools);

  const DecisionRequest& sent = backend->last_request();
  ASSERT_TRUE(sent.input.is_raw_json);
  const json envelope = json::parse(sent.input.raw_json);
  EXPECT_EQ(envelope["event_type"], "async.job.completed");
  EXPECT_EQ(envelope["event_payload"]["job_id"], "job-99");
  EXPECT_EQ(envelope["goal_context"], input.goal_context);
  ASSERT_EQ(sent.questions.size(), 1u);
  ASSERT_TRUE(sent.questions.contains("event_triage"));
  EXPECT_EQ(sent.questions.at("event_triage").kind(),
            DecisionQuestionKind::kChoice);
}

TEST(EventTriageTest, RoutesRunTextOnlyAndSetsAllowToolsFalse) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return MakeChoiceDecision(
            "event_triage", std::string(kTriageChoiceRunTextOnly), 0.88,
            {{"run_with_tools", 0.05},
             {"run_text_only", 0.89},
             {"defer", 0.06}});
      });

  EventTriage triage(backend);
  EventTriageInput input;
  input.event_payload = "Render finished cleanly; artifact ready at URI.";
  input.goal_context = "Notify user when export completes.";

  const EventTriageResult res = RunTriage(triage, input);
  EXPECT_FALSE(res.degraded);
  EXPECT_EQ(res.action, EventTriageAction::kRunTextOnly);
  EXPECT_EQ(ToString(res.action), "run_text_only");
  const SendOptions opts = res.ToSendOptions("fast-model");
  EXPECT_FALSE(opts.allow_tools);
  EXPECT_EQ(opts.model_override, "fast-model");
}

TEST(EventTriageTest, RoutesDeferWhenIntermediateProgressSignal) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return MakeChoiceDecision(
            "event_triage", std::string(kTriageChoiceDefer), 0.96,
            {{"run_with_tools", 0.01},
             {"run_text_only", 0.02},
             {"defer", 0.97}});
      });

  EventTriage triage(backend);
  EventTriageInput input;
  input.event_payload = R"({"progress_pct": 15})";
  input.goal_context = "Wait for export completion.";

  const EventTriageResult res = RunTriage(triage, input);
  EXPECT_FALSE(res.degraded);
  EXPECT_EQ(res.action, EventTriageAction::kDefer);
  EXPECT_EQ(ToString(res.action), "defer");
}

TEST(EventTriageTest, ContinuationPolicyPreventsToolEscalation) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return MakeChoiceDecision(
            "event_triage", std::string(kTriageChoiceRunWithTools), 0.95);
      });

  EventTriage triage(backend);
  EventTriageInput input;
  input.event_payload = "External callback arrived.";
  input.allow_tools_by_policy = false;

  const EventTriageResult res = RunTriage(triage, input);
  EXPECT_FALSE(res.degraded);
  EXPECT_TRUE(res.policy_downgraded);
  EXPECT_EQ(res.action, EventTriageAction::kRunTextOnly);
  EXPECT_FALSE(res.ToSendOptions().allow_tools);
}

TEST(EventTriageTest, FailOpenOnTimeoutHonorsContinuationPolicy) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        DecisionResult degraded;
        degraded.degraded = true;
        degraded.fallback_reason = DecisionFallbackReason::kTimeout;
        degraded.status = absl::DeadlineExceededError("deadline exceeded");
        co_return degraded;
      });

  EventTriage triage(backend);
  EventTriageInput input;
  input.event_payload = "Event body";

  // Default policy allows tools -> Fail-Open to kRunWithTools.
  const EventTriageResult res_open = RunTriage(triage, input);
  EXPECT_TRUE(res_open.degraded);
  EXPECT_FALSE(res_open.policy_downgraded);
  EXPECT_EQ(res_open.action, EventTriageAction::kRunWithTools);
  EXPECT_EQ(res_open.fallback_reason, EventTriageFallbackReason::kTimeout);

  // Restricted policy disallows tools -> Fail-Open downgraded to kRunTextOnly.
  input.allow_tools_by_policy = false;
  const EventTriageResult res_restricted = RunTriage(triage, input);
  EXPECT_TRUE(res_restricted.degraded);
  EXPECT_TRUE(res_restricted.policy_downgraded);
  EXPECT_EQ(res_restricted.action, EventTriageAction::kRunTextOnly);
  EXPECT_EQ(res_restricted.fallback_reason, EventTriageFallbackReason::kTimeout);
}

TEST(EventTriageTest, FailOpenOnLowConfidenceAndLowProbability) {
  EventTriageRule rule;
  rule.min_confidence = 0.80;
  rule.min_probability = 0.75;
  rule.fallback_action = EventTriageAction::kRunWithTools;

  // Low confidence -> Fail-Open even if model suggested defer.
  auto low_conf_backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return MakeChoiceDecision(
            "event_triage", std::string(kTriageChoiceDefer), 0.55,
            {{"defer", 0.85}});
      });
  EventTriage triage_low_conf(low_conf_backend, rule);
  EventTriageInput input;
  input.event_payload = "Ambiguous status update";

  const EventTriageResult r1 = RunTriage(triage_low_conf, input);
  EXPECT_TRUE(r1.degraded);
  EXPECT_EQ(r1.action, EventTriageAction::kRunWithTools);
  EXPECT_EQ(r1.fallback_reason, EventTriageFallbackReason::kLowConfidence);
  EXPECT_DOUBLE_EQ(r1.confidence, 0.55);

  // High confidence, low probability -> Fail-Open.
  auto low_prob_backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return MakeChoiceDecision(
            "event_triage", std::string(kTriageChoiceDefer), 0.90,
            {{"defer", 0.51}, {"run_with_tools", 0.49}});
      });
  EventTriage triage_low_prob(low_prob_backend, rule);
  const EventTriageResult r2 = RunTriage(triage_low_prob, input);
  EXPECT_TRUE(r2.degraded);
  EXPECT_EQ(r2.action, EventTriageAction::kRunWithTools);
  EXPECT_EQ(r2.fallback_reason, EventTriageFallbackReason::kLowProbability);
  EXPECT_DOUBLE_EQ(r2.probability, 0.51);
}

TEST(EventTriageTest, FailOpenOnNullBackendThrowingBackendAndBadAnswers) {
  EventTriageInput input;
  input.event_payload = "Callback payload";

  // 1. Null backend.
  {
    EventTriage triage(nullptr);
    const EventTriageResult res = RunTriage(triage, input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.action, EventTriageAction::kRunWithTools);
    EXPECT_EQ(res.fallback_reason,
              EventTriageFallbackReason::kBackendUnavailable);
  }

  // 2. Throwing backend.
  {
    auto throwing = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
          throw std::runtime_error("simulated backend crash");
          co_return DecisionResult{};
        });
    EventTriage triage(throwing);
    const EventTriageResult res = RunTriage(triage, input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.action, EventTriageAction::kRunWithTools);
    EXPECT_EQ(res.fallback_reason, EventTriageFallbackReason::kTransportError);
  }

  // 3. Unknown choice key.
  {
    auto unknown = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
          co_return MakeChoiceDecision("event_triage", "unexpected_option", 0.99);
        });
    EventTriage triage(unknown);
    const EventTriageResult res = RunTriage(triage, input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.action, EventTriageAction::kRunWithTools);
    EXPECT_EQ(res.fallback_reason, EventTriageFallbackReason::kUnknownChoice);
  }

  // 4. Missing answer for question_id.
  {
    auto missing = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
          co_return MakeChoiceDecision("other_qid", "defer", 0.99);
        });
    EventTriage triage(missing);
    const EventTriageResult res = RunTriage(triage, input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.action, EventTriageAction::kRunWithTools);
    EXPECT_EQ(res.fallback_reason, EventTriageFallbackReason::kMissingAnswer);
  }
}

TEST(EventTriageTest, FailOpenOnPreCancelledEmptyInputAndInvalidRule) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return MakeChoiceDecision("event_triage", "defer", 0.99);
      });

  // Pre-cancelled -> 0 backend calls.
  {
    CancelSource src;
    src.Cancel();
    EventTriage triage(backend);
    EventTriageInput input;
    input.event_payload = "Some event";
    const EventTriageResult res = RunTriage(triage, input, src.Token());
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.fallback_reason, EventTriageFallbackReason::kCancelled);
    EXPECT_EQ(res.action, EventTriageAction::kRunWithTools);
    EXPECT_EQ(backend->call_count(), 0);
  }

  // Empty input -> 0 backend calls.
  {
    EventTriage triage(backend);
    EventTriageInput empty_input;
    const EventTriageResult res = RunTriage(triage, empty_input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.fallback_reason, EventTriageFallbackReason::kInvalidInput);
    EXPECT_EQ(backend->call_count(), 0);
  }

  // Invalid rule (NaN threshold) -> 0 backend calls.
  {
    EventTriageRule bad_rule;
    bad_rule.min_confidence = std::numeric_limits<double>::quiet_NaN();
    EXPECT_FALSE(EventTriage::ValidateRule(bad_rule).ok());
    EventTriage triage(backend, bad_rule);
    EventTriageInput input;
    input.event_payload = "Some event";
    const EventTriageResult res = RunTriage(triage, input);
    EXPECT_TRUE(res.degraded);
    EXPECT_EQ(res.fallback_reason, EventTriageFallbackReason::kInvalidRule);
    EXPECT_EQ(backend->call_count(), 0);
  }
}

TEST(EventTriageTest, MultimodalExtraPartsAndInvalidUtf8PayloadAreSafe) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return MakeChoiceDecision(
            "event_triage", std::string(kTriageChoiceRunTextOnly), 0.91);
      });

  EventTriage triage(backend);
  EventTriageInput input;
  input.event_payload = std::string("corrupt-\xFF\xFE-bytes");
  input.extra_parts.push_back(
      DecisionInputPart::ImageBase64("image/png", "iVBORw0KGgo="));

  const EventTriageResult res = RunTriage(triage, input);
  EXPECT_FALSE(res.degraded);
  EXPECT_EQ(res.action, EventTriageAction::kRunTextOnly);
  ASSERT_FALSE(backend->last_request().input.is_raw_json);
  ASSERT_EQ(backend->last_request().input.parts.size(), 2u);
  EXPECT_EQ(backend->last_request().input.parts[0].kind,
            DecisionInputPart::Kind::kText);
  EXPECT_EQ(backend->last_request().input.parts[1].kind,
            DecisionInputPart::Kind::kInlineMedia);
}

TEST(EventTriageTest, InterpretResultRejectsNonFiniteAndOutOfRangeConfidence) {
  EventTriageRule rule;
  rule.min_confidence = 0.0;  // Even at 0.0 threshold, invalid floats must fail open.

  const double bad_values[] = {
      std::numeric_limits<double>::quiet_NaN(),
      std::numeric_limits<double>::infinity(),
      -std::numeric_limits<double>::infinity(),
      -0.1,
      1.5,
  };
  for (double bad_conf : bad_values) {
    const DecisionResult decision = MakeChoiceDecision(
        "event_triage", std::string(kTriageChoiceDefer), bad_conf);
    const EventTriageResult res = EventTriage::InterpretResult(decision, rule);
    EXPECT_TRUE(res.degraded) << "conf=" << bad_conf;
    EXPECT_EQ(res.action, EventTriageAction::kRunWithTools);
    EXPECT_EQ(res.fallback_reason, EventTriageFallbackReason::kLowConfidence);
  }
}

}  // namespace
}  // namespace agentflow::accelerator
