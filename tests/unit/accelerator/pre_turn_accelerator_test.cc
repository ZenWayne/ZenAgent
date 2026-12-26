// tests/unit/accelerator/pre_turn_accelerator_test.cc
#include "agentflow/accelerator/pre_turn_accelerator.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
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
#include "agentflow/core/event.h"
#include "agentflow/core/state.h"
#include "agentflow/inference/chat_backend.h"
#include "agentflow/inference/decision_backend.h"
#include "agentflow/inference/model_catalog.h"
#include "agentflow/runtime/actor_scheduler.h"
#include "agentflow/skills/skill_library.h"
#include "agentflow/skills/skill_tools.h"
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

class RecordingEventEmitter : public EventEmitter {
 public:
  void Emit(proto::TraceEvent ev) override { events_.push_back(std::move(ev)); }
  const std::vector<proto::TraceEvent>& events() const { return events_; }

 private:
  std::vector<proto::TraceEvent> events_;
};

class UnsupportedSyntheticConversation : public IConversation {
 public:
  asio::awaitable<absl::StatusOr<std::string>> SendAsync(
      std::string, const TokenSink&, const CancelToken&) override {
    co_return std::string(R"({"role":"assistant","content":[]})");
  }
  void Cancel() override {}
  bool SupportsSyntheticToolExchange() const override { return false; }
};

class FailingInjectConversation : public IConversation {
 public:
  asio::awaitable<absl::StatusOr<std::string>> SendAsync(
      std::string, const TokenSink&, const CancelToken&) override {
    co_return std::string(R"({"role":"assistant","content":[]})");
  }
  void Cancel() override {}
  bool SupportsSyntheticToolExchange() const override { return true; }
  absl::Status InjectSyntheticToolExchange(std::string_view, std::string_view,
                                           std::string_view,
                                           std::string_view) override {
    return absl::InternalError("inject failed");
  }
};

std::shared_ptr<ModelCatalog> BuildSampleCatalog() {
  auto catalog = std::make_shared<ModelCatalog>();
  EXPECT_TRUE(catalog
                  ->RegisterAll({
                      ModelEntry{.name = "deepseek-chat",
                                 .family = "deepseek",
                                 .supports_vision = false,
                                 .vision_fallback = "deepseek-vl"},
                      ModelEntry{.name = "deepseek-reasoner",
                                 .family = "deepseek",
                                 .supports_vision = false,
                                 .vision_fallback = "deepseek-vl"},
                      ModelEntry{.name = "deepseek-vl",
                                 .family = "deepseek",
                                 .supports_vision = true},
                      ModelEntry{.name = "gemini-2.5-flash",
                                 .family = "gemini",
                                 .supports_vision = true},
                      ModelEntry{.name = "gemini-2.5-pro",
                                 .family = "gemini",
                                 .supports_vision = true},
                      ModelEntry{.name = "text-only-solo",
                                 .family = "solo",
                                 .supports_vision = false},
                  })
                  .ok());
  return catalog;
}

PreTurnResult RunAccelerator(const PreTurnAccelerator& accel,
                             const PreTurnRequest& req,
                             const CancelToken& cancel = {}) {
  runtime::ActorScheduler scheduler(
      runtime::ActorSchedulerOptions{.io_threads = 2, .blocking_threads = 1});
  EXPECT_TRUE(scheduler.Start().ok());
  auto strand = scheduler.MakeStrand();
  auto fut = asio::co_spawn(
      strand,
      [&]() -> asio::awaitable<PreTurnResult> {
        co_return co_await accel.Run(req, cancel);
      },
      asio::use_future);
  PreTurnResult out = fut.get();
  scheduler.Drain();
  return out;
}

TEST(PreTurnAcceleratorTest,
     SingleMergedDecisionCallAndConcurrentAttachmentFanOutWithVisionFallback) {
  std::atomic<int> in_flight{0};
  std::atomic<int> max_in_flight{0};

  auto record_enter = [&]() {
    const int cur = in_flight.fetch_add(1) + 1;
    int prev = max_in_flight.load();
    while (cur > prev && !max_in_flight.compare_exchange_weak(prev, cur)) {
    }
  };

  auto decision_backend = std::make_shared<FakeDecisionBackend>(
      [&](DecisionRequest req,
          const CancelToken&) -> asio::awaitable<DecisionResult> {
        record_enter();
        auto exec = co_await asio::this_coro::executor;
        asio::steady_timer timer(exec, 35ms);
        co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
        in_flight.fetch_sub(1);

        DecisionResult res;
        res.model = "gemini-decision-1";
        res.answers.emplace(
            "complexity_route",
            DecisionAnswer{.payload = ScoreAnswer{.score = 2.6,
                                                  .confidence = 0.92}});
        res.answers.emplace(
            "prefetch_ctx",
            DecisionAnswer{.payload = NoulAnswer{.probability = 0.88,
                                                 .confidence = 0.91}});
        res.answers.emplace(
            "skill_warmup",
            DecisionAnswer{.payload = ChoiceAnswer{
                               .choice = "none",
                               .confidence = 0.90,
                               .probabilities = {{"none", 0.90},
                                                 {"alpha", 0.10}}}});
        (void)req;
        co_return res;
      });

  auto ctx_tool = std::make_shared<AsyncFakeTool>(
      "get_context",
      [](std::string_view args, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return json{{"echo", json::parse(args)}, {"ready", true}}.dump();
      });

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = decision_backend;
  cfg.model_catalog = BuildSampleCatalog();
  cfg.model_route_rule = ModelRouteRule{
      .id = "complexity_route",
      .mode = ModelRouteMode::kScore,
      .instructions = "Score task reasoning complexity.",
      .min_confidence = 0.70,
      .score_levels = {"trivial", "moderate", "complex", "deep"},
      .score_bands =
          {
              {.min_score = 0.0, .model = "deepseek-chat"},
              {.min_score = 2.0, .model = "deepseek-reasoner"},
          },
  };

  ToolWarmupRule noul_rule;
  noul_rule.id = "prefetch_ctx";
  noul_rule.instructions = "Should context be prefetched?";
  noul_rule.question_mode = WarmupQuestionMode::kNoul;
  noul_rule.tool = ctx_tool;
  noul_rule.static_candidates = {
      {.key = "ctx",
       .description = "Fetch session context snapshot",
       .args_json = R"({"scope":"summary"})"},
  };
  cfg.warmup_rules.push_back(std::move(noul_rule));

  ToolWarmupRule choice_rule;
  choice_rule.id = "skill_warmup";
  choice_rule.instructions = "Select skill to preload if relevant.";
  choice_rule.tool_name = "load_skill";
  choice_rule.static_candidates = {
      {.key = "alpha", .description = "Alpha workflow", .args_json = R"({"name":"alpha"})"},
  };
  cfg.warmup_rules.push_back(std::move(choice_rule));

  ASSERT_TRUE(PreTurnAccelerator::ValidateConfig(cfg).ok());
  PreTurnAccelerator accel(std::move(cfg));

  auto conv = std::make_shared<testing::FakeConversation>(
      std::deque<std::string>{}, std::vector<std::string>{});

  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("Analyze this complex chart.");
  req.default_model = "deepseek-chat";
  req.has_image = false;  // Image will be discovered by attachment_resolver!
  req.conversation = conv;
  req.attachment_resolver =
      [&](const CancelToken&) -> asio::awaitable<absl::StatusOr<AttachmentResolveResult>> {
    record_enter();
    auto exec = co_await asio::this_coro::executor;
    asio::steady_timer timer(exec, 35ms);
    co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
    in_flight.fetch_sub(1);
    co_return AttachmentResolveResult{
        .has_image = true,
        .resolved_payload_json = R"({"attachments":["img-1"]})",
    };
  };

  const PreTurnResult res = RunAccelerator(accel, req);

  // Single merged decision call containing all 3 questions.
  EXPECT_EQ(decision_backend->call_count(), 1);
  ASSERT_EQ(decision_backend->last_request().questions.size(), 3u);
  EXPECT_TRUE(decision_backend->last_request().questions.contains("complexity_route"));
  EXPECT_TRUE(decision_backend->last_request().questions.contains("prefetch_ctx"));
  EXPECT_TRUE(decision_backend->last_request().questions.contains("skill_warmup"));

  // Both attachment resolution and decision RPC ran concurrently.
  EXPECT_EQ(max_in_flight.load(), 2);
  ASSERT_TRUE(res.attachment_result.has_value());
  ASSERT_TRUE(res.attachment_result->ok());
  EXPECT_TRUE(res.has_image);

  // Score 2.6 selected "deepseek-reasoner", then attachment has_image=true
  // triggered same-family vision degradation -> "deepseek-vl".
  EXPECT_TRUE(res.route_applied);
  EXPECT_EQ(res.turn_model_override, "deepseek-reasoner");
  EXPECT_EQ(res.model_resolution.base_model, "deepseek-reasoner");
  EXPECT_EQ(res.model_resolution.effective_model, "deepseek-vl");
  EXPECT_EQ(res.model_resolution.source, ModelSelectionSource::kTurnOverride);
  EXPECT_TRUE(res.model_resolution.vision_degraded);
  EXPECT_EQ(res.BuildSendOptions("deepseek-chat").model_override, "deepseek-vl");
  EXPECT_TRUE(res.BuildSendOptions("deepseek-vl").model_override.empty());

  // Noul warmup ran & injected; Choice warmup chose "none" -> 1 injection.
  EXPECT_EQ(res.injected_warmup_count, 1u);
  ASSERT_EQ(conv->synthetic_exchanges().size(), 1u);
  EXPECT_EQ(conv->synthetic_exchanges()[0].tool_name, "get_context");
  EXPECT_EQ(conv->synthetic_exchanges()[0].args_json, R"({"scope":"summary"})");
}

