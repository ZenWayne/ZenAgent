// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/accelerator/warmup_candidate_recall_test.cc
#include "agentflow/accelerator/pre_turn_accelerator.h"
#include "agentflow/accelerator/warmup_candidate_recall.h"
#include "agentflow/accelerator/warmup_candidates.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/as_tuple.hpp>
#include <asio/co_spawn.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "agentflow/core/cancel.h"
#include "agentflow/core/state.h"
#include "agentflow/inference/chat_backend.h"
#include "agentflow/inference/decision_backend.h"
#include "agentflow/inference/model_catalog.h"
#include "agentflow/runtime/actor_scheduler.h"
#include "agentflow/tools/tool.h"
#include "tests/support/fake_chat_backend.h"

namespace agentflow::accelerator {
namespace {

using namespace std::chrono_literals;
using RecallAwaitable =
    asio::awaitable<absl::StatusOr<std::vector<WarmupCandidate>>>;

class FakeDecisionBackend : public IDecisionBackend {
 public:
  using Handler = std::function<asio::awaitable<DecisionResult>(
      DecisionRequest, const CancelToken&)>;

  explicit FakeDecisionBackend(Handler handler) : handler_(std::move(handler)) {}
  asio::awaitable<DecisionResult> Evaluate(DecisionRequest req,
                                           const CancelToken& cancel) override {
    ++call_count_;
    co_return co_await handler_(std::move(req), cancel);
  }
  std::string_view Describe() const override { return "fake-decision"; }
  int call_count() const { return call_count_.load(); }

 private:
  Handler handler_;
  std::atomic<int> call_count_{0};
};

class AsyncFakeTool : public Tool {
 public:
  using InvokeFn = std::function<asio::awaitable<std::string>(
      std::string_view, std::string_view, const CancelToken&)>;

  AsyncFakeTool(std::string name, InvokeFn fn)
      : schema_{std::move(name), "fake read-only tool", R"({"type":"object"})"},
        fn_(std::move(fn)) {}
  const ToolSchema& Schema() const override { return schema_; }
  asio::awaitable<std::string> Invoke(std::string_view args_json,
                                      std::string_view tool_call_id,
                                      const CancelToken& cancel) override {
    ++invoke_count_;
    co_return co_await fn_(args_json, tool_call_id, cancel);
  }
  int invoke_count() const { return invoke_count_.load(); }

