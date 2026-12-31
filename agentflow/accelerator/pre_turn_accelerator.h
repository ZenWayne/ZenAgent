// agentflow/accelerator/pre_turn_accelerator.h
//
// Business-agnostic declarative Pre-Turn acceleration pipeline built on
// IDecisionBackend (ZEN-1), ModelCatalog (ZEN-1), and Asio structured
// concurrency (ZEN-2 GatherTuple / FanOutGather):
//
//   1. Concurrent Turn-Start Fan-Out:
//      Dispatches optional asynchronous attachment resolution concurrently via
//      GatherTuple alongside the decision pipeline (Phase 0 concurrent
//      FanOutGather of ToolWarmupRule::async_candidate_resolver -> single
//      merged IDecisionBackend::Evaluate combining ModelRouteRule and every
//      active ToolWarmupRule).
//   2. ModelRouteRule:
//      Maps a Score or Choice decision answer to a candidate
//      `turn_model_override`, then strictly arbitrates via
//      ModelCatalog::ResolveEffectiveModel (user_locked_model >
//      turn_model_override > default_model, plus same-family vision fallback
//      when `has_image` is true).
//   3. ToolWarmupRule (unifying Skill preloading and read-only data prefetch):
//      Extracts candidates statically or dynamically from State / SkillLibrary;
//      for Choice rules, optionally evaluates 3-zone + Margin resolution
//      (Direct Hit / Ambiguous / Miss), emitting structured AmbiguousResolution
//      entries when mid-confidence or margin-ambiguous; on high-confidence
//      unique hits, expands any declared `cascade_tools` and `depends_on`
//      downstream rules, concurrently executes all matched read-only
//      agentflow::Tool instances via FanOutGather, injects successful results
//      in deterministic order via IConversation::InjectSyntheticToolExchange,
//      and invokes tool event hooks / EventEmitter.
//   4. Strict Fail-Open:
//      Timeouts, cancellations, backend failures, low confidence, throwing
//      extractors/resolvers/tools, or unsupported injection NEVER abort a turn.
#ifndef AGENTFLOW_ACCELERATOR_PRE_TURN_ACCELERATOR_H_
#define AGENTFLOW_ACCELERATOR_PRE_TURN_ACCELERATOR_H_

#include <chrono>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/awaitable.hpp>

#include "agentflow/accelerator/pre_turn_rules.h"
#include "agentflow/core/cancel.h"
#include "agentflow/core/event.h"
#include "agentflow/core/state.h"
#include "agentflow/inference/chat_backend.h"
#include "agentflow/inference/decision_backend.h"
#include "agentflow/inference/model_catalog.h"
#include "agentflow/tools/tool.h"
#include "agentflow/tools/tool_registry.h"

namespace agentflow::accelerator {

// ── Tool Event Hooks & Audit Records ─────────────────────────────────────────

struct WarmupToolCallEvent {
  std::string rule_id;
  std::string candidate_key;
  std::string call_id;
  std::string tool_name;
  std::string args_json;
};

struct WarmupToolReturnEvent {
  std::string rule_id;
  std::string candidate_key;
  std::string call_id;
  std::string tool_name;
  std::string args_json;
  std::string result_json;
  bool injected = false;
};

struct ToolEventHooks {
  std::function<void(const WarmupToolCallEvent&)> on_tool_call;
  std::function<void(const WarmupToolReturnEvent&)> on_tool_return;
};

enum class WarmupStatus {
  kExecutedAndInjected,
  kExecutedWithoutConversation,
  kSkippedNotReadOnly,
  kSkippedToolNotFound,
  kSkippedInvalidArgs,
  kSkippedDuplicate,
  kSkippedInjectionUnsupported,
  kExecutionFailed,
  kExecutionTimedOut,
  kExecutionCancelled,
  kRejectedByValidator,
  kInjectionFailed,
};

std::string_view ToString(WarmupStatus status) noexcept;

struct WarmupExecutionRecord {
  std::string rule_id;
  std::string candidate_key;
  std::string call_id;
  std::string tool_name;
  std::string args_json;
  std::string result_json;
  double confidence = 0.0;
  double probability = 0.0;
  WarmupStatus outcome = WarmupStatus::kExecutionFailed;
  absl::Status status = absl::OkStatus();
  bool injected = false;
  // Non-empty when triggered via `cascade_tools` or `depends_on` from an
  // upstream rule's unique Direct Hit.
  std::string upstream_rule_id;
};

struct SelectedCandidateRecord {
  std::string rule_id;
  WarmupCandidate candidate;
  double confidence = 0.0;
  double probability = 0.0;
};

// ── PreTurnAccelerator Config, Request & Result ──────────────────────────────

struct PreTurnAcceleratorConfig {
  std::shared_ptr<IDecisionBackend> decision_backend;
  std::shared_ptr<const ModelCatalog> model_catalog;

  std::optional<ModelRouteRule> model_route_rule;
  std::vector<ToolWarmupRule> warmup_rules;

  // Optional per-call deadline override passed to IDecisionBackend::Evaluate.
  std::optional<std::chrono::milliseconds> decision_timeout_override;

  // Concurrency and deadline controls for multi-way read-only warmup execution.
  // warmup_max_concurrency == 0 launches all matched warmups concurrently.
  // warmup_timeout == 0ms disables the extra FanOutGather timeout.
  std::size_t warmup_max_concurrency = 0;
  std::chrono::milliseconds warmup_timeout{500};

  // Optional safety guard verifying a tool name is explicitly authorized as
  // read-only before pre-execution. Null allows all tools bound by rules.
  std::function<bool(std::string_view tool_name)> is_read_only_tool;

