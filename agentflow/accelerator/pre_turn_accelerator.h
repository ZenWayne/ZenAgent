// agentflow/accelerator/pre_turn_accelerator.h
//
// Business-agnostic declarative Pre-Turn acceleration pipeline built on
// IDecisionBackend (ZEN-1), ModelCatalog (ZEN-1), and Asio structured
// concurrency (ZEN-2 GatherTuple / FanOutGather):
//
//   1. Concurrent Turn-Start Fan-Out:
//      Dispatches optional asynchronous attachment resolution and a SINGLE
//      merged IDecisionBackend::Evaluate call (combining ModelRouteRule and
//      every active ToolWarmupRule) concurrently via GatherTuple.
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
#include <cstdint>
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

#include "agentflow/core/cancel.h"
#include "agentflow/core/event.h"
#include "agentflow/core/state.h"
#include "agentflow/inference/chat_backend.h"
#include "agentflow/inference/decision_backend.h"
#include "agentflow/inference/model_catalog.h"
#include "agentflow/skills/skill_library.h"
#include "agentflow/skills/skill_tools.h"
#include "agentflow/tools/tool.h"
#include "agentflow/tools/tool_registry.h"

namespace agentflow::accelerator {

// ── Attachment Resolution Seam ───────────────────────────────────────────────

struct AttachmentResolveResult {
  // True when resolved attachments contain at least one image (triggers
  // same-family vision degradation in ModelCatalog::ResolveEffectiveModel).
  bool has_image = false;
  // Opaque caller-defined payload / serialized manifest returned verbatim.
  std::string resolved_payload_json;
};

using AttachmentResolver = std::function<
    asio::awaitable<absl::StatusOr<AttachmentResolveResult>>(
        const CancelToken& cancel)>;

// ── ModelRouteRule ───────────────────────────────────────────────────────────

enum class ModelRouteMode {
  kScore,
  kChoice,
};

// Maps a continuous expected ScoreAnswer::score to a candidate model name.
// Among all bands with `score >= min_score`, the band with the highest
// `min_score` wins.
struct ScoreModelBand {
  double min_score = 0.0;
  // Candidate model name; empty string means "no override (keep default)".
  std::string model;
};

struct ModelRouteRule {
  // Question ID placed in the merged DecisionRequest::questions map.
  std::string id = "model_route";
  ModelRouteMode mode = ModelRouteMode::kScore;
  std::string instructions;

  // Minimum answer confidence in [0.0, 1.0] required to apply override.
  double min_confidence = 0.70;

  // Score mode configuration (requires 2..255 non-empty level descriptions).
  std::vector<std::string> score_levels;
  std::vector<ScoreModelBand> score_bands;

  // Choice mode configuration (requires 2..255 non-empty option entries).
  std::map<std::string, std::string> choice_options;
  // Maps winning option key -> candidate model name. Unmapped key or empty
  // model string means "no override (keep default)".
  std::map<std::string, std::string> choice_to_model;
  // Optional minimum winning choice probability in [0.0, 1.0]; 0.0 disables.
  double min_probability = 0.0;