 private:
  ToolSchema schema_;
  InvokeFn fn_;
  std::atomic<int> invoke_count_{0};
};

// Sleeps for `duration` unless `cancel` fires first. Returns true if cancelled.
asio::awaitable<bool> SleepCancellable(std::chrono::milliseconds duration,
                                       const CancelToken& cancel) {
  if (cancel.IsCancelled()) co_return true;
  auto exec = co_await asio::this_coro::executor;
  auto timer = std::make_shared<asio::steady_timer>(exec, duration);
  auto reg = cancel.OnCancelScoped([timer]() { timer->cancel(); });
  if (cancel.IsCancelled()) {
    timer->cancel();
    co_return true;
  }
  auto [ec] = co_await timer->async_wait(asio::as_tuple(asio::use_awaitable));
  (void)ec;
  co_return cancel.IsCancelled();
}

PreTurnResult RunAccelerator(const PreTurnAccelerator& accel,
                             const PreTurnRequest& req,
                             const CancelToken& cancel = {}) {
  runtime::ActorScheduler sched(
      runtime::ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  EXPECT_TRUE(sched.Start().ok());
  auto strand = sched.MakeStrand();
  auto fut = asio::co_spawn(
      strand,
      [&accel, &req, cancel]() -> asio::awaitable<PreTurnResult> {
        co_return co_await accel.Run(req, cancel);
      },
      asio::use_future);
  PreTurnResult out = fut.get();
  sched.Drain();
  return out;
}

DecisionResult MakeChoiceResult(std::string qid, std::string choice,
                                double confidence = 0.9) {
  DecisionResult res;
  res.answers.emplace(std::move(qid),
                      DecisionAnswer{ChoiceAnswer{
                          .choice = choice,
                          .confidence = confidence,
                          .probabilities = {{std::move(choice), confidence}}}});
  return res;
}

std::shared_ptr<FakeDecisionBackend> MakeNeverCalledBackend(const char* msg) {
  return std::make_shared<FakeDecisionBackend>(
      [msg](DecisionRequest, const CancelToken&)
          -> asio::awaitable<DecisionResult> {
        ADD_FAILURE() << msg;
        co_return DecisionResult{};
      });
}

AsyncCandidateResolver MakeEmptyResolver() {
  return [](const AsyncCandidateResolverContext&,
            const CancelToken&) -> RecallAwaitable {
    co_return std::vector<WarmupCandidate>{};
  };
}

State MakeFallbackState() {
  return State::FromJson(nlohmann::ordered_json{
      {"fallback_items",
       {{"default",
         nlohmann::ordered_json::array(
             {{{"id", "fb_1"}, {"description", "Fallback item 1"}}})}}}});
}

StateJsonCandidateSource MakeFallbackSource() {
  return {.array_path = "fallback_items",
          .key_field = "id",
          .description_field = "description",
          .args_key_param = "id"};
}

PreTurnAccelerator MakeSingleRuleAccelerator(
    std::shared_ptr<IDecisionBackend> backend, ToolWarmupRule rule) {
  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = std::move(backend);
  cfg.warmup_rules.push_back(std::move(rule));
  return PreTurnAccelerator(std::move(cfg));
}

ToolWarmupRule MakeAsyncRule(std::string id, AsyncCandidateResolver resolver,
                             std::chrono::milliseconds timeout = 250ms) {
  ToolWarmupRule rule;
  rule.id = std::move(id);
  rule.instructions = "Pick item.";
  rule.candidate_resolve_timeout = timeout;
  rule.async_candidate_resolver = std::move(resolver);
  return rule;
}

PreTurnResult RunText(const PreTurnAccelerator& accel, std::string_view text,
                      const State* state = nullptr,
                      const CancelToken& cancel = {}) {
  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText(std::string(text));
  req.state = state;
  return RunAccelerator(accel, req, cancel);
}

TEST(WarmupCandidateRecallTest,
     AsyncCandidateRecallInjectsSyntheticToolExchange) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest req, const CancelToken&) -> asio::awaitable<DecisionResult> {
        EXPECT_TRUE(req.questions.contains("dynamic_skills"));
        const auto* cq = std::get_if<ChoiceQuestion>(
            &req.questions.at("dynamic_skills").payload);
        EXPECT_NE(cq, nullptr);
        if (cq != nullptr) {
          EXPECT_TRUE(cq->options.contains("skill_a"));
          EXPECT_TRUE(cq->options.contains("skill_b"));
          EXPECT_TRUE(cq->options.contains("none"));
        }
        DecisionResult res;
        res.answers.emplace(
            "dynamic_skills",
            DecisionAnswer{ChoiceAnswer{
                .choice = "skill_b",
                .confidence = 0.92,
                .probabilities = {{"skill_a", 0.05}, {"skill_b", 0.90}, {"none", 0.05}}}});
        co_return res;
      });

  std::string captured_tool_args;
  auto load_tool = std::make_shared<AsyncFakeTool>(
      "load_item",
      [&](std::string_view args_json, std::string_view,
          const CancelToken&) -> asio::awaitable<std::string> {
        captured_tool_args = std::string(args_json);
        co_return std::string(R"({"loaded":"skill_b"})");
      });

  std::string seen_query_text;
  std::string seen_turn_id;
  bool seen_state_non_null = false;

  ToolWarmupRule rule;
  rule.id = "dynamic_skills";
  rule.instructions = "Pick the most relevant skill to preload.";
  rule.tool = load_tool;
  rule.async_candidate_resolver =
      [&](const AsyncCandidateResolverContext& ctx,
          const CancelToken&) -> RecallAwaitable {
    seen_query_text = ctx.query_text;
    seen_turn_id = ctx.turn_id;
    seen_state_non_null = (ctx.state != nullptr);
    EXPECT_EQ(ctx.decision_input.parts.size(), 2u);
    co_return std::vector<WarmupCandidate>{
        {.key = "skill_a",
         .description = "First candidate",
         .args_json = R"({"id":"skill_a"})"},
        {.key = "skill_b",
         .description = "Second candidate",
         .args_json = R"({"id":"skill_b"})"},
    };
  };

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.warmup_rules.push_back(std::move(rule));
  ASSERT_TRUE(PreTurnAccelerator::ValidateConfig(cfg).ok());

