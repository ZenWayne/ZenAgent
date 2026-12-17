// agentflow/accelerator/event_triage.h
//
// Business-agnostic declarative asynchronous event triage operator built on
// IDecisionBackend. Classifies an incoming generic event payload + active goal
// context into a universal 3-way continuation action:
//
//   - kRunWithTools : Resume the agent turn with tools enabled.
//   - kRunTextOnly  : Resume the agent turn in text-only mode (allow_tools=false).
//   - kDefer        : Defer the event without triggering an immediate turn.
//
// Strict Fail-Open contract:
//   - Timeouts, cancellations, missing/throwing backends, malformed input, or
//     low-confidence answers NEVER throw or drop critical work; they safely
//     fall back to `rule.fallback_action` (default: kRunWithTools).
//   - Continuation policy gate: when `input.allow_tools_by_policy == false`,
//     kRunWithTools is always downgraded to kRunTextOnly so triage can never
//     escalate beyond the agent's explicit continuation policy.
#ifndef AGENTFLOW_ACCELERATOR_EVENT_TRIAGE_H_
#define AGENTFLOW_ACCELERATOR_EVENT_TRIAGE_H_

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include <asio/awaitable.hpp>

#include "agentflow/core/cancel.h"
#include "agentflow/inference/chat_backend.h"
#include "agentflow/inference/decision_backend.h"

namespace agentflow::accelerator {

inline constexpr std::string_view kTriageChoiceRunWithTools = "run_with_tools";
inline constexpr std::string_view kTriageChoiceRunTextOnly = "run_text_only";
inline constexpr std::string_view kTriageChoiceDefer = "defer";

enum class EventTriageAction {
  kRunWithTools,
  kRunTextOnly,
  kDefer,
};

std::string_view ToString(EventTriageAction action) noexcept;

enum class EventTriageFallbackReason {
  kNone,
  kBackendUnavailable,
  kInvalidRule,
  kInvalidInput,
  kTimeout,
  kCancelled,
  kTransportError,
  kProtocolError,
  kInvalidRequest,
  kMissingAnswer,
  kLowConfidence,
  kLowProbability,
  kUnknownChoice,
};

std::string_view ToString(EventTriageFallbackReason reason) noexcept;

// Generic external event envelope + active goal context.
// Contains no domain- or application-specific fields.
struct EventTriageInput {
  // Generic event payload (plain text or serialized JSON envelope).
  std::string event_payload;
  // Optional generic event type / channel metadata (never branched on by core).
  std::string event_type;
  // Active user/session goal context (e.g. authorized objective summary).
  std::string goal_context;
  // Optional multimodal input parts attached to the event (e.g. preview image).
  std::vector<DecisionInputPart> extra_parts;
  // Explicit continuation policy gate: when false, kRunWithTools is downgraded
  // to kRunTextOnly (including on Fail-Open fallback).
  bool allow_tools_by_policy = true;
};

// Declarative configuration for 3-way event triage via IDecisionBackend.
struct EventTriageRule {
  // Question ID in DecisionRequest::questions.
  std::string question_id = "event_triage";
  // Overall instruction for the 3-way ChoiceQuestion.
  std::string instructions =
      "Classify how the agent should handle this incoming asynchronous event "
      "given the active goal context.";
  // Option criteria descriptions for the three canonical actions.
  std::string run_with_tools_criteria =
      "The event requires invoking tools or performing further multi-step "
      "actions to advance the active goal.";
  std::string run_text_only_criteria =
      "The event can be summarized or answered directly in text without "
      "calling any tools.";
  std::string defer_criteria =
      "The event is an intermediate progress update or non-actionable signal "
      "that should be deferred without triggering an immediate turn.";

  // Minimum answer confidence in [0.0, 1.0] required to accept the model's
  // choice. Below this threshold, Fail-Open returns `fallback_action`.
  double min_confidence = 0.70;
  // Optional minimum winning option probability in [0.0, 1.0]; 0.0 disables.
  double min_probability = 0.0;
  // Fail-Open action returned on timeout, error, missing backend, or low
  // confidence.
  EventTriageAction fallback_action = EventTriageAction::kRunWithTools;
  // Optional per-call hard timeout override; falls back to backend default.
  std::optional<std::chrono::milliseconds> timeout_override;
};

struct EventTriageResult {
  EventTriageAction action = EventTriageAction::kRunWithTools;
  // True when Fail-Open fallback produced `action` instead of an accepted
  // decision answer.
  bool degraded = false;
  // True when `allow_tools_by_policy == false` downgraded kRunWithTools to
  // kRunTextOnly.
  bool policy_downgraded = false;
  EventTriageFallbackReason fallback_reason = EventTriageFallbackReason::kNone;
  double confidence = 0.0;
  double probability = 0.0;
  DecisionResult decision_result;
  std::chrono::milliseconds elapsed{0};

  // Convenience mapping to single-turn SendOptions when `action != kDefer`.
  SendOptions ToSendOptions(std::string model_override = "") const {
    SendOptions opts;
    opts.model_override = std::move(model_override);
    opts.allow_tools = (action == EventTriageAction::kRunWithTools);
    return opts;
  }
};

class EventTriage {
 public:
  explicit EventTriage(std::shared_ptr<IDecisionBackend> backend,
                       EventTriageRule rule = {});

  // Validates `rule` parameters (non-empty question_id/instructions/criteria,
  // finite thresholds in [0.0, 1.0]).
  static absl::Status ValidateRule(const EventTriageRule& rule);

  // Pure helper constructing the 3-way Choice DecisionRequest.
  static absl::StatusOr<DecisionRequest> BuildRequest(
      const EventTriageInput& input, const EventTriageRule& rule);

  // Pure helper interpreting a DecisionResult into an EventTriageResult with
  // confidence/probability gating, Fail-Open fallback, and policy enforcement.
  static EventTriageResult InterpretResult(const DecisionResult& decision,
                                           const EventTriageRule& rule,
                                           bool allow_tools_by_policy = true);

  // Evaluates `input` via `backend_` with strict Fail-Open guarantees. Never
  // throws.
  asio::awaitable<EventTriageResult> Evaluate(
      const EventTriageInput& input,
      const CancelToken& cancel = {}) const;

  const EventTriageRule& rule() const noexcept { return rule_; }

 private:
  std::shared_ptr<IDecisionBackend> backend_;
  EventTriageRule rule_;
};

}  // namespace agentflow::accelerator

#endif  // AGENTFLOW_ACCELERATOR_EVENT_TRIAGE_H_