TEST(PreTurnAcceleratorTest, ModelRouteChoiceModeAndUserLockPriority) {
  auto decision_backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        DecisionResult res;
        res.answers.emplace(
            "tier_choice",
            DecisionAnswer{.payload = ChoiceAnswer{
                               .choice = "pro",
                               .confidence = 0.94,
                               .probabilities = {{"flash", 0.06}, {"pro", 0.94}}}});
        co_return res;
      });

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = decision_backend;
  cfg.model_catalog = BuildSampleCatalog();
  cfg.model_route_rule = ModelRouteRule{
      .id = "tier_choice",
      .mode = ModelRouteMode::kChoice,
      .instructions = "Pick model tier.",
      .min_confidence = 0.70,
      .choice_options = {{"flash", "Simple query"}, {"pro", "Hard reasoning"}},
      .choice_to_model = {{"flash", "gemini-2.5-flash"},
                          {"pro", "gemini-2.5-pro"}},
      .min_probability = 0.70,
      .skip_when_user_locked = true,
  };
  PreTurnAccelerator accel(std::move(cfg));

  // Case 1: User locked non-vision model with image -> skips decision RPC,
  // never overrides with System 1 choice, degrades strictly within same family.
  {
    PreTurnRequest req;
    req.decision_input = DecisionInput::FromText("Inspect attached image");
    req.user_locked_model = "deepseek-chat";
    req.default_model = "gemini-2.5-flash";
    req.has_image = true;

    const PreTurnResult res = RunAccelerator(accel, req);
    EXPECT_EQ(decision_backend->call_count(), 0);
    EXPECT_FALSE(res.decision_invoked);
    EXPECT_FALSE(res.route_applied);
    EXPECT_EQ(res.model_resolution.source, ModelSelectionSource::kUserLocked);
    EXPECT_EQ(res.model_resolution.base_model, "deepseek-chat");
    EXPECT_EQ(res.model_resolution.effective_model, "deepseek-vl");
    EXPECT_TRUE(res.model_resolution.vision_degraded);
  }

  // Case 2: User locked a family with NO vision model -> never crosses family.
  {
    PreTurnRequest req;
    req.decision_input = DecisionInput::FromText("Inspect attached image");
    req.user_locked_model = "text-only-solo";
    req.default_model = "gemini-2.5-flash";
    req.has_image = true;

    const PreTurnResult res = RunAccelerator(accel, req);
    EXPECT_EQ(res.model_resolution.effective_model, "text-only-solo");
    EXPECT_FALSE(res.model_resolution.vision_degraded);
  }

  // Case 3: Unlocked user -> Choice route applies gemini-2.5-pro.
  {
    PreTurnRequest req;
    req.decision_input = DecisionInput::FromText("Derive optimal algorithm");
    req.default_model = "gemini-2.5-flash";

    const PreTurnResult res = RunAccelerator(accel, req);
    EXPECT_EQ(decision_backend->call_count(), 1);
    EXPECT_TRUE(res.route_applied);
    EXPECT_EQ(res.turn_model_override, "gemini-2.5-pro");
    EXPECT_EQ(res.model_resolution.source, ModelSelectionSource::kTurnOverride);
    EXPECT_EQ(res.model_resolution.effective_model, "gemini-2.5-pro");
  }
}

TEST(PreTurnAcceleratorTest, ModelRouteFailOpenOnDegradedAndLowConfidence) {
  // Timeout degraded -> falls back to default_model (plus vision fallback).
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
          DecisionResult res;
          res.degraded = true;
          res.fallback_reason = DecisionFallbackReason::kTimeout;
          res.status = absl::DeadlineExceededError("timeout");
          co_return res;
        });
    PreTurnAcceleratorConfig cfg;
    cfg.decision_backend = backend;
    cfg.model_catalog = BuildSampleCatalog();
    cfg.model_route_rule = ModelRouteRule{
        .id = "route",
        .mode = ModelRouteMode::kChoice,
        .instructions = "Pick tier.",
        .choice_options = {{"a", "A"}, {"b", "B"}},
        .choice_to_model = {{"a", "gemini-2.5-flash"}, {"b", "gemini-2.5-pro"}},
    };
    PreTurnAccelerator accel(std::move(cfg));

    PreTurnRequest req;
    req.decision_input = DecisionInput::FromParts(
        {DecisionInputPart::Text("See picture"),
         DecisionInputPart::ImageBase64("image/png", "AQID")});
    req.default_model = "deepseek-chat";

    const PreTurnResult res = RunAccelerator(accel, req);
    EXPECT_TRUE(res.decision_result.degraded);
    EXPECT_FALSE(res.route_applied);
    EXPECT_TRUE(res.has_image);
    EXPECT_EQ(res.model_resolution.source, ModelSelectionSource::kDefault);
    EXPECT_EQ(res.model_resolution.base_model, "deepseek-chat");
    EXPECT_EQ(res.model_resolution.effective_model, "deepseek-vl");
    EXPECT_TRUE(res.model_resolution.vision_degraded);
  }

  // Low confidence -> no override, falls back to default_model.
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
          DecisionResult res;
          res.answers.emplace(
              "route",
              DecisionAnswer{.payload = ScoreAnswer{.score = 2.9,
                                                    .confidence = 0.40}});
          co_return res;
        });
    PreTurnAcceleratorConfig cfg;
    cfg.decision_backend = backend;
    cfg.model_catalog = BuildSampleCatalog();
    cfg.model_route_rule = ModelRouteRule{
        .id = "route",
        .mode = ModelRouteMode::kScore,
        .instructions = "Complexity.",
        .min_confidence = 0.75,
        .score_levels = {"low", "mid", "high"},
        .score_bands = {{1.5, "gemini-2.5-pro"}},
    };
    PreTurnAccelerator accel(std::move(cfg));

    PreTurnRequest req;
    req.decision_input = DecisionInput::FromText("Hello");
    req.default_model = "gemini-2.5-flash";

    const PreTurnResult res = RunAccelerator(accel, req);
    EXPECT_FALSE(res.route_applied);
    EXPECT_TRUE(res.turn_model_override.empty());
    EXPECT_EQ(res.model_resolution.effective_model, "gemini-2.5-flash");
    EXPECT_EQ(res.model_resolution.source, ModelSelectionSource::kDefault);
  }
}

TEST(PreTurnAcceleratorTest,
     MultiWayConcurrentWarmupDeterministicInjectionAndHooks) {
  std::atomic<int> in_flight{0};
  std::atomic<int> max_in_flight{0};

  auto make_delayed_tool = [&](std::string name, std::chrono::milliseconds delay) {
    return std::make_shared<AsyncFakeTool>(
        name,
        [&, name, delay](std::string_view args, std::string_view call_id,
                         const CancelToken&) -> asio::awaitable<std::string> {
          const int cur = in_flight.fetch_add(1) + 1;
          int prev = max_in_flight.load();
          while (cur > prev && !max_in_flight.compare_exchange_weak(prev, cur)) {
          }
          auto exec = co_await asio::this_coro::executor;
          asio::steady_timer timer(exec, delay);
          co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
          in_flight.fetch_sub(1);
          co_return json{{"tool", name},
                         {"args", json::parse(args)},
                         {"call_id", std::string(call_id)}}
              .dump();
        });
  };

  // Deliberately inverse completion times: slow first, medium second, fast third.
  auto tool_slow = make_delayed_tool("read_alpha", 60ms);
  auto tool_mid = make_delayed_tool("read_beta", 30ms);
  auto tool_fast = make_delayed_tool("read_gamma", 5ms);

  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        DecisionResult res;
        // Rule 1 (Choice, max_selected=2): selects alpha (0.92) then beta (0.81).
        res.answers.emplace(
            "docs_warmup",
            DecisionAnswer{
                .payload = ChoiceAnswer{
                    .choice = "alpha",
                    .confidence = 0.91,
                    .probabilities = {{"alpha", 0.92},
                                      {"beta", 0.81},
                                      {"unused", 0.15},
                                      {"none", 0.02}}}});
        // Rule 2 (Noul): selects gamma.
        res.answers.emplace(
            "metrics_warmup",
            DecisionAnswer{.payload = NoulAnswer{.probability = 0.95,
                                                 .confidence = 0.93}});
        co_return res;
      });

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.event_node_id = "accel_node";

  ToolWarmupRule multi_rule;
  multi_rule.id = "docs_warmup";
  multi_rule.instructions = "Which docs should be prefetched?";
  multi_rule.max_selected = 2;
  multi_rule.min_confidence = 0.70;
  multi_rule.min_probability = 0.70;
  multi_rule.static_candidates = {
      {.key = "alpha",
       .description = "Alpha doc",
       .tool_name = "read_alpha",
       .args_json = R"({"id":"a"})"},
      {.key = "beta",
       .description = "Beta doc",
       .tool_name = "read_beta",
       .args_json = R"({"id":"b"})"},
      {.key = "unused",
       .description = "Unused doc",
       .tool_name = "read_beta",
       .args_json = R"({"id":"u"})"},
  };
  cfg.warmup_rules.push_back(std::move(multi_rule));

  ToolWarmupRule noul_rule;
  noul_rule.id = "metrics_warmup";
  noul_rule.instructions = "Prefetch live metrics?";
  noul_rule.question_mode = WarmupQuestionMode::kNoul;
  noul_rule.tool = tool_fast;
  noul_rule.static_candidates = {
      {.key = "gamma", .description = "Metrics snapshot", .args_json = R"({"id":"g"})"},
  };
  cfg.warmup_rules.push_back(std::move(noul_rule));

  PreTurnAccelerator accel(std::move(cfg));

  auto registry = std::make_shared<ToolRegistry>();
  registry->Register(tool_slow);
  registry->Register(tool_mid);

  auto conv = std::make_shared<testing::FakeConversation>(
      std::deque<std::string>{}, std::vector<std::string>{});
  RecordingEventEmitter emitter;
  std::vector<std::string> hook_calls;
  std::vector<std::string> hook_returns;

  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("Compare alpha, beta, and metrics.");
  req.conversation = conv;
  req.tool_registry = registry;
  req.event_emitter = &emitter;
  req.turn_id = "turn-42";
  req.tool_hooks.on_tool_call = [&](const WarmupToolCallEvent& ev) {
    hook_calls.push_back(ev.tool_name + ":" + ev.call_id);
  };
  req.tool_hooks.on_tool_return = [&](const WarmupToolReturnEvent& ev) {
    EXPECT_TRUE(ev.injected);
    hook_returns.push_back(ev.tool_name + ":" + ev.call_id);
  };

  const PreTurnResult res = RunAccelerator(accel, req);

  // All 3 matched tools executed concurrently.
  EXPECT_EQ(max_in_flight.load(), 3);
  EXPECT_EQ(res.injected_warmup_count, 3u);
  ASSERT_EQ(conv->synthetic_exchanges().size(), 3u);

  // Deterministic injection order: alpha -> beta -> gamma regardless of timing!
  EXPECT_EQ(conv->synthetic_exchanges()[0].tool_name, "read_alpha");
  EXPECT_EQ(conv->synthetic_exchanges()[1].tool_name, "read_beta");
  EXPECT_EQ(conv->synthetic_exchanges()[2].tool_name, "read_gamma");

  // Unique call_ids across all 3 exchanges and across a second turn.
  EXPECT_NE(conv->synthetic_exchanges()[0].call_id,
            conv->synthetic_exchanges()[1].call_id);
  EXPECT_NE(conv->synthetic_exchanges()[1].call_id,
            conv->synthetic_exchanges()[2].call_id);

  // EventEmitter & ToolEventHooks fired in exact paired order.
  ASSERT_EQ(hook_calls.size(), 3u);
  ASSERT_EQ(hook_returns.size(), 3u);
  EXPECT_EQ(hook_calls, hook_returns);
  ASSERT_EQ(emitter.events().size(), 6u);
  EXPECT_EQ(emitter.events()[0].kind(), proto::TraceEvent::TOOL_CALL);
  EXPECT_EQ(emitter.events()[0].node_id(), "accel_node");
  EXPECT_EQ(emitter.events()[0].tool_call().tool_name(), "read_alpha");
  EXPECT_EQ(emitter.events()[0].tool_call().tool_call_id(),
            conv->synthetic_exchanges()[0].call_id);
  EXPECT_EQ(emitter.events()[1].kind(), proto::TraceEvent::TOOL_RETURN);
  EXPECT_EQ(emitter.events()[1].tool_return().tool_name(), "read_alpha");
  EXPECT_EQ(emitter.events()[1].tool_return().tool_call_id(),
            conv->synthetic_exchanges()[0].call_id);
  EXPECT_EQ(emitter.events()[4].tool_call().tool_name(), "read_gamma");
  EXPECT_EQ(emitter.events()[5].tool_return().tool_name(), "read_gamma");

  // Second turn produces distinct call_ids (no collision).
  const PreTurnResult res2 = RunAccelerator(accel, req);
  EXPECT_EQ(res2.injected_warmup_count, 3u);
  EXPECT_NE(conv->synthetic_exchanges()[0].call_id,
            conv->synthetic_exchanges()[3].call_id);
}