  auto chat_backend = std::make_shared<testing::FakeChatBackend>(
      std::vector<std::string>{});
  auto conv = chat_backend->CreateConversation(ChatConversationOptions{});
  State state = State::FromJson(nlohmann::ordered_json{{"k", {{"default", "v"}}}});
  PreTurnRequest req;
  req.decision_input = DecisionInput::FromParts(
      {DecisionInputPart::Text("first line"),
       DecisionInputPart::Text("second line")});
  req.state = &state;
  req.conversation = conv;
  req.turn_id = "turn-42";

  PreTurnResult res = RunAccelerator(PreTurnAccelerator(std::move(cfg)), req);
  EXPECT_EQ(seen_query_text, "first line\nsecond line");
  EXPECT_EQ(seen_turn_id, "turn-42");
  EXPECT_TRUE(seen_state_non_null);
  EXPECT_TRUE(res.decision_invoked);
  EXPECT_EQ(backend->call_count(), 1);
  ASSERT_EQ(res.candidate_recalls.size(), 1u);
  EXPECT_EQ(res.candidate_recalls[0].rule_id, "dynamic_skills");
  EXPECT_EQ(res.candidate_recalls[0].recalled_count, 2u);
  EXPECT_FALSE(res.candidate_recalls[0].degraded);
  EXPECT_GE(res.candidate_recalls[0].latency_ms, 0.0);
  EXPECT_TRUE(res.candidate_recalls[0].status.ok());
  EXPECT_EQ(res.injected_warmup_count, 1u);
  EXPECT_EQ(load_tool->invoke_count(), 1);
  EXPECT_EQ(captured_tool_args, R"({"id":"skill_b"})");
  ASSERT_EQ(res.warmups.size(), 1u);
  EXPECT_EQ(res.warmups[0].outcome, WarmupStatus::kExecutedAndInjected);
  EXPECT_EQ(res.warmups[0].candidate_key, "skill_b");
}

TEST(WarmupCandidateRecallTest, CandidateMergeOrderAndClosedSetCap) {
  State state = State::FromJson(nlohmann::ordered_json{
      {"items",
       {{"default", nlohmann::ordered_json::array({
                        {{"id", "k_async"}, {"description", "from_state_json"}},
                        {{"id", "k_state_json"}, {"description", "from_state_json"}},
                    })}}}});
  ToolWarmupRule rule;
  rule.id = "merge_order";
  rule.instructions = "Pick one.";
  rule.tool_name = "fetch_item";
  rule.static_candidates = {{.key = "k_static", .description = "from_static"}};
  rule.state_json_source = StateJsonCandidateSource{
      .array_path = "items", .key_field = "id", .description_field = "description"};
  rule.state_extractor = [](const State&) {
    return std::vector<WarmupCandidate>{
        {.key = "k_state_json", .description = "from_extractor"},
        {.key = "k_extractor", .description = "from_extractor"}};
  };
  std::vector<WarmupCandidate> async_recalled = {
      {.key = "k_static", .description = "from_async_dup"},
      {.key = "k_async", .description = "from_async"}};

  auto merged = CollectRuleCandidates(rule, &state, &async_recalled);
  ASSERT_EQ(merged.size(), 4u);
  EXPECT_EQ(merged[0].key, "k_static");
  EXPECT_EQ(merged[0].description, "from_static");
  EXPECT_EQ(merged[1].key, "k_async");
  EXPECT_EQ(merged[1].description, "from_async");
  EXPECT_EQ(merged[2].key, "k_state_json");
  EXPECT_EQ(merged[2].description, "from_state_json");
  EXPECT_EQ(merged[3].key, "k_extractor");
  EXPECT_EQ(merged[3].description, "from_extractor");

  // Verify 254+1("none") closed-set ceiling.
  std::vector<WarmupCandidate> huge_recalled;
  huge_recalled.reserve(300);
  for (int i = 0; i < 300; ++i) {
    huge_recalled.push_back({.key = "item_" + std::to_string(i), .description = "desc"});
  }
  ToolWarmupRule cap_rule;
  cap_rule.id = "cap_rule";
  cap_rule.instructions = "Pick one.";
  EXPECT_EQ(CollectRuleCandidates(cap_rule, nullptr, &huge_recalled).size(), 254u);
}

