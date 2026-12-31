// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/accelerator/tool_candidate_source_test.cc
#include "agentflow/accelerator/pre_turn_accelerator.h"
#include "agentflow/accelerator/warmup_candidate_recall.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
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
#include "agentflow/core/event.h"
#include "agentflow/inference/chat_backend.h"
#include "agentflow/inference/decision_backend.h"
#include "agentflow/runtime/actor_scheduler.h"
#include "agentflow/tools/tool.h"
#include "agentflow/tools/tool_registry.h"
#include "tests/support/fake_chat_backend.h"

namespace agentflow::accelerator {
namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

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
      : schema_{std::move(name), "fake tool", R"({"type":"object"})"},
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

class CountingEventEmitter : public EventEmitter {
 public:
  void Emit(proto::TraceEvent) override { ++count_; }
  int count() const { return count_.load(); }

 private:
  std::atomic<int> count_{0};
};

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

TEST(ToolCandidateSourceTest,
     McpEnvelopeRecallWithSelectOnlyMultiSelectPreservesMetadataNoInjection) {
  std::string captured_args;
  auto search_tool = std::make_shared<AsyncFakeTool>(
      "search_skills",
      [&](std::string_view args_json, std::string_view,
          const CancelToken&) -> asio::awaitable<std::string> {
        captured_args = std::string(args_json);
        const json inner{
            {"skills",
             json::array({
                 {{"slug", "skill-alpha"},
                  {"description", "Alpha skill"},
                  {"index_line", "- skill-alpha: Alpha skill"}},
                 {{"slug", "skill-beta"},
                  {"description", "Beta skill"},
                  {"index_line", "- skill-beta: Beta skill"}},
                 {{"slug", "skill-gamma"},
                  {"description", "Gamma skill"},
                  {"index_line", "- skill-gamma: Gamma skill"}},
             })},
        };
        const json mcp_envelope{
            {"content",
             json::array({{{"type", "text"}, {"text", inner.dump()}}})},
        };
        co_return mcp_envelope.dump();
      });

  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest req,
         const CancelToken&) -> asio::awaitable<DecisionResult> {
        EXPECT_TRUE(req.questions.contains("skill_select"));
        const auto* cq = std::get_if<ChoiceQuestion>(
            &req.questions.at("skill_select").payload);
        EXPECT_NE(cq, nullptr);
        if (cq != nullptr) {
          EXPECT_TRUE(cq->options.contains("skill-alpha"));
          EXPECT_TRUE(cq->options.contains("skill-beta"));
          EXPECT_TRUE(cq->options.contains("skill-gamma"));
          EXPECT_TRUE(cq->options.contains("none"));
        }
        DecisionResult res;
        res.answers.emplace(
            "skill_select",
            DecisionAnswer{ChoiceAnswer{
                .choice = "skill-beta",
                .confidence = 0.91,
                .probabilities = {{"skill-beta", 0.85},
                                  {"skill-gamma", 0.78},
                                  {"skill-alpha", 0.20},
                                  {"none", 0.05}},
            }});
        co_return res;
      });

  ToolWarmupRule rule;
  rule.id = "skill_select";
  rule.instructions = "Select relevant skills for the user request.";
  rule.action = WarmupAction::kSelectOnly;
  rule.max_selected = 3;
  rule.min_confidence = 0.70;
  rule.min_probability = 0.70;
  rule.tool_candidate_source = ToolCandidateSource{
      .tool_name = "search_skills",
      .top_k = 12,
      .extra_args_json = R"({"scope":"user"})",
  };

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.is_read_only_tool = [](std::string_view name) {
    return name == "search_skills";
  };
  cfg.warmup_rules.push_back(std::move(rule));
  ASSERT_TRUE(PreTurnAccelerator::ValidateConfig(cfg).ok());

  PreTurnAccelerator accel(std::move(cfg));

  auto chat_backend =
      std::make_shared<testing::FakeChatBackend>(std::vector<std::string>{});
  auto conv = chat_backend->CreateConversation(ChatConversationOptions{});
  CountingEventEmitter emitter;
  int hook_calls = 0;

  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("build a report");
  req.conversation = conv;
  req.extra_tools.push_back(search_tool);
  req.event_emitter = &emitter;
  req.tool_hooks.on_tool_call = [&](const WarmupToolCallEvent&) {
    ++hook_calls;
  };
  req.tool_hooks.on_tool_return = [&](const WarmupToolReturnEvent&) {
    ++hook_calls;
  };

  PreTurnResult res = RunAccelerator(accel, req);

  EXPECT_EQ(search_tool->invoke_count(), 1);
  const json parsed_args = json::parse(captured_args);
  EXPECT_EQ(parsed_args["query"], "build a report");
  EXPECT_EQ(parsed_args["limit"], 12);
  EXPECT_EQ(parsed_args["scope"], "user");

  ASSERT_EQ(res.candidate_recalls.size(), 1u);
  EXPECT_EQ(res.candidate_recalls[0].rule_id, "skill_select");
  EXPECT_EQ(res.candidate_recalls[0].recalled_count, 3u);
  EXPECT_FALSE(res.candidate_recalls[0].degraded);
  EXPECT_TRUE(res.candidate_recalls[0].status.ok());

  // kSelectOnly: selected candidates populated with metadata, zero tool exec
  // or synthetic ToolExchange injection, and zero user-visible tool hooks.
  ASSERT_EQ(res.selected_candidates.size(), 2u);
  EXPECT_EQ(res.selected_candidates[0].rule_id, "skill_select");
  EXPECT_EQ(res.selected_candidates[0].candidate.key, "skill-beta");
  EXPECT_EQ(res.selected_candidates[0].candidate.metadata,
            "- skill-beta: Beta skill");
  EXPECT_DOUBLE_EQ(res.selected_candidates[0].probability, 0.85);
  EXPECT_EQ(res.selected_candidates[1].candidate.key, "skill-gamma");
  EXPECT_EQ(res.selected_candidates[1].candidate.metadata,
            "- skill-gamma: Gamma skill");
  EXPECT_DOUBLE_EQ(res.selected_candidates[1].probability, 0.78);

  EXPECT_TRUE(res.warmups.empty());
  EXPECT_EQ(res.injected_warmup_count, 0u);
  EXPECT_TRUE(chat_backend->last_conversation()->synthetic_exchanges().empty());
  EXPECT_EQ(hook_calls, 0);
  EXPECT_EQ(emitter.count(), 0);
}