  // When true and `PreTurnRequest::user_locked_model` is non-empty, omit the
  // model-route question from the decision RPC (ModelCatalog still resolves
  // user_locked_model + same-family vision fallback).
  bool skip_when_user_locked = true;
};

// ── ToolWarmupRule ───────────────────────────────────────────────────────────

struct WarmupCandidate {
  // Unique option key within the rule (non-empty).
  std::string key;
  // Description fed into the DecisionQuestion criteria (non-empty; defaults to
  // `key` if left empty when building dynamic candidates).
  std::string description;
  // Read-only tool name to invoke; if empty, falls back to
  // ToolWarmupRule::tool_name (or ToolWarmupRule::tool->Schema().name).
  std::string tool_name;
  // Valid JSON object string passed to Tool::Invoke and
  // InjectSyntheticToolExchange. Empty falls back to args_builder or "{}".
  std::string args_json;
};

// Dynamic candidate extractor reading from graph/session State.
using StateCandidateExtractor =
    std::function<std::vector<WarmupCandidate>(const State&)>;

// Declarative JSON-backed State candidate extractor (zero lambdas needed).
struct StateJsonCandidateSource {
  // Dotted path inside a JSON-backed State pointing to an array of objects or
  // strings (e.g. "context.resources").
  std::string array_path;
  // Field names used when array elements are JSON objects.
  std::string key_field = "id";
  std::string description_field = "description";
  // Optional field holding a JSON object of tool arguments.
  std::string args_field;
  // When `args_field` is absent/empty and `args_key_param` is non-empty,
  // constructs `{"<args_key_param>": "<key>"}`.
  std::string args_key_param;
  // Optional tool name override (falls back to ToolWarmupRule::tool_name).
  std::string tool_name;
};

// Declarative SkillLibrary candidate source for automatic skill preloading.
struct SkillLibraryCandidateSource {
  std::shared_ptr<const skills::SkillLibrary> library;
  // Optional subset of visible skill names; empty extracts all loaded skills.
  std::vector<std::string> visible_skills;
  // Tool name invoked for each selected skill (defaults to "load_skill").
  std::string tool_name = std::string(skills::kLoadSkillToolName);
};

enum class WarmupQuestionMode {
  // Automatically selects Noul for 1 candidate (when !include_none_option) or
  // Choice for >= 2 options.
  kAuto,
  // Always emits a ChoiceQuestion (adds `none_option_key` when
  // `include_none_option` is true so even 1 candidate forms a valid 2-option
  // closed set).
  kChoice,
  // Emits a single NoulQuestion (requires exactly 1 candidate).
  kNoul,
};

struct CascadeToolSpec {
  // Optional identifier used in WarmupExecutionRecord::rule_id and hooks.
  // Defaults to "<upstream_rule_id>:<tool_name>" when empty.
  std::string id;
  // Optional direct binding to a read-only agentflow::Tool. Takes precedence
  // over resolving `tool_name` from PreTurnRequest::extra_tools/tool_registry.
  std::shared_ptr<Tool> tool;
  // Read-only tool name to invoke; if empty, falls back to
  // `tool->Schema().name`.
  std::string tool_name;
  // Optional JSON object template for tool arguments. String values support
  // JSON-safe placeholder substitution for `{{warmup.<upstream_rule_id>.choice}}`
  // and `{{upstream.choice}}`.
  std::string args_template_json;
  // When `args_template_json` is empty and this is non-empty, constructs
  // `{"<args_from_upstream_key_param>": "<upstream_key>"}`.
  std::string args_from_upstream_key_param;
  // Optional custom args builder receiving the upstream winning candidate when
  // `args_template_json` and `args_from_upstream_key_param` are empty.
  std::function<std::string(const WarmupCandidate&)> args_builder;
  // Optional result validator for this cascaded tool.
  std::function<bool(std::string_view result_json)> result_validator;
};

struct ToolWarmupRule {
  // Unique question ID placed in the merged DecisionRequest::questions map.
  std::string id;
  std::string instructions;
  WarmupQuestionMode question_mode = WarmupQuestionMode::kAuto;

  // Optional direct binding to a read-only agentflow::Tool. Takes precedence
  // over resolving `tool_name` from PreTurnRequest::extra_tools/tool_registry
  // when candidate.tool_name is empty or matches tool->Schema().name.
  std::shared_ptr<Tool> tool;
  // Default read-only tool name for candidates whose own tool_name is empty.
  std::string tool_name;

  // Candidate sources (composed in order: static -> state_json -> state_fn ->
  // skill_source, deduplicated by candidate key).
  std::vector<WarmupCandidate> static_candidates;
  std::optional<StateJsonCandidateSource> state_json_source;
  StateCandidateExtractor state_extractor;
  std::optional<SkillLibraryCandidateSource> skill_source;

  // Optional custom args builder called when candidate.args_json is empty.
  // Must return a valid JSON object string.
  std::function<std::string(const WarmupCandidate&)> args_builder;