TEST(PreTurnAcceleratorTest,
     DynamicCandidateExtractionFromSkillLibraryAndJsonState) {
  // Build a real temporary SkillLibrary on disk with two generic skills.
  namespace fs = std::filesystem;
  fs::path tmp_root;
  struct ScopedTempDir {
    fs::path dir;
    ~ScopedTempDir() {
      std::error_code cleanup_ec;
      if (!dir.empty()) fs::remove_all(dir, cleanup_ec);
    }
  };
  const auto nonce =
      std::chrono::steady_clock::now().time_since_epoch().count();
  tmp_root = fs::path(::testing::TempDir()) /
             ("zen_accel_skill_test_" + std::to_string(nonce));
  ScopedTempDir cleanup_guard{tmp_root};
  std::error_code ec;
  fs::remove_all(tmp_root, ec);
  ASSERT_TRUE(fs::create_directories(tmp_root / "code-review"));
  ASSERT_TRUE(fs::create_directories(tmp_root / "sql-tuning"));
  {
    std::ofstream f(tmp_root / "code-review" / "SKILL.md");
    f << "---\nname: code-review\ndescription: Systematic code review checklist\n---\nReview steps body.";
  }
  {
    std::ofstream f(tmp_root / "sql-tuning" / "SKILL.md");
    f << "---\nname: sql-tuning\ndescription: Query plan indexing guidelines\n---\nSQL body.";
  }

  auto lib_or = skills::SkillLibrary::Load({{.dir = tmp_root, .label = "test"}});
  ASSERT_TRUE(lib_or.ok()) << lib_or.status().message();
  auto skill_tools_or = skills::MakeSkillTools(
      *lib_or, {"code-review", "sql-tuning"});
  ASSERT_TRUE(skill_tools_or.ok()) << skill_tools_or.status().message();

  // Build a JSON-backed State with dynamic resource candidates.
  State state = State::FromJson(nlohmann::ordered_json{
      {"context", {{"type", "object"}}},
  });
  (*MutableJson(state))["context"] = nlohmann::ordered_json{
      {"resources", nlohmann::ordered_json::array({
                        {{"id", "doc-1"}, {"description", "Architecture overview"}},
                        {{"id", "doc-2"}, {"description", "Deployment runbook"}},
                    })},
  };

  auto fetch_tool = std::make_shared<AsyncFakeTool>(
      "fetch_doc",
      [](std::string_view args, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return json{{"fetched", json::parse(args)}}.dump();
      });

  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        DecisionResult res;
        res.answers.emplace(
            "skill_rule",
            DecisionAnswer{.payload = ChoiceAnswer{
                               .choice = "sql-tuning",
                               .confidence = 0.93,
                               .probabilities = {{"sql-tuning", 0.91},
                                                 {"code-review", 0.05},
                                                 {"none", 0.04}}}});
        res.answers.emplace(
            "state_rule",
            DecisionAnswer{.payload = ChoiceAnswer{
                               .choice = "doc-2",
                               .confidence = 0.89,
                               .probabilities = {{"doc-2", 0.85},
                                                 {"doc-1", 0.10},
                                                 {"none", 0.05}}}});
        co_return res;
      });

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;

  ToolWarmupRule skill_rule;
  skill_rule.id = "skill_rule";
  skill_rule.instructions = "Which skill should be preloaded?";
  skill_rule.skill_source = SkillLibraryCandidateSource{
      .library = *lib_or,
      .visible_skills = {"code-review", "sql-tuning"},
  };
  cfg.warmup_rules.push_back(std::move(skill_rule));

  ToolWarmupRule state_rule;
  state_rule.id = "state_rule";
  state_rule.instructions = "Which resource document should be prefetched?";
  state_rule.tool = fetch_tool;
  state_rule.state_json_source = StateJsonCandidateSource{
      .array_path = "context.resources",
      .key_field = "id",
      .description_field = "description",
      .args_key_param = "doc_id",
  };
  // Also attach a throwing custom extractor to verify Fail-Open resilience.
  state_rule.state_extractor = [](const State&) -> std::vector<WarmupCandidate> {
    throw std::runtime_error("extractor failure");
  };
  cfg.warmup_rules.push_back(std::move(state_rule));

  PreTurnAccelerator accel(std::move(cfg));

  auto conv = std::make_shared<testing::FakeConversation>(
      std::deque<std::string>{}, std::vector<std::string>{});

  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("Optimize my query and check runbook.");
  req.state = &state;
  req.conversation = conv;
  req.extra_tools = *skill_tools_or;

  const PreTurnResult res = RunAccelerator(accel, req);

  EXPECT_EQ(backend->call_count(), 1);
  EXPECT_EQ(res.injected_warmup_count, 2u);
  ASSERT_EQ(conv->synthetic_exchanges().size(), 2u);

  EXPECT_EQ(conv->synthetic_exchanges()[0].tool_name, "load_skill");
  EXPECT_EQ(conv->synthetic_exchanges()[0].args_json, R"({"name":"sql-tuning"})");
  EXPECT_NE(conv->synthetic_exchanges()[0].result_json.find("SQL body."),
            std::string::npos);

  EXPECT_EQ(conv->synthetic_exchanges()[1].tool_name, "fetch_doc");
  EXPECT_EQ(conv->synthetic_exchanges()[1].args_json, R"({"doc_id":"doc-2"})");
  EXPECT_NE(conv->synthetic_exchanges()[1].result_json.find("doc-2"),
            std::string::npos);
}