TEST(ToolCandidateSourceTest, ParseStructuredContentAndMcpErrorEnvelopes) {
  ToolCandidateSource src;
  src.tool_name = "search_skills";
  src.top_k = 2;

  // structuredContent envelope with top_k truncation.
  const std::string sc_json = R"({
    "structuredContent": {
      "skills": [
        {"slug": "s1", "description": "d1", "index_line": "line1"},
        {"slug": "s2", "description": "d2", "index_line": "line2"},
        {"slug": "s3", "description": "d3", "index_line": "line3"}
      ]
    }
  })";
  auto parsed = ParseToolCandidateResponse(sc_json, src);
  ASSERT_TRUE(parsed.ok());
  ASSERT_EQ(parsed->size(), 2u);
  EXPECT_EQ((*parsed)[0].key, "s1");
  EXPECT_EQ((*parsed)[0].metadata, "line1");
  EXPECT_EQ((*parsed)[1].key, "s2");
  EXPECT_EQ((*parsed)[1].metadata, "line2");

  // MCP isError: true envelope -> fail-open error status.
  auto err_res = ParseToolCandidateResponse(
      R"({"isError": true, "content": [{"type": "text", "text": "boom"}]})",
      src);
  EXPECT_FALSE(err_res.ok());
  EXPECT_TRUE(absl::IsInternal(err_res.status()));

  // Malformed JSON -> InvalidArgumentError.
  auto bad_json = ParseToolCandidateResponse("not json", src);
  EXPECT_FALSE(bad_json.ok());
  EXPECT_TRUE(absl::IsInvalidArgument(bad_json.status()));

  // Non-text MCP content item before text item, plus inner isError detection.
  const std::string mixed_content = R"({
    "content": [
      {"type": "image", "data": "base64"},
      {"type": "text", "text": "{\"skills\":[{\"slug\":\"s1\",\"description\":\"d1\",\"args\":{\"a\":1}},{\"slug\":\"s2\",\"description\":\"d2\"}]}"}
    ]
  })";
  ToolCandidateSource args_src;
  args_src.tool_name = "search_skills";
  args_src.top_k = 0;  // unlimited
  args_src.args_field = "args";
  args_src.args_key_param = "slug";
  auto mixed_res = ParseToolCandidateResponse(mixed_content, args_src);
  ASSERT_TRUE(mixed_res.ok());
  ASSERT_EQ(mixed_res->size(), 2u);
  EXPECT_EQ((*mixed_res)[0].args_json, R"({"a":1})");
  EXPECT_EQ((*mixed_res)[1].args_json, R"({"slug":"s2"})");

  const std::string inner_err = R"({
    "content": [
      {"type": "text", "text": "{\"isError\":true,\"error\":\"inner failure\"}"}
    ]
  })";
  auto inner_err_res = ParseToolCandidateResponse(inner_err, src);
  EXPECT_FALSE(inner_err_res.ok());
  EXPECT_TRUE(absl::IsInternal(inner_err_res.status()));
}

