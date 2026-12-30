// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/pre_turn_rules.h
//
// Declarative rule, candidate, attachment resolver, and ambiguity data types
// for PreTurnAccelerator. Included transitively by pre_turn_accelerator.h.
#ifndef AGENTFLOW_ACCELERATOR_PRE_TURN_RULES_H_
#define AGENTFLOW_ACCELERATOR_PRE_TURN_RULES_H_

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

#include "agentflow/core/cancel.h"
#include "agentflow/core/state.h"
#include "agentflow/inference/decision_backend.h"
#include "agentflow/skills/skill_library.h"
#include "agentflow/skills/skill_tools.h"
#include "agentflow/tools/tool.h"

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
  // Optional pass-through payload (e.g. formatted index line) returned verbatim
  // in PreTurnResult::selected_candidates when selected.
  std::string metadata;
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

// Context passed to Phase 0 asynchronous candidate resolvers before assembling
// the merged DecisionRequest.
struct AsyncCandidateResolverContext {
  // Reference to PreTurnRequest::decision_input (outlives Run()).
  const DecisionInput& decision_input;
  // Concatenated plain-text query extracted from `decision_input`:
  // empty when `decision_input.is_raw_json` is true; otherwise non-empty
  // kText parts joined by "\n".
  std::string query_text;
  // Non-owning session/graph State pointer from PreTurnRequest (may be null).
  const State* state = nullptr;
  // Optional turn identifier from PreTurnRequest::turn_id.
  std::string turn_id;
};

using AsyncCandidateResolver = std::function<
    asio::awaitable<absl::StatusOr<std::vector<WarmupCandidate>>>(
        const AsyncCandidateResolverContext& ctx,
        const CancelToken& cancel)>;

struct CandidateRecallRecord {
  std::string rule_id;
  std::size_t recalled_count = 0;
  bool degraded = false;
  double latency_ms = 0.0;
  absl::Status status = absl::OkStatus();
};

// Declarative read-only tool candidate source executed in Phase 0.
struct ToolCandidateSource {
  // Required read-only tool name (verified via is_read_only_tool).
  std::string tool_name;
  std::string query_arg = "query";
  std::string limit_arg = "limit";
  std::size_t top_k = 12;
  // Optional static JSON object merged into tool invocation arguments.
  std::string extra_args_json;
  // Response parsing fields (unwraps MCP content[].text / structuredContent).
  std::string candidates_field = "skills";
  std::string key_field = "slug";
  std::string description_field = "description";
  std::string metadata_field = "index_line";
  std::string args_field;
  std::string args_key_param;
};

enum class WarmupAction {
  // Execute matched read-only tool(s) and inject synthetic ToolExchange.
  kExecuteTool,
  // Record selected candidates (with metadata) in
  // PreTurnResult::selected_candidates without executing downstream tools.
  kSelectOnly,
};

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
  WarmupAction action = WarmupAction::kExecuteTool;

  // Optional direct binding to a read-only agentflow::Tool. Takes precedence
  // over resolving `tool_name` from PreTurnRequest::extra_tools/tool_registry
  // when candidate.tool_name is empty or matches tool->Schema().name.
  std::shared_ptr<Tool> tool;
  // Default read-only tool name for candidates whose own tool_name is empty.
  std::string tool_name;

  // Candidate sources (composed in order: static -> async_recalled ->
  // state_json -> state_fn -> skill_source, deduplicated by candidate key).
  std::vector<WarmupCandidate> static_candidates;
  std::optional<ToolCandidateSource> tool_candidate_source;
  AsyncCandidateResolver async_candidate_resolver;
  // Per-rule timeout for `async_candidate_resolver`.
  // > 0ms enforces an independent deadline; <= 0ms disables the per-rule
  // timer (still bounded by the outer CancelToken).
  std::chrono::milliseconds candidate_resolve_timeout{250};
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

}  // namespace agentflow::accelerator

#endif  // AGENTFLOW_ACCELERATOR_PRE_TURN_RULES_H_