TEST(WarmupCandidateRecallTest, ZeroRecalledCandidatesOmitsOnlyEmptyRule) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest req, const CancelToken&) -> asio::awaitable<DecisionResult> {
        EXPECT_FALSE(req.questions.contains("empty_rule"));
        EXPECT_TRUE(req.questions.contains("non_empty_rule"));
        co_return MakeChoiceResult("non_empty_rule", "none");
      });

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.warmup_rules.push_back(MakeAsyncRule("empty_rule", MakeEmptyResolver()));
  ToolWarmupRule non_empty_rule;
  non_empty_rule.id = "non_empty_rule";
  non_empty_rule.instructions = "Select static item.";
  non_empty_rule.static_candidates = {
      WarmupCandidate{.key = "s1", .description = "static 1"},
  };
  cfg.warmup_rules.push_back(std::move(non_empty_rule));

  PreTurnResult res = RunText(PreTurnAccelerator(std::move(cfg)), "hello");
  EXPECT_TRUE(res.decision_invoked);
  EXPECT_EQ(backend->call_count(), 1);
  ASSERT_EQ(res.candidate_recalls.size(), 1u);
  EXPECT_EQ(res.candidate_recalls[0].rule_id, "empty_rule");
  EXPECT_EQ(res.candidate_recalls[0].recalled_count, 0u);
  EXPECT_FALSE(res.candidate_recalls[0].degraded);
  EXPECT_TRUE(res.candidate_recalls[0].status.ok());
}

TEST(WarmupCandidateRecallTest,
     SkipsEvaluateWhenRouteLockedAndAllWarmupRecallsEmpty) {
  auto backend = MakeNeverCalledBackend(
      "Evaluate should not be called when 0 questions");
  auto catalog = std::make_shared<ModelCatalog>();
  ASSERT_TRUE(catalog->RegisterAll({{.name = "gemini-2.5-pro",
                                     .family = "gemini",
                                     .supports_vision = true}})
                  .ok());

  ModelRouteRule route;
  route.id = "model_route";
  route.instructions = "Score complexity.";
  route.score_levels = {"simple", "complex"};
  route.skip_when_user_locked = true;

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.model_catalog = catalog;
  cfg.model_route_rule = std::move(route);
  cfg.warmup_rules.push_back(MakeAsyncRule("empty_rule", MakeEmptyResolver()));

  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("locked model turn");
  req.user_locked_model = "gemini-2.5-pro";
  req.default_model = "gemini-2.5-pro";

  PreTurnResult res = RunAccelerator(PreTurnAccelerator(std::move(cfg)), req);
  EXPECT_FALSE(res.decision_invoked);
  EXPECT_EQ(backend->call_count(), 0);
  EXPECT_FALSE(res.decision_result.degraded);
  EXPECT_EQ(res.model_resolution.effective_model, "gemini-2.5-pro");
  ASSERT_EQ(res.candidate_recalls.size(), 1u);
  EXPECT_EQ(res.candidate_recalls[0].recalled_count, 0u);
  EXPECT_FALSE(res.candidate_recalls[0].degraded);
}