TEST(PreTurnAcceleratorTest,
     WarmupFailOpenIsolationOnThrowTimeoutGuardsDuplicatesAndValidator) {
  auto ok_tool = std::make_shared<AsyncFakeTool>(
      "ok_read",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return R"({"status":"ok"})";
      });
  auto throwing_tool = std::make_shared<AsyncFakeTool>(
      "throw_read",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        throw std::runtime_error("boom");
        co_return std::string{};
      });
  auto slow_tool = std::make_shared<AsyncFakeTool>(
      "slow_read",
      [](std::string_view, std::string_view,
         const CancelToken& cancel) -> asio::awaitable<std::string> {
        auto exec = co_await asio::this_coro::executor;
        asio::steady_timer timer(exec, 500ms);
        auto reg = cancel.OnCancelScoped([&]() { timer.cancel(); });
        co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
        co_return R"({"status":"late"})";
      });
  auto error_payload_tool = std::make_shared<AsyncFakeTool>(
      "err_read",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return R"({"error":"not_found"})";
      });
  auto mutating_tool = std::make_shared<AsyncFakeTool>(
      "delete_everything",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return R"({"deleted":true})";
      });

  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        DecisionResult res;
        for (const char* id : {"r_ok", "r_dup", "r_throw", "r_slow", "r_val",
                               "r_ro", "r_missing", "r_bad_args"}) {
          res.answers.emplace(
              id, DecisionAnswer{.payload = NoulAnswer{.probability = 0.95,
                                                       .confidence = 0.95}});
        }
        co_return res;
      });

  auto make_noul_rule = [](std::string id, std::shared_ptr<Tool> tool,
                           std::string tool_name, std::string args_json) {
    ToolWarmupRule r;
    r.id = std::move(id);
    r.instructions = "Warmup?";
    r.question_mode = WarmupQuestionMode::kNoul;
    r.tool = std::move(tool);
    r.tool_name = std::move(tool_name);
    r.static_candidates = {
        {.key = "k", .description = "desc", .args_json = std::move(args_json)},
    };
    return r;
  };

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.warmup_timeout = 60ms;
  cfg.is_read_only_tool = [](std::string_view name) {
    return name != "delete_everything";
  };

  cfg.warmup_rules.push_back(make_noul_rule("r_ok", ok_tool, "ok_read", R"({"x":1})"));
  // Duplicate of r_ok (same tool + equivalent JSON object).
  cfg.warmup_rules.push_back(make_noul_rule("r_dup", ok_tool, "ok_read", R"({ "x": 1 })"));
  cfg.warmup_rules.push_back(make_noul_rule("r_throw", throwing_tool, "throw_read", "{}"));
  cfg.warmup_rules.push_back(make_noul_rule("r_slow", slow_tool, "slow_read", "{}"));

  auto val_rule = make_noul_rule("r_val", error_payload_tool, "err_read", "{}");
  val_rule.result_validator = [](std::string_view payload) {
    return payload.find("\"error\"") == std::string_view::npos;
  };
  cfg.warmup_rules.push_back(std::move(val_rule));

  cfg.warmup_rules.push_back(make_noul_rule("r_ro", mutating_tool, "delete_everything", "{}"));
  cfg.warmup_rules.push_back(make_noul_rule("r_missing", nullptr, "unknown_tool", "{}"));
  cfg.warmup_rules.push_back(make_noul_rule("r_bad_args", ok_tool, "ok_read", "[1,2,3]"));

  PreTurnAccelerator accel(std::move(cfg));
  auto conv = std::make_shared<testing::FakeConversation>(
      std::deque<std::string>{}, std::vector<std::string>{});
  int hook_count = 0;

  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("Run everything.");
  req.conversation = conv;
  req.tool_hooks.on_tool_return = [&](const WarmupToolReturnEvent&) {
    ++hook_count;
  };

  const PreTurnResult res = RunAccelerator(accel, req);

  // Only r_ok survived and was injected; mutating_tool was never even invoked!
  EXPECT_EQ(res.injected_warmup_count, 1u);
  EXPECT_EQ(hook_count, 1);
  EXPECT_EQ(mutating_tool->invoke_count(), 0);
  EXPECT_EQ(ok_tool->invoke_count(), 1);
  ASSERT_EQ(conv->synthetic_exchanges().size(), 1u);
  EXPECT_EQ(conv->synthetic_exchanges()[0].tool_name, "ok_read");

  ASSERT_EQ(res.warmups.size(), 8u);
  EXPECT_EQ(res.warmups[0].outcome, WarmupStatus::kExecutedAndInjected);
  EXPECT_EQ(res.warmups[1].outcome, WarmupStatus::kSkippedDuplicate);
  EXPECT_EQ(res.warmups[2].outcome, WarmupStatus::kExecutionFailed);
  EXPECT_EQ(res.warmups[3].outcome, WarmupStatus::kExecutionTimedOut);
  EXPECT_EQ(res.warmups[4].outcome, WarmupStatus::kRejectedByValidator);
  EXPECT_EQ(res.warmups[5].outcome, WarmupStatus::kSkippedNotReadOnly);
  EXPECT_EQ(res.warmups[6].outcome, WarmupStatus::kSkippedToolNotFound);
  EXPECT_EQ(res.warmups[7].outcome, WarmupStatus::kSkippedInvalidArgs);
}

TEST(PreTurnAcceleratorTest,
     UnsupportedOrFailingInjectionAndAttachmentErrorAreFailOpen) {
  auto tool = std::make_shared<AsyncFakeTool>(
      "read_info",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return R"({"ok":true})";
      });

  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        DecisionResult res;
        res.answers.emplace(
            "w1", DecisionAnswer{.payload = NoulAnswer{.probability = 0.9,
                                                       .confidence = 0.9}});
        co_return res;
      });

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  ToolWarmupRule r;
  r.id = "w1";
  r.instructions = "Prefetch?";
  r.question_mode = WarmupQuestionMode::kNoul;
  r.tool = tool;
  r.static_candidates = {{.key = "k", .description = "d", .args_json = "{}"}};
  cfg.warmup_rules.push_back(std::move(r));

  PreTurnAccelerator accel(std::move(cfg));

  // Case 1: Conversation does not support synthetic exchange -> skips executing tool.
  {
    PreTurnRequest req;
    req.decision_input = DecisionInput::FromText("Hello");
    req.conversation = std::make_shared<UnsupportedSyntheticConversation>();
    req.attachment_resolver =
        [](const CancelToken&) -> asio::awaitable<absl::StatusOr<AttachmentResolveResult>> {
      throw std::runtime_error("attachment store down");
      co_return absl::InternalError("unreachable");
    };

    const PreTurnResult res = RunAccelerator(accel, req);
    ASSERT_TRUE(res.attachment_result.has_value());
    EXPECT_FALSE(res.attachment_result->ok());
    EXPECT_EQ(tool->invoke_count(), 0);
    ASSERT_EQ(res.warmups.size(), 1u);
    EXPECT_EQ(res.warmups[0].outcome, WarmupStatus::kSkippedInjectionUnsupported);
  }

  // Case 2: Conversation injection fails -> Fail-Open, no fake hook events.
  {
    int hook_calls = 0;
    PreTurnRequest req;
    req.decision_input = DecisionInput::FromText("Hello");
    req.conversation = std::make_shared<FailingInjectConversation>();
    req.tool_hooks.on_tool_call = [&](const WarmupToolCallEvent&) {
      ++hook_calls;
    };

    const PreTurnResult res = RunAccelerator(accel, req);
    EXPECT_EQ(tool->invoke_count(), 1);
    EXPECT_EQ(hook_calls, 0);
    EXPECT_EQ(res.injected_warmup_count, 0u);
    ASSERT_EQ(res.warmups.size(), 1u);
    EXPECT_EQ(res.warmups[0].outcome, WarmupStatus::kInjectionFailed);
  }
}

TEST(PreTurnAcceleratorTest, PreCancelledAndConfigValidation) {
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        co_return DecisionResult{};
      });

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.model_catalog = BuildSampleCatalog();
  cfg.model_route_rule = ModelRouteRule{
      .id = "route",
      .mode = ModelRouteMode::kScore,
      .instructions = "Score complexity.",
      .score_levels = {"low", "high"},
      .score_bands = {{1.0, "gemini-2.5-pro"}},
  };
  ASSERT_TRUE(PreTurnAccelerator::ValidateConfig(cfg).ok());

  PreTurnAccelerator accel(cfg);

  CancelSource cancel_src;
  cancel_src.Cancel();
  bool attachment_called = false;
  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("Hi");
  req.default_model = "deepseek-chat";
  req.has_image = true;
  req.attachment_resolver =
      [&](const CancelToken&) -> asio::awaitable<absl::StatusOr<AttachmentResolveResult>> {
    attachment_called = true;
    co_return AttachmentResolveResult{};
  };

  const PreTurnResult res = RunAccelerator(accel, req, cancel_src.Token());
  EXPECT_EQ(backend->call_count(), 0);
  EXPECT_FALSE(attachment_called);
  EXPECT_TRUE(res.decision_result.degraded);
  EXPECT_EQ(res.decision_result.fallback_reason,
            DecisionFallbackReason::kCancelled);
  EXPECT_EQ(res.model_resolution.effective_model, "deepseek-vl");

  // ValidateConfig catches duplicate IDs, invalid thresholds, and bad timeouts.
  PreTurnAcceleratorConfig dup_cfg = cfg;
  ToolWarmupRule dup_rule;
  dup_rule.id = "route";  // Collides with model_route_rule.id
  dup_rule.instructions = "Dup";
  dup_cfg.warmup_rules.push_back(std::move(dup_rule));
  EXPECT_FALSE(PreTurnAccelerator::ValidateConfig(dup_cfg).ok());

  PreTurnAcceleratorConfig nan_cfg = cfg;
  nan_cfg.model_route_rule->min_confidence =
      std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE(PreTurnAccelerator::ValidateConfig(nan_cfg).ok());

  PreTurnAcceleratorConfig bad_timeout_cfg = cfg;
  bad_timeout_cfg.decision_timeout_override = 0ms;
  EXPECT_FALSE(PreTurnAccelerator::ValidateConfig(bad_timeout_cfg).ok());
}

TEST(PreTurnAcceleratorTest,
     MultiHitNoneDeclineAndEmptyProbabilityThresholdAreEnforced) {
  auto tool = std::make_shared<AsyncFakeTool>(
      "read_item",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return R"({"ok":true})";
      });

  // Case 1 (R1-1): max_selected > 1 with choice == "none" must NOT execute
  // runner-up candidates even if their probability exceeds min_probability.
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
          DecisionResult res;
          res.answers.emplace(
              "multi_none",
              DecisionAnswer{
                  .payload = ChoiceAnswer{
                      .choice = "none",
                      .confidence = 0.85,
                      .probabilities = {{"none", 0.65},
                                        {"alpha", 0.32},
                                        {"beta", 0.03}}}});
          co_return res;
        });

    PreTurnAcceleratorConfig cfg;
    cfg.decision_backend = backend;
    ToolWarmupRule r;
    r.id = "multi_none";
    r.instructions = "Select items to prefetch.";
    r.tool = tool;
    r.max_selected = 2;
    r.min_confidence = 0.70;
    r.min_probability = 0.30;
    r.static_candidates = {
        {.key = "alpha", .description = "Alpha", .args_json = R"({"id":"a"})"},
        {.key = "beta", .description = "Beta", .args_json = R"({"id":"b"})"},
    };
    cfg.warmup_rules.push_back(std::move(r));

    PreTurnAccelerator accel(std::move(cfg));
    auto conv = std::make_shared<testing::FakeConversation>(
        std::deque<std::string>{}, std::vector<std::string>{});
    PreTurnRequest req;
    req.decision_input = DecisionInput::FromText("Just chatting.");
    req.conversation = conv;

    const PreTurnResult res = RunAccelerator(accel, req);
    EXPECT_EQ(tool->invoke_count(), 0);
    EXPECT_EQ(res.injected_warmup_count, 0u);
    EXPECT_TRUE(res.warmups.empty());
  }

  // Case 2 (R1-3): Empty probabilities map still enforces min_probability.
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
          DecisionResult res;
          res.answers.emplace(
              "single_empty_probs",
              DecisionAnswer{.payload = ChoiceAnswer{
                                 .choice = "alpha",
                                 .confidence = 0.75,
                                 .probabilities = {}}});
          co_return res;
        });

    PreTurnAcceleratorConfig cfg;
    cfg.decision_backend = backend;
    ToolWarmupRule r;
    r.id = "single_empty_probs";
    r.instructions = "Pick item.";
    r.tool = tool;
    r.min_confidence = 0.70;
    r.min_probability = 0.85;
    r.static_candidates = {
        {.key = "alpha", .description = "Alpha", .args_json = R"({"id":"a"})"},
    };
    cfg.warmup_rules.push_back(std::move(r));

    PreTurnAccelerator accel(std::move(cfg));
    PreTurnRequest req;
    req.decision_input = DecisionInput::FromText("Maybe alpha.");

    const PreTurnResult res = RunAccelerator(accel, req);
    EXPECT_EQ(tool->invoke_count(), 0);
    EXPECT_TRUE(res.warmups.empty());
  }
}