  // Confidence & probability thresholds (in [0.0, 1.0]).
  double min_confidence = 0.70;
  double min_probability = 0.70;

  // Optional 3-zone + Margin disambiguation controls for ChoiceQuestion rules:
  //   - Direct Hit: confidence >= min_confidence, winning option != none,
  //     top1_prob >= min_probability, and (when min_margin > 0)
  //     (top1_prob - top2_prob) >= min_margin.
  //   - Ambiguous: not a Direct Hit and winning option != none, while either
  //     top1_prob >= ambiguous_min_probability (when > 0) or min_margin > 0
  //     blocked an otherwise qualifying hit. Skips warmup and emits a
  //     structured AmbiguousResolution.
  //   - Miss: winning option == none or below ambiguous_min_probability.
  //     Silent Fail-Open (no warmup, no disambiguation hint).
  double ambiguous_min_probability = 0.0;
  double min_margin = 0.0;
  std::size_t ambiguous_max_candidates = 3;
  std::string ambiguous_prompt_hint;

  // Two-phase cascading warmup (Dependent Warmup):
  //   1. Downstream rule mode: set `depends_on` to an upstream rule's ID.
  //      The downstream rule emits no DecisionQuestion of its own and triggers
  //      if and only if the upstream rule achieves a high-confidence unique
  //      Direct Hit. Arguments are resolved in priority order:
  //      `args_template_json` (supporting `{{warmup.<rule_id>.choice}}` and
  //      `{{upstream.choice}}`) -> `args_from_upstream_key_param` ->
  //      `args_builder` -> "{}".
  //   2. Inline cascade mode: attach `cascade_tools` directly to an upstream
  //      rule; they trigger under the exact same unique Direct Hit condition.
  std::string depends_on;
  std::string args_from_upstream_key_param;
  std::string args_template_json;
  std::vector<CascadeToolSpec> cascade_tools;

  // Maximum number of candidates this rule may trigger concurrently in one turn.
  // For ChoiceQuestion with max_selected > 1, selects top-K non-"none" options
  // whose probability >= min_probability (requires answer.confidence >=
  // min_confidence).
  std::size_t max_selected = 1;

  // For ChoiceQuestion: include a sentinel "none" option so the model can
  // decline warmup cleanly.
  bool include_none_option = true;
  std::string none_option_key = "none";
  std::string none_option_description =
      "None of the candidates apply; do not pre-execute any tool.";

  // Optional criteria hints used when emitting a NoulQuestion.
  std::string noul_true_criteria;
  std::string noul_false_criteria;

  // Optional predicate verifying a tool's returned payload before injecting it
  // into conversation history (e.g. skip injection if tool returned an error
  // envelope). Null means accept any non-throwing tool output.
  std::function<bool(std::string_view result_json)> result_validator;
};

// ── Ambiguous Choice Resolution ──────────────────────────────────────────────

struct AmbiguousCandidate {
  std::string key;
  std::string description;
  double probability = 0.0;
};

struct AmbiguousResolution {
  std::string rule_id;
  double confidence = 0.0;
  // Probability gap between top-1 and top-2 non-none candidates (equals top-1
  // when only one non-none candidate is present).
  double margin = 0.0;
  // Top-K non-none candidates sorted by probability descending (capped at
  // ToolWarmupRule::ambiguous_max_candidates).
  std::vector<AmbiguousCandidate> candidates;
  // Optional caller-provided hint from ToolWarmupRule::ambiguous_prompt_hint.
  std::string prompt_hint;
};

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

  // Deterministic audit trail of all matched warmup candidates (including
  // cascaded / dependent warmups).
  std::vector<WarmupExecutionRecord> warmups;
  std::size_t injected_warmup_count = 0;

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
  //   Phase 1: Concurrent GatherTuple(attachment_resolver, Evaluate(merged))
  //   Phase 2: ModelRouteRule + ModelCatalog::ResolveEffectiveModel arbitration
  //   Phase 3: Multi-way concurrent FanOutGather of matched read-only warmup
  //            tools -> deterministic InjectSyntheticToolExchange + hooks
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