TEST(WarmupCandidateRecallTest, TimeoutFailOpenFallsBackToStateJsonSource) {
  State fallback_state = MakeFallbackState();
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest req,
         const CancelToken&) -> asio::awaitable<DecisionResult> {
        EXPECT_TRUE(req.questions.contains("timeout_rule"));
        const auto* cq = std::get_if<ChoiceQuestion>(
            &req.questions.at("timeout_rule").payload);
        EXPECT_NE(cq, nullptr);
        if (cq != nullptr) {
          EXPECT_TRUE(cq->options.contains("fb_1"));
          EXPECT_FALSE(cq->options.contains("late_item"));
        }
        co_return MakeChoiceResult("timeout_rule", "fb_1");
      });

  auto tool = std::make_shared<AsyncFakeTool>(
      "fetch_fallback",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return std::string(R"({"ok":true})");
      });

  // Resolver ignores CancelToken and returns late ok() candidates after expiry;
  // deadline enforcement must still classify it as DeadlineExceeded and drop
  // the late candidates.
  ToolWarmupRule rule = MakeAsyncRule(
      "timeout_rule",
      [](const AsyncCandidateResolverContext&,
         const CancelToken&) -> RecallAwaitable {
        auto exec = co_await asio::this_coro::executor;
        asio::steady_timer timer(exec, 60ms);
        co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
        co_return std::vector<WarmupCandidate>{
            {.key = "late_item", .description = "should be dropped"},
        };
      },
      25ms);
  rule.tool = tool;
  rule.state_json_source = MakeFallbackSource();

  PreTurnResult res = RunText(
      MakeSingleRuleAccelerator(backend, std::move(rule)), "need fallback",
      &fallback_state);
  ASSERT_EQ(res.candidate_recalls.size(), 1u);
  EXPECT_TRUE(res.candidate_recalls[0].degraded);
  EXPECT_TRUE(absl::IsDeadlineExceeded(res.candidate_recalls[0].status));
  EXPECT_EQ(res.candidate_recalls[0].recalled_count, 0u);
  EXPECT_TRUE(res.decision_invoked);
  EXPECT_EQ(tool->invoke_count(), 1);
}

TEST(WarmupCandidateRecallTest, NonOkStatusFailOpenOmitsRuleWithoutFallback) {
  auto backend = MakeNeverCalledBackend(
      "Evaluate should be skipped when no fallback exists");

  ToolWarmupRule rule = MakeAsyncRule(
      "err_rule",
      [](const AsyncCandidateResolverContext&,
         const CancelToken&) -> RecallAwaitable {
        co_return absl::UnavailableError("search backend down");
      });

  PreTurnResult res =
      RunText(MakeSingleRuleAccelerator(backend, std::move(rule)), "hello");
  ASSERT_EQ(res.candidate_recalls.size(), 1u);
  EXPECT_TRUE(res.candidate_recalls[0].degraded);
  EXPECT_TRUE(absl::IsUnavailable(res.candidate_recalls[0].status));
  EXPECT_FALSE(res.decision_invoked);
  EXPECT_EQ(backend->call_count(), 0);
}

TEST(WarmupCandidateRecallTest, ThrowingResolverFailOpenFallsBackToStateJson) {
  State fallback_state = MakeFallbackState();
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest req, const CancelToken&) -> asio::awaitable<DecisionResult> {
        EXPECT_TRUE(req.questions.contains("throw_rule"));
        co_return MakeChoiceResult("throw_rule", "none");
      });

  ToolWarmupRule rule = MakeAsyncRule(
      "throw_rule",
      [](const AsyncCandidateResolverContext&,
         const CancelToken&) -> RecallAwaitable {
        throw std::runtime_error("resolver boom");
        co_return std::vector<WarmupCandidate>{};
      });
  rule.state_json_source = MakeFallbackSource();

  PreTurnResult res = RunText(
      MakeSingleRuleAccelerator(backend, std::move(rule)), "hello",
      &fallback_state);
  ASSERT_EQ(res.candidate_recalls.size(), 1u);
  EXPECT_TRUE(res.candidate_recalls[0].degraded);
  EXPECT_TRUE(absl::IsInternal(res.candidate_recalls[0].status));
  EXPECT_TRUE(res.decision_invoked);
}

TEST(WarmupCandidateRecallTest, NonPositiveTimeoutDisablesPerRuleTimer) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest req, const CancelToken&) -> asio::awaitable<DecisionResult> {
        EXPECT_TRUE(req.questions.contains("no_timeout_rule"));
        co_return DecisionResult{};
      });

  ToolWarmupRule rule = MakeAsyncRule(
      "no_timeout_rule",
      [](const AsyncCandidateResolverContext&,
         const CancelToken& cancel) -> RecallAwaitable {
        co_await SleepCancellable(15ms, cancel);
        co_return std::vector<WarmupCandidate>{
            {.key = "ok_item", .description = "ok"}};
      },
      0ms);

  PreTurnResult res =
      RunText(MakeSingleRuleAccelerator(backend, std::move(rule)), "hello");
  ASSERT_EQ(res.candidate_recalls.size(), 1u);
  EXPECT_FALSE(res.candidate_recalls[0].degraded);
  EXPECT_EQ(res.candidate_recalls[0].recalled_count, 1u);
  EXPECT_TRUE(res.decision_invoked);
}