TEST(PreTurnAcceleratorTest,
     CallIdRespectsOpenAiCeilingAndAvoidsCollisionAcrossInstances) {
  auto tool = std::make_shared<AsyncFakeTool>(
      "read_item",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return R"({"ok":true})";
      });

  auto make_accel = [&]() {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
          DecisionResult res;
          res.answers.emplace(
              "w1", DecisionAnswer{.payload = NoulAnswer{.probability = 0.95,
                                                         .confidence = 0.95}});
          co_return res;
        });
    PreTurnAcceleratorConfig cfg;
    cfg.decision_backend = backend;
    ToolWarmupRule r;
    r.id = "w1";
    r.instructions = "Warmup?";
    r.question_mode = WarmupQuestionMode::kNoul;
    r.tool = tool;
    r.static_candidates = {{.key = "k", .description = "d", .args_json = "{}"}};
    cfg.warmup_rules.push_back(std::move(r));
    return PreTurnAccelerator(std::move(cfg));
  };

  auto conv = std::make_shared<testing::FakeConversation>(
      std::deque<std::string>{}, std::vector<std::string>{});

  // Two distinct PreTurnAccelerator instances sharing one conversation.
  PreTurnAccelerator accel1 = make_accel();
  PreTurnAccelerator accel2 = make_accel();

  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("First turn.");
  req.conversation = conv;
  req.turn_id = "550e8400-e29b-41d4-a716-446655440000";  // 36-char UUID

  const PreTurnResult r1 = RunAccelerator(accel1, req);
  EXPECT_EQ(r1.injected_warmup_count, 1u);

  req.turn_id = std::string(100, 'x');  // Overlong turn_id
  const PreTurnResult r2 = RunAccelerator(accel2, req);
  EXPECT_EQ(r2.injected_warmup_count, 1u);

  req.turn_id.clear();  // Empty turn_id across fresh instance
  PreTurnAccelerator accel3 = make_accel();
  const PreTurnResult r3 = RunAccelerator(accel3, req);
  EXPECT_EQ(r3.injected_warmup_count, 1u);

  ASSERT_EQ(conv->synthetic_exchanges().size(), 3u);
  for (const auto& ex : conv->synthetic_exchanges()) {
    EXPECT_LE(ex.call_id.size(), 40u) << "call_id exceeded OpenAI 40-char limit: "
                                      << ex.call_id;
    EXPECT_FALSE(ex.call_id.empty());
  }
  EXPECT_NE(conv->synthetic_exchanges()[0].call_id,
            conv->synthetic_exchanges()[1].call_id);
  EXPECT_NE(conv->synthetic_exchanges()[1].call_id,
            conv->synthetic_exchanges()[2].call_id);
  EXPECT_NE(conv->synthetic_exchanges()[0].call_id,
            conv->synthetic_exchanges()[2].call_id);
}

TEST(PreTurnAcceleratorTest,
     ThrowingReadOnlyGuardCancelThrowAndDedupAfterResolve) {
  auto bound_tool = std::make_shared<AsyncFakeTool>(
      "shared_read",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return R"({"resolved":"from_bound"})";
      });
  auto guard_throw_tool = std::make_shared<AsyncFakeTool>(
      "guard_boom",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return R"({"should_not_run":true})";
      });
  auto throw_on_cancel_tool = std::make_shared<AsyncFakeTool>(
      "cancel_throw_read",
      [](std::string_view, std::string_view,
         const CancelToken& cancel) -> asio::awaitable<std::string> {
        auto exec = co_await asio::this_coro::executor;
        asio::steady_timer timer(exec, 500ms);
        auto reg = cancel.OnCancelScoped([&]() { timer.cancel(); });
        co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
        if (cancel.IsCancelled()) {
          throw std::runtime_error("operation_aborted");
        }
        co_return R"({"late":true})";
      });

  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        DecisionResult res;
        for (const char* id :
             {"r_missing_first", "r_bound_second", "r_guard_boom", "r_cancel_throw"}) {
          res.answers.emplace(
              id, DecisionAnswer{.payload = NoulAnswer{.probability = 0.95,
                                                       .confidence = 0.95}});
        }
        co_return res;
      });

  auto make_noul = [](std::string id, std::shared_ptr<Tool> tool,
                      std::string tool_name) {
    ToolWarmupRule r;
    r.id = std::move(id);
    r.instructions = "Warmup?";
    r.question_mode = WarmupQuestionMode::kNoul;
    r.tool = std::move(tool);
    r.tool_name = std::move(tool_name);
    r.static_candidates = {{.key = "k", .description = "d", .args_json = "{}"}};
    return r;
  };

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.warmup_timeout = 50ms;
  cfg.is_read_only_tool = [](std::string_view name) {
    if (name == "guard_boom") {
      throw std::runtime_error("policy lookup failed");
    }
    return true;
  };
  // R1-6: Earlier missing tool must not poison dedup key for later bound tool.
  cfg.warmup_rules.push_back(make_noul("r_missing_first", nullptr, "shared_read"));
  cfg.warmup_rules.push_back(make_noul("r_bound_second", bound_tool, "shared_read"));
  // R1-4: Throwing is_read_only_tool fails closed for that warmup, Fail-Open for turn.
  cfg.warmup_rules.push_back(make_noul("r_guard_boom", guard_throw_tool, "guard_boom"));
  // R1-5: Tool throwing on cancel during warmup_timeout is kExecutionTimedOut.
  cfg.warmup_rules.push_back(
      make_noul("r_cancel_throw", throw_on_cancel_tool, "cancel_throw_read"));

  PreTurnAccelerator accel(std::move(cfg));
  auto conv = std::make_shared<testing::FakeConversation>(
      std::deque<std::string>{}, std::vector<std::string>{});
  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("Test guards.");
  req.conversation = conv;

  const PreTurnResult res = RunAccelerator(accel, req);

  EXPECT_EQ(guard_throw_tool->invoke_count(), 0);
  EXPECT_EQ(bound_tool->invoke_count(), 1);
  EXPECT_EQ(res.injected_warmup_count, 1u);
  ASSERT_EQ(res.warmups.size(), 4u);
  EXPECT_EQ(res.warmups[0].outcome, WarmupStatus::kSkippedToolNotFound);
  EXPECT_EQ(res.warmups[1].outcome, WarmupStatus::kExecutedAndInjected);
  EXPECT_EQ(res.warmups[2].outcome, WarmupStatus::kSkippedNotReadOnly);
  EXPECT_EQ(res.warmups[3].outcome, WarmupStatus::kExecutionTimedOut);
}