TEST(ToolCandidateSourceTest,
     SelectOnlySkipsBothCascadeToolsAndDependentRules) {
  auto downstream_tool = std::make_shared<AsyncFakeTool>(
      "downstream_fetch",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        ADD_FAILURE() << "Downstream tool must not execute for kSelectOnly";
        co_return std::string(R"({"ok":true})");
      });

  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest,
         const CancelToken&) -> asio::awaitable<DecisionResult> {
        DecisionResult res;
        res.answers.emplace(
            "upstream_select",
            DecisionAnswer{ChoiceAnswer{
                .choice = "item-1",
                .confidence = 0.95,
                .probabilities = {{"item-1", 0.92}, {"none", 0.08}},
            }});
        co_return res;
      });

  ToolWarmupRule upstream;
  upstream.id = "upstream_select";
  upstream.instructions = "Pick item.";
  upstream.action = WarmupAction::kSelectOnly;
  upstream.static_candidates = {
      WarmupCandidate{.key = "item-1",
                      .description = "First item",
                      .metadata = "meta-1"},
  };
  upstream.cascade_tools.push_back(CascadeToolSpec{
      .tool = downstream_tool,
      .tool_name = "downstream_fetch",
      .args_from_upstream_key_param = "id",
  });

  ToolWarmupRule dependent;
  dependent.id = "dep_rule";
  dependent.depends_on = "upstream_select";
  dependent.tool = downstream_tool;
  dependent.tool_name = "downstream_fetch";
  dependent.args_from_upstream_key_param = "id";

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.warmup_rules.push_back(std::move(upstream));
  cfg.warmup_rules.push_back(std::move(dependent));
  ASSERT_TRUE(PreTurnAccelerator::ValidateConfig(cfg).ok());

  PreTurnAccelerator accel(std::move(cfg));
  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("select item 1");
  PreTurnResult res = RunAccelerator(accel, req);

  EXPECT_EQ(downstream_tool->invoke_count(), 0);
  EXPECT_TRUE(res.warmups.empty());
  ASSERT_EQ(res.selected_candidates.size(), 1u);
  EXPECT_EQ(res.selected_candidates[0].candidate.key, "item-1");
  EXPECT_EQ(res.selected_candidates[0].candidate.metadata, "meta-1");
}