TEST(WarmupCandidateRecallTest,
     ConcurrentFanOutWithAttachmentResolverAndIndependentTimeouts) {
  std::atomic<int> in_flight{0};
  std::atomic<int> max_in_flight{0};
  auto track_enter = [&]() {
    int cur = in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
    int prev = max_in_flight.load(std::memory_order_acquire);
    while (cur > prev &&
           !max_in_flight.compare_exchange_weak(prev, cur, std::memory_order_acq_rel)) {}
  };
  auto track_exit = [&]() { in_flight.fetch_sub(1, std::memory_order_acq_rel); };

  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest req, const CancelToken&) -> asio::awaitable<DecisionResult> {
        EXPECT_FALSE(req.questions.contains("rule_fast_timeout"));
        EXPECT_TRUE(req.questions.contains("rule_ok"));
        co_return MakeChoiceResult("rule_ok", "none");
      });

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.warmup_rules.push_back(MakeAsyncRule(
      "rule_fast_timeout",
      [&](const AsyncCandidateResolverContext&,
          const CancelToken& cancel) -> RecallAwaitable {
        track_enter();
        co_await SleepCancellable(400ms, cancel);
        track_exit();
        co_return absl::CancelledError("rule1 cancelled");
      },
      60ms));
  cfg.warmup_rules.push_back(MakeAsyncRule(
      "rule_ok",
      [&](const AsyncCandidateResolverContext&,
          const CancelToken& cancel) -> RecallAwaitable {
        track_enter();
        co_await SleepCancellable(110ms, cancel);
        track_exit();
        co_return std::vector<WarmupCandidate>{
            {.key = "c2", .description = "Candidate 2"}};
      },
      500ms));

  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("parallel fan-out");
  req.attachment_resolver =
      [&](const CancelToken& cancel)
      -> asio::awaitable<absl::StatusOr<AttachmentResolveResult>> {
    track_enter();
    co_await SleepCancellable(130ms, cancel);
    track_exit();
    co_return AttachmentResolveResult{.has_image = true,
                                      .resolved_payload_json = R"({"n":1})"};
  };

  PreTurnResult res = RunAccelerator(PreTurnAccelerator(std::move(cfg)), req);
  EXPECT_EQ(max_in_flight.load(), 3);
  EXPECT_TRUE(res.decision_invoked);
  EXPECT_TRUE(res.has_image);
  ASSERT_TRUE(res.attachment_result.has_value());
  ASSERT_TRUE(res.attachment_result->ok());
  ASSERT_EQ(res.candidate_recalls.size(), 2u);
  EXPECT_EQ(res.candidate_recalls[0].rule_id, "rule_fast_timeout");
  EXPECT_TRUE(res.candidate_recalls[0].degraded);
  EXPECT_TRUE(absl::IsDeadlineExceeded(res.candidate_recalls[0].status));
  EXPECT_EQ(res.candidate_recalls[1].rule_id, "rule_ok");
  EXPECT_FALSE(res.candidate_recalls[1].degraded);
  EXPECT_EQ(res.candidate_recalls[1].recalled_count, 1u);
}