TEST(PreTurnAcceleratorTest,
     ChoiceThreeZoneDirectHitAndConcurrentCascadingWarmup) {
  std::atomic<int> in_flight{0};
  std::atomic<int> max_in_flight{0};
  auto track_enter = [&]() {
    const int cur = in_flight.fetch_add(1) + 1;
    int prev = max_in_flight.load();
    while (cur > prev && !max_in_flight.compare_exchange_weak(prev, cur)) {
    }
  };

  auto make_delayed_tool = [&](std::string name) {
    return std::make_shared<AsyncFakeTool>(
        std::move(name),
        [&](std::string_view args, std::string_view,
            const CancelToken&) -> asio::awaitable<std::string> {
          track_enter();
          auto exec = co_await asio::this_coro::executor;
          asio::steady_timer timer(exec, 30ms);
          co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
          in_flight.fetch_sub(1);
          co_return json{{"echo", json::parse(args)}}.dump();
        });
  };

  auto primary_tool = make_delayed_tool("get_entity_summary");
  auto cascade_tool = make_delayed_tool("get_entity_metadata");
  auto dependent_tool = make_delayed_tool("list_entity_items");

  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        DecisionResult res;
        res.answers.emplace(
            "resolve_entity",
            DecisionAnswer{.payload = ChoiceAnswer{
                               .choice = "entity_a",
                               .confidence = 0.90,
                               .probabilities = {{"entity_a", 0.85},
                                                 {"entity_b", 0.10},
                                                 {"none", 0.05}}}});
        co_return res;
      });

  ToolWarmupRule upstream;
  upstream.id = "resolve_entity";
  upstream.instructions = "Resolve which entity the user is referencing.";
  upstream.question_mode = WarmupQuestionMode::kChoice;
  upstream.tool = primary_tool;
  upstream.min_confidence = 0.70;
  upstream.min_probability = 0.70;
  upstream.min_margin = 0.15;
  upstream.ambiguous_min_probability = 0.35;
  upstream.static_candidates = {
      {.key = "entity_a",
       .description = "Alpha workspace",
       .args_json = R"({"id":"entity_a"})"},
      {.key = "entity_b",
       .description = "Beta workspace",
       .args_json = R"({"id":"entity_b"})"},
  };
  upstream.cascade_tools.push_back(CascadeToolSpec{
      .id = "meta_cascade",
      .tool = cascade_tool,
      .args_template_json =
          R"({"target":"{{warmup.resolve_entity.choice}}","refs":["{{upstream.choice}}"]})",
  });

  ToolWarmupRule downstream;
  downstream.id = "items_dependent";
  downstream.depends_on = "resolve_entity";
  downstream.tool = dependent_tool;
  downstream.args_from_upstream_key_param = "entity_id";

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.warmup_timeout = 500ms;
  cfg.warmup_rules.push_back(std::move(upstream));
  cfg.warmup_rules.push_back(std::move(downstream));

  ASSERT_TRUE(PreTurnAccelerator::ValidateConfig(cfg).ok());
  PreTurnAccelerator accel(std::move(cfg));

  auto conv = std::make_shared<testing::FakeConversation>(
      std::deque<std::string>{}, std::vector<std::string>{});
  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("Check Alpha workspace status.");
  req.conversation = conv;

  const PreTurnResult res = RunAccelerator(accel, req);

  // Only the upstream rule emits a DecisionQuestion; dependent rule does not.
  EXPECT_EQ(backend->call_count(), 1);
  EXPECT_EQ(backend->last_request().questions.size(), 1u);
  EXPECT_TRUE(backend->last_request().questions.contains("resolve_entity"));

  // Upstream + inline cascade + depends_on all ran concurrently and injected.
  EXPECT_GE(max_in_flight.load(), 2);
  EXPECT_EQ(primary_tool->invoke_count(), 1);
  EXPECT_EQ(cascade_tool->invoke_count(), 1);
  EXPECT_EQ(dependent_tool->invoke_count(), 1);
  EXPECT_EQ(res.injected_warmup_count, 3u);
  ASSERT_EQ(res.warmups.size(), 3u);

  EXPECT_EQ(res.warmups[0].rule_id, "resolve_entity");
  EXPECT_TRUE(res.warmups[0].upstream_rule_id.empty());
  EXPECT_EQ(res.warmups[0].outcome, WarmupStatus::kExecutedAndInjected);

  EXPECT_EQ(res.warmups[1].rule_id, "meta_cascade");
  EXPECT_EQ(res.warmups[1].upstream_rule_id, "resolve_entity");
  EXPECT_EQ(res.warmups[1].outcome, WarmupStatus::kExecutedAndInjected);
  EXPECT_EQ(json::parse(res.warmups[1].args_json),
            json({{"target", "entity_a"}, {"refs", json::array({"entity_a"})}}));

  EXPECT_EQ(res.warmups[2].rule_id, "items_dependent");
  EXPECT_EQ(res.warmups[2].upstream_rule_id, "resolve_entity");
  EXPECT_EQ(res.warmups[2].outcome, WarmupStatus::kExecutedAndInjected);
  EXPECT_EQ(json::parse(res.warmups[2].args_json),
            json({{"entity_id", "entity_a"}}));

  ASSERT_TRUE(res.resolved_choices.contains("resolve_entity"));
  EXPECT_EQ(res.resolved_choices.at("resolve_entity"), "entity_a");
  EXPECT_TRUE(res.ambiguous_resolutions.empty());
  EXPECT_TRUE(res.ambiguous_context_prompt.empty());
  EXPECT_EQ(conv->synthetic_exchanges().size(), 3u);
}

TEST(PreTurnAcceleratorTest,
     ChoiceThreeZoneAmbiguousOnSmallMarginAndMidConfidence) {
  auto primary_tool = std::make_shared<AsyncFakeTool>(
      "get_entity",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return R"({"ok":true})";
      });
  auto dep_tool = std::make_shared<AsyncFakeTool>(
      "list_details",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return R"({"ok":true})";
      });

  // Case A: Small margin competition (top1 >= min_probability, confidence >=
  // min_confidence, but top1 - top2 < min_margin).
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
          DecisionResult res;
          res.answers.emplace(
              "resolve_entity",
              DecisionAnswer{.payload = ChoiceAnswer{
                                 .choice = "ent_1",
                                 .confidence = 0.80,
                                 .probabilities = {{"ent_1", 0.52},
                                                   {"ent_2", 0.40},
                                                   {"ent_3", 0.05},
                                                   {"none", 0.03}}}});
          co_return res;
        });

    ToolWarmupRule upstream;
    upstream.id = "resolve_entity";
    upstream.instructions = "Pick matching entity.";
    upstream.question_mode = WarmupQuestionMode::kChoice;
    upstream.tool = primary_tool;
    upstream.min_confidence = 0.70;
    upstream.min_probability = 0.50;
    upstream.min_margin = 0.20;
    upstream.ambiguous_min_probability = 0.35;
    upstream.ambiguous_max_candidates = 2;
    upstream.ambiguous_prompt_hint = "Ask which entity the user means.";
    upstream.static_candidates = {
        {.key = "ent_1", .description = "Entity One", .args_json = R"({"id":"ent_1"})"},
        {.key = "ent_2", .description = "Entity Two", .args_json = R"({"id":"ent_2"})"},
        {.key = "ent_3", .description = "Entity Three", .args_json = R"({"id":"ent_3"})"},
    };

    ToolWarmupRule dep;
    dep.id = "dep_details";
    dep.depends_on = "resolve_entity";
    dep.tool = dep_tool;
    dep.args_from_upstream_key_param = "id";

    PreTurnAcceleratorConfig cfg;
    cfg.decision_backend = backend;
    cfg.warmup_rules.push_back(std::move(upstream));
    cfg.warmup_rules.push_back(std::move(dep));
    PreTurnAccelerator accel(std::move(cfg));

    PreTurnRequest req;
    req.decision_input = DecisionInput::FromText("Open the entity.");
    const PreTurnResult res = RunAccelerator(accel, req);

    EXPECT_EQ(primary_tool->invoke_count(), 0);
    EXPECT_EQ(dep_tool->invoke_count(), 0);
    EXPECT_TRUE(res.warmups.empty());
    EXPECT_TRUE(res.resolved_choices.empty());
    ASSERT_EQ(res.ambiguous_resolutions.size(), 1u);
    const auto& amb = res.ambiguous_resolutions[0];
    EXPECT_EQ(amb.rule_id, "resolve_entity");
    EXPECT_NEAR(amb.confidence, 0.80, 1e-6);
    EXPECT_NEAR(amb.margin, 0.12, 1e-6);
    EXPECT_EQ(amb.prompt_hint, "Ask which entity the user means.");
    ASSERT_EQ(amb.candidates.size(), 2u);
    EXPECT_EQ(amb.candidates[0].key, "ent_1");
    EXPECT_EQ(amb.candidates[0].description, "Entity One");
    EXPECT_NEAR(amb.candidates[0].probability, 0.52, 1e-6);
    EXPECT_EQ(amb.candidates[1].key, "ent_2");
    EXPECT_NEAR(amb.candidates[1].probability, 0.40, 1e-6);

    EXPECT_FALSE(res.ambiguous_context_prompt.empty());
    EXPECT_NE(res.ambiguous_context_prompt.find("resolve_entity"),
              std::string::npos);
    EXPECT_NE(res.ambiguous_context_prompt.find("Ask which entity"),
              std::string::npos);
    EXPECT_NE(res.ambiguous_context_prompt.find("ent_1"), std::string::npos);
    EXPECT_NE(res.ambiguous_context_prompt.find("ent_2"), std::string::npos);
    EXPECT_EQ(res.ambiguous_context_prompt.find("ent_3"), std::string::npos);
  }

  // Case B: Mid-confidence zone (confidence < min_confidence and top1 in
  // [ambiguous_min_probability, min_probability)) with default top-3 cap.
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
          DecisionResult res;
          res.answers.emplace(
              "resolve_entity",
              DecisionAnswer{.payload = ChoiceAnswer{
                                 .choice = "e1",
                                 .confidence = 0.48,
                                 .probabilities = {{"e1", 0.48},
                                                   {"e2", 0.25},
                                                   {"e3", 0.15},
                                                   {"e4", 0.07},
                                                   {"none", 0.05}}}});
          co_return res;
        });

    ToolWarmupRule upstream;
    upstream.id = "resolve_entity";
    upstream.instructions = "Pick matching entity.";
    upstream.question_mode = WarmupQuestionMode::kChoice;
    upstream.tool = primary_tool;
    upstream.min_confidence = 0.70;
    upstream.min_probability = 0.70;
    upstream.ambiguous_min_probability = 0.35;
    upstream.static_candidates = {
        {.key = "e1", .description = "First"},
        {.key = "e2", .description = "Second"},
        {.key = "e3", .description = "Third"},
        {.key = "e4", .description = "Fourth"},
    };

    PreTurnAcceleratorConfig cfg;
    cfg.decision_backend = backend;
    cfg.warmup_rules.push_back(std::move(upstream));
    PreTurnAccelerator accel(std::move(cfg));

    PreTurnRequest req;
    req.decision_input = DecisionInput::FromText("Check that item.");
    const PreTurnResult res = RunAccelerator(accel, req);

    EXPECT_EQ(primary_tool->invoke_count(), 0);
    EXPECT_TRUE(res.warmups.empty());
    ASSERT_EQ(res.ambiguous_resolutions.size(), 1u);
    ASSERT_EQ(res.ambiguous_resolutions[0].candidates.size(), 3u);
    EXPECT_EQ(res.ambiguous_resolutions[0].candidates[0].key, "e1");
    EXPECT_EQ(res.ambiguous_resolutions[0].candidates[1].key, "e2");
    EXPECT_EQ(res.ambiguous_resolutions[0].candidates[2].key, "e3");
  }

  // Case C: Margin-only config (ambiguous_min_probability == 0.0, min_margin > 0)
  // still emits AmbiguousResolution when margin blocks a high-prob hit.
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
          DecisionResult res;
          res.answers.emplace(
              "resolve_entity",
              DecisionAnswer{.payload = ChoiceAnswer{
                                 .choice = "e1",
                                 .confidence = 0.85,
                                 .probabilities = {{"e1", 0.75},
                                                   {"e2", 0.65},
                                                   {"none", 0.05}}}});
          co_return res;
        });

    ToolWarmupRule upstream;
    upstream.id = "resolve_entity";
    upstream.instructions = "Pick matching entity.";
    upstream.question_mode = WarmupQuestionMode::kChoice;
    upstream.tool = primary_tool;
    upstream.min_confidence = 0.70;
    upstream.min_probability = 0.70;
    upstream.min_margin = 0.20;
    upstream.ambiguous_min_probability = 0.0;
    upstream.static_candidates = {
        {.key = "e1", .description = "First"},
        {.key = "e2", .description = "Second"},
    };

    PreTurnAcceleratorConfig cfg;
    cfg.decision_backend = backend;
    cfg.warmup_rules.push_back(std::move(upstream));
    PreTurnAccelerator accel(std::move(cfg));

    PreTurnRequest req;
    req.decision_input = DecisionInput::FromText("Check item.");
    const PreTurnResult res = RunAccelerator(accel, req);

    EXPECT_EQ(primary_tool->invoke_count(), 0);
    EXPECT_TRUE(res.warmups.empty());
    ASSERT_EQ(res.ambiguous_resolutions.size(), 1u);
    EXPECT_EQ(res.ambiguous_resolutions[0].candidates.size(), 2u);
  }
}