TEST(ToolCandidateSourceTest, NonReadOnlyToolIsBlockedFailOpen) {
  auto write_tool = std::make_shared<AsyncFakeTool>(
      "mutate_items",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        ADD_FAILURE() << "Non-read-only tool must never be invoked";
        co_return std::string(R"({"skills":[]})");
      });

  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest,
         const CancelToken&) -> asio::awaitable<DecisionResult> {
        ADD_FAILURE() << "Evaluate should be skipped when no candidates remain";
        co_return DecisionResult{};
      });

  ToolWarmupRule rule;
  rule.id = "blocked_rule";
  rule.instructions = "Pick item.";
  rule.action = WarmupAction::kSelectOnly;
  rule.tool_candidate_source = ToolCandidateSource{.tool_name = "mutate_items"};

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.is_read_only_tool = [](std::string_view name) {
    return name == "search_skills";
  };
  cfg.warmup_rules.push_back(std::move(rule));

  PreTurnAccelerator accel(std::move(cfg));
  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("hello");
  req.extra_tools.push_back(write_tool);

  PreTurnResult res = RunAccelerator(accel, req);
  EXPECT_EQ(write_tool->invoke_count(), 0);
  EXPECT_EQ(backend->call_count(), 0);
  EXPECT_FALSE(res.decision_invoked);
  ASSERT_EQ(res.candidate_recalls.size(), 1u);
  EXPECT_TRUE(res.candidate_recalls[0].degraded);
  EXPECT_TRUE(absl::IsPermissionDenied(res.candidate_recalls[0].status));
}

TEST(ToolCandidateSourceTest, ZeroCandidatesOmitsQuestionAndEmptyQuerySkips) {
  auto empty_tool = std::make_shared<AsyncFakeTool>(
      "search_skills",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return std::string(R"({"skills":[]})");
      });

  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest,
         const CancelToken&) -> asio::awaitable<DecisionResult> {
        ADD_FAILURE() << "Evaluate must be skipped when 0 questions exist";
        co_return DecisionResult{};
      });

  ToolWarmupRule rule;
  rule.id = "zero_skill";
  rule.instructions = "Select skills.";
  rule.action = WarmupAction::kSelectOnly;
  rule.tool_candidate_source =
      ToolCandidateSource{.tool_name = "search_skills"};

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.warmup_rules.push_back(std::move(rule));

  PreTurnAccelerator accel(std::move(cfg));

  // Subcase A: tool returns 0 candidates -> omit question & skip Evaluate.
  {
    PreTurnRequest req;
    req.decision_input = DecisionInput::FromText("unrelated query");
    req.extra_tools.push_back(empty_tool);

    PreTurnResult res = RunAccelerator(accel, req);
    EXPECT_EQ(empty_tool->invoke_count(), 1);
    EXPECT_FALSE(res.decision_invoked);
    EXPECT_EQ(backend->call_count(), 0);
    ASSERT_EQ(res.candidate_recalls.size(), 1u);
    EXPECT_EQ(res.candidate_recalls[0].recalled_count, 0u);
    EXPECT_FALSE(res.candidate_recalls[0].degraded);
    EXPECT_TRUE(res.candidate_recalls[0].status.ok());
  }

  // Subcase B: raw_json input yields empty query_text -> skip tool recall.
  {
    PreTurnRequest req;
    req.decision_input = DecisionInput::FromJson(R"({"event":"tick"})");
    req.extra_tools.push_back(empty_tool);

    PreTurnResult res = RunAccelerator(accel, req);
    EXPECT_EQ(empty_tool->invoke_count(), 1);  // unchanged
    EXPECT_TRUE(res.candidate_recalls.empty());
    EXPECT_FALSE(res.decision_invoked);
  }
}