TEST(WarmupCandidateRecallTest, OuterCancelPropagatesToResolversAndSkipsEval) {
  std::atomic<bool> recall_cancelled{false};
  std::atomic<bool> attach_cancelled{false};
  auto backend = MakeNeverCalledBackend(
      "Evaluate should not run after outer cancel");

  ToolWarmupRule rule = MakeAsyncRule(
      "cancellable_rule",
      [&](const AsyncCandidateResolverContext&,
          const CancelToken& cancel) -> RecallAwaitable {
        if (co_await SleepCancellable(5000ms, cancel)) {
          recall_cancelled.store(true, std::memory_order_release);
          co_return absl::CancelledError("cancelled");
        }
        co_return std::vector<WarmupCandidate>{};
      },
      5000ms);

  PreTurnAccelerator accel = MakeSingleRuleAccelerator(backend, std::move(rule));
  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("cancel me");
  req.attachment_resolver =
      [&](const CancelToken& cancel)
      -> asio::awaitable<absl::StatusOr<AttachmentResolveResult>> {
    if (co_await SleepCancellable(5000ms, cancel)) {
      attach_cancelled.store(true, std::memory_order_release);
      co_return absl::CancelledError("attach cancelled");
    }
    co_return AttachmentResolveResult{};
  };

  CancelSource cancel_src;
  runtime::ActorScheduler sched(
      runtime::ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  ASSERT_TRUE(sched.Start().ok());
  auto strand = sched.MakeStrand();
  auto fut = asio::co_spawn(
      strand,
      [&accel, &req, &cancel_src]() -> asio::awaitable<PreTurnResult> {
        auto exec = co_await asio::this_coro::executor;
        auto trigger = std::make_shared<asio::steady_timer>(exec, 25ms);
        trigger->async_wait([trigger, &cancel_src](const asio::error_code& ec) {
          if (!ec) cancel_src.Cancel();
        });
        PreTurnResult res = co_await accel.Run(req, cancel_src.Token());
        trigger->cancel();
        co_return res;
      },
      asio::use_future);

  PreTurnResult res = fut.get();
  sched.Drain();
  EXPECT_TRUE(recall_cancelled.load(std::memory_order_acquire));
  EXPECT_TRUE(attach_cancelled.load(std::memory_order_acquire));
  EXPECT_FALSE(res.decision_invoked);
  EXPECT_EQ(backend->call_count(), 0);
  EXPECT_TRUE(res.decision_result.degraded);
  EXPECT_EQ(res.decision_result.fallback_reason,
            DecisionFallbackReason::kCancelled);
  ASSERT_EQ(res.candidate_recalls.size(), 1u);
  EXPECT_TRUE(res.candidate_recalls[0].degraded);
  EXPECT_TRUE(absl::IsCancelled(res.candidate_recalls[0].status));
}

TEST(WarmupCandidateRecallTest,
     SkipsResolverOnInvalidInputPreCancelOrNullBackendAndSupportsRawJson) {
  std::atomic<int> resolver_calls{0};
  std::string observed_query;
  std::string observed_raw_json;

  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return DecisionResult{};
      });

  auto make_rule = [&]() {
    return MakeAsyncRule(
        "input_check",
        [&](const AsyncCandidateResolverContext& ctx,
            const CancelToken&) -> RecallAwaitable {
          ++resolver_calls;
          observed_query = ctx.query_text;
          observed_raw_json = ctx.decision_input.raw_json;
          co_return std::vector<WarmupCandidate>{};
        });
  };

  PreTurnAccelerator accel = MakeSingleRuleAccelerator(backend, make_rule());

  // Empty text input -> resolver skipped.
  PreTurnResult empty_res = RunText(accel, "");
  EXPECT_EQ(resolver_calls.load(), 0);
  EXPECT_TRUE(empty_res.candidate_recalls.empty());
  EXPECT_FALSE(empty_res.decision_invoked);

  // Pre-cancelled token -> resolver skipped.
  CancelSource cancelled;
  cancelled.Cancel();
  PreTurnResult cancel_res = RunText(accel, "hello", nullptr, cancelled.Token());
  EXPECT_EQ(resolver_calls.load(), 0);
  EXPECT_TRUE(cancel_res.candidate_recalls.empty());
  EXPECT_FALSE(cancel_res.decision_invoked);

  // Null decision_backend -> resolver skipped (avoids wasted external I/O).
  PreTurnResult null_be_res =
      RunText(MakeSingleRuleAccelerator(nullptr, make_rule()), "hello");
  EXPECT_EQ(resolver_calls.load(), 0);
  EXPECT_TRUE(null_be_res.candidate_recalls.empty());
  EXPECT_FALSE(null_be_res.decision_invoked);

  // Raw JSON input -> resolver called with empty query_text and raw_json intact.
  PreTurnRequest raw_req;
  raw_req.decision_input = DecisionInput::FromJson(R"({"event":"ping"})");
  PreTurnResult raw_res = RunAccelerator(accel, raw_req);
  EXPECT_EQ(resolver_calls.load(), 1);
  EXPECT_TRUE(observed_query.empty());
  EXPECT_EQ(observed_raw_json, R"({"event":"ping"})");
  ASSERT_EQ(raw_res.candidate_recalls.size(), 1u);
  EXPECT_FALSE(raw_res.candidate_recalls[0].degraded);
}

}  // namespace
}  // namespace agentflow::accelerator