TEST(PreTurnAcceleratorTest, ChoiceThreeZoneMissOnNoneLowProbAndDegradedFailOpen) {
  auto tool = std::make_shared<AsyncFakeTool>(
      "get_entity",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return R"({"ok":true})";
      });

  auto run_with_result = [&](DecisionResult fake_res) -> PreTurnResult {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [fake_res = std::move(fake_res)](
            DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
          co_return fake_res;
        });
    ToolWarmupRule r;
    r.id = "resolve_entity";
    r.instructions = "Pick entity.";
    r.question_mode = WarmupQuestionMode::kChoice;
    r.tool = tool;
    r.min_confidence = 0.70;
    r.min_probability = 0.70;
    r.min_margin = 0.15;
    r.ambiguous_min_probability = 0.35;
    r.static_candidates = {
        {.key = "a", .description = "A"},
        {.key = "b", .description = "B"},
    };
    PreTurnAcceleratorConfig cfg;
    cfg.decision_backend = backend;
    cfg.warmup_rules.push_back(std::move(r));
    PreTurnAccelerator accel(std::move(cfg));
    PreTurnRequest req;
    req.decision_input = DecisionInput::FromText("General chat.");
    return RunAccelerator(accel, req);
  };

  // 1. Explicit "none" winner -> silent Miss (no warmup, no ambiguity prompt).
  {
    DecisionResult dr;
    dr.answers.emplace(
        "resolve_entity",
        DecisionAnswer{.payload = ChoiceAnswer{
                           .choice = "none",
                           .confidence = 0.60,
                           .probabilities = {{"none", 0.55},
                                             {"a", 0.40},
                                             {"b", 0.05}}}});
    const PreTurnResult res = run_with_result(std::move(dr));
    EXPECT_TRUE(res.warmups.empty());
    EXPECT_TRUE(res.ambiguous_resolutions.empty());
    EXPECT_TRUE(res.ambiguous_context_prompt.empty());
  }

  // 2. Top non-none below ambiguous_min_probability -> silent Miss.
  {
    DecisionResult dr;
    dr.answers.emplace(
        "resolve_entity",
        DecisionAnswer{.payload = ChoiceAnswer{
                           .choice = "a",
                           .confidence = 0.30,
                           .probabilities = {{"a", 0.30},
                                             {"b", 0.20},
                                             {"none", 0.50}}}});
    const PreTurnResult res = run_with_result(std::move(dr));
    EXPECT_TRUE(res.warmups.empty());
    EXPECT_TRUE(res.ambiguous_resolutions.empty());
    EXPECT_TRUE(res.ambiguous_context_prompt.empty());
  }

  // 3. Decision timeout / degraded -> silent Fail-Open.
  {
    DecisionResult dr;
    dr.degraded = true;
    dr.fallback_reason = DecisionFallbackReason::kTimeout;
    dr.status = absl::DeadlineExceededError("decision timeout");
    const PreTurnResult res = run_with_result(std::move(dr));
    EXPECT_TRUE(res.warmups.empty());
    EXPECT_TRUE(res.ambiguous_resolutions.empty());
    EXPECT_TRUE(res.ambiguous_context_prompt.empty());
  }

  EXPECT_EQ(tool->invoke_count(), 0);
}

TEST(PreTurnAcceleratorTest,
     CascadeTimeoutPartialFailureAndPureSelectorUpstream) {
  auto fast_tool = std::make_shared<AsyncFakeTool>(
      "fast_read",
      [](std::string_view args, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return json{{"fast", true}, {"args", json::parse(args)}}.dump();
      });
  auto slow_tool = std::make_shared<AsyncFakeTool>(
      "slow_read",
      [](std::string_view, std::string_view,
         const CancelToken& cancel) -> asio::awaitable<std::string> {
        auto exec = co_await asio::this_coro::executor;
        asio::steady_timer timer(exec, 500ms);
        auto reg = cancel.OnCancelScoped([&timer]() { timer.cancel(); });
        co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
        co_return R"({"slow":true})";
      });
  auto throwing_tool = std::make_shared<AsyncFakeTool>(
      "broken_read",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        throw std::runtime_error("downstream service unavailable");
      });

  const std::string tricky_key = R"(dir/"quoted"\item)";
  auto backend = std::make_shared<FakeDecisionBackend>(
      [tricky_key](DecisionRequest,
                   const CancelToken&) -> asio::awaitable<DecisionResult> {
        DecisionResult res;
        res.answers.emplace(
            "select_target",
            DecisionAnswer{.payload = ChoiceAnswer{
                               .choice = tricky_key,
                               .confidence = 0.95,
                               .probabilities = {{tricky_key, 0.92},
                                                 {"other", 0.05},
                                                 {"none", 0.03}}}});
        co_return res;
      });

  // Pure selector upstream rule: no tool of its own, only cascades.
  ToolWarmupRule selector;
  selector.id = "select_target";
  selector.instructions = "Select target entity.";
  selector.question_mode = WarmupQuestionMode::kChoice;
  selector.min_confidence = 0.70;
  selector.min_probability = 0.70;
  selector.min_margin = 0.15;
  selector.static_candidates = {
      {.key = tricky_key, .description = "Tricky key entity"},
      {.key = "other", .description = "Other entity"},
  };
  selector.cascade_tools.push_back(CascadeToolSpec{
      .id = "fast_cascade",
      .tool = fast_tool,
      .args_template_json =
          R"({"path":"prefix/{{warmup.select_target.choice}}"})",
  });
  selector.cascade_tools.push_back(CascadeToolSpec{
      .id = "slow_cascade",
      .tool = slow_tool,
      .args_from_upstream_key_param = "id",
  });

  ToolWarmupRule dep_broken;
  dep_broken.id = "dep_broken";
  dep_broken.depends_on = "select_target";
  dep_broken.tool = throwing_tool;
  dep_broken.args_from_upstream_key_param = "id";

  ToolWarmupRule dep_bad_tmpl;
  dep_bad_tmpl.id = "dep_bad_tmpl";
  dep_bad_tmpl.depends_on = "select_target";
  dep_bad_tmpl.tool = fast_tool;
  dep_bad_tmpl.args_template_json = "{not valid json";

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.warmup_timeout = 80ms;
  cfg.warmup_rules.push_back(std::move(selector));
  cfg.warmup_rules.push_back(std::move(dep_broken));
  cfg.warmup_rules.push_back(std::move(dep_bad_tmpl));
  ASSERT_TRUE(PreTurnAccelerator::ValidateConfig(cfg).ok());

  PreTurnAccelerator accel(std::move(cfg));
  auto conv = std::make_shared<testing::FakeConversation>(
      std::deque<std::string>{}, std::vector<std::string>{});
  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("Inspect tricky entity.");
  req.conversation = conv;

  const PreTurnResult res = RunAccelerator(accel, req);

  // Pure selector emits no self-record; 4 downstream records present.
  ASSERT_EQ(res.warmups.size(), 4u);
  EXPECT_EQ(res.injected_warmup_count, 1u);

  EXPECT_EQ(res.warmups[0].rule_id, "fast_cascade");
  EXPECT_EQ(res.warmups[0].outcome, WarmupStatus::kExecutedAndInjected);
  EXPECT_EQ(json::parse(res.warmups[0].args_json)["path"],
            "prefix/" + tricky_key);

  EXPECT_EQ(res.warmups[1].rule_id, "slow_cascade");
  EXPECT_EQ(res.warmups[1].outcome, WarmupStatus::kExecutionTimedOut);

  EXPECT_EQ(res.warmups[2].rule_id, "dep_broken");
  EXPECT_EQ(res.warmups[2].outcome, WarmupStatus::kExecutionFailed);

  EXPECT_EQ(res.warmups[3].rule_id, "dep_bad_tmpl");
  EXPECT_EQ(res.warmups[3].outcome, WarmupStatus::kSkippedInvalidArgs);

  ASSERT_EQ(conv->synthetic_exchanges().size(), 1u);
  EXPECT_EQ(conv->synthetic_exchanges()[0].tool_name, "fast_read");
}