  // Node ID reported when emitting TraceEvents via EventEmitter.
  std::string event_node_id = "pre_turn_accelerator";
};

struct PreTurnRequest {
  // Decision input representing the incoming turn (text, multimodal parts, or
  // structured JSON state).
  DecisionInput decision_input;

  // Model arbitration inputs (strictly arbitrated via ModelCatalog).
  std::string user_locked_model;
  std::string default_model;
  bool has_image = false;

  // Optional graph/session state for dynamic ToolWarmupRule candidate
  // extraction. Non-owning; must outlive Run().
  const State* state = nullptr;

  // Optional target conversation for InjectSyntheticToolExchange.
  // When non-null and SupportsSyntheticToolExchange() == false, warmup tools
  // are skipped cleanly (Fail-Open) without wasted I/O.
  std::shared_ptr<IConversation> conversation;

  // Optional per-turn / per-session tool sources (extra_tools take precedence
  // over tool_registry on name collisions, matching AgentNode).
  std::shared_ptr<ToolRegistry> tool_registry;
  std::vector<std::shared_ptr<Tool>> extra_tools;

  // Optional asynchronous attachment resolver executed concurrently with
  // IDecisionBackend::Evaluate at Turn start.
  AttachmentResolver attachment_resolver;

  // Optional observability emitter and/or lightweight tool event hooks fired
  // for every successfully executed & injected warmup exchange.
  EventEmitter* event_emitter = nullptr;
  ToolEventHooks tool_hooks;

  // Optional turn identifier used to tag generated synthetic call_ids.
  std::string turn_id;
};

struct PreTurnResult {
  // Final effective model strictly arbitrated via ModelCatalog.
  ModelResolutionResult model_resolution;
  // Raw System 1 suggestion produced by ModelRouteRule before arbitration.
  std::string turn_model_override;
  // True iff ModelRouteRule produced a valid, sufficiently confident override.
  bool route_applied = false;

  // Effective image presence combining PreTurnRequest::has_image, inline image
  // parts in decision_input, and AttachmentResolveResult::has_image.
  bool has_image = false;

  // Populated iff IDecisionBackend::Evaluate was invoked.
  bool decision_invoked = false;
  DecisionResult decision_result;

  // Populated iff PreTurnRequest::attachment_resolver was configured.
  std::optional<absl::StatusOr<AttachmentResolveResult>> attachment_result;

  // Deterministic audit trail of Phase 0 AsyncCandidateResolver executions
  // (ordered by declaration index of eligible rules in config_.warmup_rules).
  std::vector<CandidateRecallRecord> candidate_recalls;

  // Deterministic audit trail of all matched warmup candidates (including
  // cascaded / dependent warmups).
  std::vector<WarmupExecutionRecord> warmups;
  std::size_t injected_warmup_count = 0;

  // Selected candidates produced by WarmupAction::kSelectOnly rules (preserving
  // WarmupCandidate::metadata without executing downstream tools).
  std::vector<SelectedCandidateRecord> selected_candidates;

  // Winning candidate key per upstream rule that achieved a high-confidence
  // unique Direct Hit (rule_id -> candidate key).
  std::map<std::string, std::string> resolved_choices;

  // Structured ambiguity records produced by Choice warmup rules landing in
  // the mid-confidence or insufficient-margin zone (no warmup executed).
  std::vector<AmbiguousResolution> ambiguous_resolutions;

  // Pre-formatted temporary per-turn context block derived from
  // `ambiguous_resolutions` for injection into the current turn's prompt
  // (empty when `ambiguous_resolutions` is empty).
  std::string ambiguous_context_prompt;

  std::chrono::milliseconds elapsed{0};

  // Formats `ambiguous_resolutions` into a deterministic, business-agnostic
  // temporary context block (returns empty string when none exist).
  std::string FormatAmbiguousContextPrompt() const;

  // Builds single-turn SendOptions for the upcoming IConversation::SendAsync.
  // Sets `model_override` when `model_resolution.effective_model` is non-empty
  // and differs from `sticky_model`.
  SendOptions BuildSendOptions(std::string_view sticky_model = "",
                               bool allow_tools = true) const;
};

class PreTurnAccelerator {
 public:
  explicit PreTurnAccelerator(PreTurnAcceleratorConfig config);

  // Validates rule configuration (unique question IDs, valid thresholds, valid
  // Score/Choice constraints, non-negative timeouts).
  static absl::Status ValidateConfig(const PreTurnAcceleratorConfig& config);

  // Executes the complete Pre-Turn pipeline on the caller's executor
  // (typically a session's ActorStrand):
  //   Phase 0+1: Concurrent GatherTuple(
  //                Phase 0 AsyncCandidateResolver FanOutGather -> Evaluate,
  //                attachment_resolver)
  //   Phase 2:   ModelRouteRule + ModelCatalog::ResolveEffectiveModel arbitration
  //   Phase 3:   Multi-way concurrent FanOutGather of matched read-only warmup
  //              tools -> deterministic InjectSyntheticToolExchange + hooks
  //
  // Strict Fail-Open: never throws; returns partial/default PreTurnResult on
  // any error, timeout, or cancellation.
  asio::awaitable<PreTurnResult> Run(const PreTurnRequest& request,
                                     const CancelToken& cancel = {}) const;

  const PreTurnAcceleratorConfig& config() const noexcept { return config_; }

 private:
  static std::string NextCallId(std::string_view turn_id, std::size_t index);

  PreTurnAcceleratorConfig config_;
};

}  // namespace agentflow::accelerator

#endif  // AGENTFLOW_ACCELERATOR_PRE_TURN_ACCELERATOR_H_