TEST(ToolCandidateSourceTest,
     TimeoutErrorAndExceptionFailOpenConcurrentlyWithAttachmentResolver) {
  std::atomic<int> in_flight{0};
  std::atomic<int> max_in_flight{0};
  auto track_enter = [&]() {
    int cur = in_flight.fetch_add(1, std::memory_order_acq_rel) + 1;
    int prev = max_in_flight.load(std::memory_order_acquire);
    while (cur > prev &&
           !max_in_flight.compare_exchange_weak(prev, cur,
                                                std::memory_order_acq_rel)) {
    }
  };
  auto track_exit = [&]() {
    in_flight.fetch_sub(1, std::memory_order_acq_rel);
  };

  auto slow_tool = std::make_shared<AsyncFakeTool>(
      "slow_search",
      [&](std::string_view, std::string_view,
          const CancelToken& cancel) -> asio::awaitable<std::string> {
        track_enter();
        co_await SleepCancellable(500ms, cancel);
        track_exit();
        co_return std::string(R"({"skills":[]})");
      });

  auto throwing_tool = std::make_shared<AsyncFakeTool>(
      "boom_search",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        throw std::runtime_error("mcp transport crash");
        co_return std::string{};
      });

  auto mcp_err_tool = std::make_shared<AsyncFakeTool>(
      "err_search",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return std::string(R"({"isError":true,"error":"index offline"})");
      });

  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest,
         const CancelToken&) -> asio::awaitable<DecisionResult> {
        ADD_FAILURE() << "Evaluate should be skipped when all recalls fail";
        co_return DecisionResult{};
      });

  ToolWarmupRule r_timeout;
  r_timeout.id = "r_timeout";
  r_timeout.instructions = "Pick.";
  r_timeout.action = WarmupAction::kSelectOnly;
  r_timeout.candidate_resolve_timeout = 50ms;
  r_timeout.tool_candidate_source =
      ToolCandidateSource{.tool_name = "slow_search"};

  ToolWarmupRule r_throw;
  r_throw.id = "r_throw";
  r_throw.instructions = "Pick.";
  r_throw.action = WarmupAction::kSelectOnly;
  r_throw.tool_candidate_source =
      ToolCandidateSource{.tool_name = "boom_search"};

  ToolWarmupRule r_err;
  r_err.id = "r_err";
  r_err.instructions = "Pick.";
  r_err.action = WarmupAction::kSelectOnly;
  r_err.tool_candidate_source = ToolCandidateSource{.tool_name = "err_search"};

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.warmup_rules.push_back(std::move(r_timeout));
  cfg.warmup_rules.push_back(std::move(r_throw));
  cfg.warmup_rules.push_back(std::move(r_err));

  PreTurnAccelerator accel(std::move(cfg));
  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("concurrent fail-open");
  req.extra_tools = {slow_tool, throwing_tool, mcp_err_tool};
  req.attachment_resolver =
      [&](const CancelToken& cancel)
      -> asio::awaitable<absl::StatusOr<AttachmentResolveResult>> {
    track_enter();
    co_await SleepCancellable(90ms, cancel);
    track_exit();
    co_return AttachmentResolveResult{.has_image = true};
  };

  PreTurnResult res = RunAccelerator(accel, req);
  EXPECT_EQ(max_in_flight.load(), 2);
  EXPECT_TRUE(res.has_image);
  ASSERT_TRUE(res.attachment_result.has_value());
  EXPECT_TRUE(res.attachment_result->ok());
  EXPECT_FALSE(res.decision_invoked);

  ASSERT_EQ(res.candidate_recalls.size(), 3u);
  EXPECT_TRUE(res.candidate_recalls[0].degraded);
  EXPECT_TRUE(absl::IsDeadlineExceeded(res.candidate_recalls[0].status));
  EXPECT_TRUE(res.candidate_recalls[1].degraded);
  EXPECT_TRUE(absl::IsInternal(res.candidate_recalls[1].status));
  EXPECT_TRUE(res.candidate_recalls[2].degraded);
  EXPECT_TRUE(absl::IsInternal(res.candidate_recalls[2].status));
}

}  // namespace
}  // namespace agentflow::accelerator