TEST(PreTurnAcceleratorTest,
     CascadeRequiresUniqueHitAndValidatesConfigConstraints) {
  auto primary_tool = std::make_shared<AsyncFakeTool>(
      "get_item",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return R"({"ok":true})";
      });
  auto dep_tool = std::make_shared<AsyncFakeTool>(
      "get_dep",
      [](std::string_view, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return R"({"ok":true})";
      });

  // Multi-hit upstream (max_selected = 2 selecting 2 items) is NOT a unique
  // hit -> dependent rule must not trigger.
  {
    auto backend = std::make_shared<FakeDecisionBackend>(
        [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
          DecisionResult res;
          res.answers.emplace(
              "multi_up",
              DecisionAnswer{.payload = ChoiceAnswer{
                                 .choice = "a",
                                 .confidence = 0.95,
                                 .probabilities = {{"a", 0.85},
                                                   {"b", 0.80},
                                                   {"none", 0.05}}}});
          co_return res;
        });

    ToolWarmupRule up;
    up.id = "multi_up";
    up.instructions = "Pick items.";
    up.question_mode = WarmupQuestionMode::kChoice;
    up.tool = primary_tool;
    up.max_selected = 2;
    up.min_confidence = 0.70;
    up.min_probability = 0.70;
    up.static_candidates = {
        {.key = "a", .description = "A", .args_json = R"({"k":"a"})"},
        {.key = "b", .description = "B", .args_json = R"({"k":"b"})"},
    };

    ToolWarmupRule dep;
    dep.id = "dep_rule";
    dep.depends_on = "multi_up";
    dep.tool = dep_tool;
    dep.args_from_upstream_key_param = "k";

    PreTurnAcceleratorConfig cfg;
    cfg.decision_backend = backend;
    cfg.warmup_rules.push_back(std::move(up));
    cfg.warmup_rules.push_back(std::move(dep));
    ASSERT_TRUE(PreTurnAccelerator::ValidateConfig(cfg).ok());

    PreTurnAccelerator accel(std::move(cfg));
    PreTurnRequest req;
    req.decision_input = DecisionInput::FromText("Both A and B.");
    const PreTurnResult res = RunAccelerator(accel, req);

    EXPECT_EQ(primary_tool->invoke_count(), 2);
    EXPECT_EQ(dep_tool->invoke_count(), 0);
    EXPECT_TRUE(res.resolved_choices.empty());
  }

  // Config validation checks.
  auto base_cfg = []() {
    PreTurnAcceleratorConfig cfg;
    ToolWarmupRule up;
    up.id = "up";
    up.instructions = "Pick one.";
    up.static_candidates = {{.key = "a", .description = "A"}};
    cfg.warmup_rules.push_back(std::move(up));
    return cfg;
  };

  {
    auto cfg = base_cfg();
    cfg.warmup_rules[0].ambiguous_min_probability = 1.5;
    EXPECT_FALSE(PreTurnAccelerator::ValidateConfig(cfg).ok());
  }
  {
    auto cfg = base_cfg();
    cfg.warmup_rules[0].min_margin = std::numeric_limits<double>::quiet_NaN();
    EXPECT_FALSE(PreTurnAccelerator::ValidateConfig(cfg).ok());
  }
  {
    auto cfg = base_cfg();
    cfg.warmup_rules[0].ambiguous_min_probability = 0.4;
    cfg.warmup_rules[0].ambiguous_max_candidates = 0;
    EXPECT_FALSE(PreTurnAccelerator::ValidateConfig(cfg).ok());
  }
  {
    auto cfg = base_cfg();
    ToolWarmupRule self_dep;
    self_dep.id = "self";
    self_dep.depends_on = "self";
    cfg.warmup_rules.push_back(std::move(self_dep));
    EXPECT_FALSE(PreTurnAccelerator::ValidateConfig(cfg).ok());
  }
  {
    auto cfg = base_cfg();
    ToolWarmupRule missing_dep;
    missing_dep.id = "d1";
    missing_dep.depends_on = "nonexistent";
    cfg.warmup_rules.push_back(std::move(missing_dep));
    EXPECT_FALSE(PreTurnAccelerator::ValidateConfig(cfg).ok());
  }
  {
    auto cfg = base_cfg();
    ToolWarmupRule d1;
    d1.id = "d1";
    d1.depends_on = "up";
    ToolWarmupRule d2;
    d2.id = "d2";
    d2.depends_on = "d1";
    cfg.warmup_rules.push_back(std::move(d1));
    cfg.warmup_rules.push_back(std::move(d2));
    EXPECT_FALSE(PreTurnAccelerator::ValidateConfig(cfg).ok());
  }
  {
    auto cfg = base_cfg();
    ToolWarmupRule both;
    both.id = "d1";
    both.depends_on = "up";
    both.cascade_tools.push_back(CascadeToolSpec{.tool_name = "foo"});
    cfg.warmup_rules.push_back(std::move(both));
    EXPECT_FALSE(PreTurnAccelerator::ValidateConfig(cfg).ok());
  }
}

TEST(PreTurnAcceleratorTest,
     CascadeStaticCandidatesConcurrencyCapMarginBoundaryAndEmptyArgsBuilder) {
  std::atomic<int> in_flight{0};
  std::atomic<int> max_in_flight{0};
  auto track_enter = [&]() {
    const int cur = in_flight.fetch_add(1) + 1;
    int prev = max_in_flight.load();
    while (cur > prev && !max_in_flight.compare_exchange_weak(prev, cur)) {
    }
  };

  auto make_tool = [&](std::string name) {
    return std::make_shared<AsyncFakeTool>(
        std::move(name),
        [&](std::string_view args, std::string_view,
            const CancelToken&) -> asio::awaitable<std::string> {
          track_enter();
          auto exec = co_await asio::this_coro::executor;
          asio::steady_timer timer(exec, 20ms);
          co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
          in_flight.fetch_sub(1);
          co_return json{{"echo", json::parse(args)}}.dump();
        });
  };

  auto t_primary = make_tool("primary_tool");
  auto t_sub1 = make_tool("sub_tool_1");
  auto t_sub2 = make_tool("sub_tool_2");
  auto t_empty_args = make_tool("empty_args_tool");

  // Exact IEEE-754 boundary: 0.70 - 0.50 == 0.19999999999999996 < 0.20
  // without epsilon; must still pass min_margin = 0.20 as Direct Hit.
  auto backend = std::make_shared<FakeDecisionBackend>(
      [](DecisionRequest, const CancelToken&) -> asio::awaitable<DecisionResult> {
        DecisionResult res;
        res.answers.emplace(
            "pick_entity",
            DecisionAnswer{.payload = ChoiceAnswer{
                               .choice = "e1",
                               .confidence = 0.80,
                               .probabilities = {{"e1", 0.70},
                                                 {"e2", 0.50},
                                                 {"none", 0.05}}}});
        co_return res;
      });

  ToolWarmupRule up;
  up.id = "pick_entity";
  up.instructions = "Pick entity.";
  up.question_mode = WarmupQuestionMode::kChoice;
  up.tool = t_primary;
  up.min_confidence = 0.70;
  up.min_probability = 0.70;
  up.min_margin = 0.20;
  up.ambiguous_min_probability = 0.35;
  up.static_candidates = {
      {.key = "e1", .description = "E1", .args_json = R"({"id":"e1"})"},
      {.key = "e2", .description = "E2", .args_json = R"({"id":"e2"})"},
  };
  up.cascade_tools.push_back(CascadeToolSpec{
      .id = "empty_builder_cascade",
      .tool = t_empty_args,
      .args_builder = [](const WarmupCandidate&) { return std::string(); },
  });

  ToolWarmupRule dep_multi;
  dep_multi.id = "dep_static_candidates";
  dep_multi.depends_on = "pick_entity";
  dep_multi.static_candidates = {
      {.key = "sub1",
       .tool_name = "sub_tool_1",
       .args_json = R"({"target":"{{warmup.pick_entity.choice}}","slot":1})"},
      {.key = "sub2",
       .tool_name = "sub_tool_2",
       .args_json = R"({"target":"{{upstream.choice}}","slot":2})"},
  };

  PreTurnAcceleratorConfig cfg;
  cfg.decision_backend = backend;
  cfg.warmup_max_concurrency = 1;
  cfg.warmup_timeout = 500ms;
  cfg.warmup_rules.push_back(std::move(up));
  cfg.warmup_rules.push_back(std::move(dep_multi));
  ASSERT_TRUE(PreTurnAccelerator::ValidateConfig(cfg).ok());

  PreTurnAccelerator accel(std::move(cfg));
  auto conv = std::make_shared<testing::FakeConversation>(
      std::deque<std::string>{}, std::vector<std::string>{});
  PreTurnRequest req;
  req.decision_input = DecisionInput::FromText("Check E1.");
  req.conversation = conv;
  req.extra_tools = {t_sub1, t_sub2};

  const PreTurnResult res = RunAccelerator(accel, req);

  // Boundary margin 0.70 - 0.50 >= 0.20 succeeded as Direct Hit.
  ASSERT_TRUE(res.resolved_choices.contains("pick_entity"));
  EXPECT_EQ(res.resolved_choices.at("pick_entity"), "e1");
  EXPECT_TRUE(res.ambiguous_resolutions.empty());

  // warmup_max_concurrency == 1 strictly serialized primary + cascade tools.
  EXPECT_EQ(max_in_flight.load(), 1);
  EXPECT_EQ(t_empty_args->invoke_count(), 0);
  EXPECT_EQ(res.injected_warmup_count, 3u);
  ASSERT_EQ(res.warmups.size(), 4u);

  EXPECT_EQ(res.warmups[0].rule_id, "pick_entity");
  EXPECT_EQ(res.warmups[0].outcome, WarmupStatus::kExecutedAndInjected);
  EXPECT_EQ(res.warmups[1].rule_id, "empty_builder_cascade");
  EXPECT_EQ(res.warmups[1].outcome, WarmupStatus::kSkippedInvalidArgs);
  EXPECT_EQ(res.warmups[2].rule_id, "dep_static_candidates");
  EXPECT_EQ(res.warmups[2].outcome, WarmupStatus::kExecutedAndInjected);
  EXPECT_EQ(json::parse(res.warmups[2].args_json),
            json({{"target", "e1"}, {"slot", 1}}));
  EXPECT_EQ(res.warmups[3].rule_id, "dep_static_candidates");
  EXPECT_EQ(res.warmups[3].outcome, WarmupStatus::kExecutedAndInjected);
  EXPECT_EQ(json::parse(res.warmups[3].args_json),
            json({{"target", "e1"}, {"slot", 2}}));
  EXPECT_EQ(conv->synthetic_exchanges().size(), 3u);
}

}  // namespace
}  // namespace agentflow::accelerator
