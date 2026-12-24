// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/foreground_route_triage.h
//
// Business-agnostic declarative 3-way foreground sub-session routing/exit
// triage operator built on IDecisionBackend. Classifies each incoming user
// turn while a foreground delegated sub-session is active into a universal
// 3-way routing action:
//
//   - kContinueDelegate : Keep routing the user turn to the delegated
//                         sub-session.
//   - kCompleteToParent : Return control to the parent session as completed.
//   - kAbortToParent    : Abort/pop the delegated sub-session and return
//                         control to the parent session.
//
// Supports general-purpose subagents via an optional per-delegation dynamic
// `exit_criteria` field in ForegroundRouteInput, allowing a single reusable
// ForegroundRouteRule to arbitrate arbitrary temporary subtask boundaries.
//
// Strict Fail-Open contract:
//   - Timeouts, cancellations, missing/throwing backends, malformed input,
//     invalid rules, unknown choices, or low-confidence/low-probability
//     answers NEVER throw or block the turn; they safely fall back to
//     `rule.fallback_action` (default: kContinueDelegate) with `degraded=true`.
#ifndef AGENTFLOW_ACCELERATOR_FOREGROUND_ROUTE_TRIAGE_H_
#define AGENTFLOW_ACCELERATOR_FOREGROUND_ROUTE_TRIAGE_H_

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/awaitable.hpp>

#include "agentflow/core/cancel.h"
#include "agentflow/inference/decision_backend.h"

namespace agentflow::accelerator {

inline constexpr std::string_view kForegroundRouteChoiceContinueDelegate =
    "continue_delegate";
inline constexpr std::string_view kForegroundRouteChoiceCompleteToParent =
    "complete_to_parent";
inline constexpr std::string_view kForegroundRouteChoiceAbortToParent =
    "abort_to_parent";

enum class ForegroundRouteAction {
  kContinueDelegate,
  kCompleteToParent,
  kAbortToParent,
};

std::string_view ToString(ForegroundRouteAction action) noexcept;

enum class ForegroundRouteFallbackReason {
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

std::string_view ToString(ForegroundRouteFallbackReason reason) noexcept;

// Generic foreground delegation context + current user turn input.
// Contains no domain- or application-specific fields.
struct ForegroundRouteInput {
  // Objective for this foreground delegated sub-session.
  std::string delegated_goal;
  // Optional dynamic completion/exit boundary declared per delegation (e.g.
  // supplied by the parent agent or skill). Included in the decision input
  // context when non-empty and omitted when empty.
  std::string exit_criteria;
  // Truncated preview text of the delegate sub-session's previous reply.
  std::string last_delegate_reply;
  // Current user input (plain text, raw JSON, or multimodal parts).
  DecisionInput user_input;
};

// Declarative configuration for 3-way foreground sub-session route triage via
// IDecisionBackend.
struct ForegroundRouteRule {
  // Question ID in DecisionRequest::questions.
  std::string question_id = "foreground_route_triage";
  // Overall instruction for the 3-way ChoiceQuestion.
  std::string instructions =
      "Classify whether the user's latest message should remain in the active "
      "foreground delegated sub-session or return control to the parent "
      "session, given the delegated goal, any dynamic exit_criteria, and the "
      "delegate's previous reply.";
  // Option criteria descriptions for the three canonical actions.
  std::string continue_delegate_criteria =
      "The user is still advancing or refining the delegated goal, responding "
      "to the delegate's last uncommitted proposal, or combining a final edit "
      "to the current deliverable with a follow-up request in one message.";
  std::string complete_to_parent_criteria =
      "The delegate reported that the deliverable is ready or finalized and "
      "the user approves it, satisfies the dynamic exit_criteria, or directly "
      "issues a downstream next-stage instruction belonging to the parent "
      "session.";
  std::string abort_to_parent_criteria =
      "The user explicitly cancels or abandons the delegated task, or switches "
      "to a completely unrelated topic.";

  // Minimum answer confidence in [0.0, 1.0] required to accept the model's
  // choice. Below this threshold, Fail-Open returns `fallback_action`.
  double min_confidence = 0.70;
  // Optional minimum winning option probability in [0.0, 1.0]; 0.0 disables.
  double min_probability = 0.0;
  // Fail-Open action returned on timeout, error, missing backend, or low
  // confidence.
  ForegroundRouteAction fallback_action =
      ForegroundRouteAction::kContinueDelegate;
  // Optional per-call hard timeout override; falls back to backend default.
  std::optional<std::chrono::milliseconds> timeout_override;
};

struct ForegroundRouteResult {
  ForegroundRouteAction action = ForegroundRouteAction::kContinueDelegate;
  // True when Fail-Open fallback produced `action` instead of an accepted
  // decision answer.
  bool degraded = false;
  ForegroundRouteFallbackReason fallback_reason =
      ForegroundRouteFallbackReason::kNone;
  double confidence = 0.0;
  double probability = 0.0;
  DecisionResult decision_result;
  std::chrono::milliseconds elapsed{0};

  const DecisionTokenUsage& usage() const noexcept {
    return decision_result.usage;
  }
};

class ForegroundRouteTriage {
 public:
  explicit ForegroundRouteTriage(std::shared_ptr<IDecisionBackend> backend,
                                 ForegroundRouteRule rule = {});

  // Validates `rule` parameters (non-empty question_id/instructions/criteria,
  // finite thresholds in [0.0, 1.0], positive timeout_override when set).
  static absl::Status ValidateRule(const ForegroundRouteRule& rule);

  // Pure helper constructing the 3-way Choice DecisionRequest.
  static absl::StatusOr<DecisionRequest> BuildRequest(
      const ForegroundRouteInput& input, const ForegroundRouteRule& rule);

  // Pure helper interpreting a DecisionResult into a ForegroundRouteResult
  // with confidence/probability gating and Fail-Open fallback.
  static ForegroundRouteResult InterpretResult(
      const DecisionResult& decision, const ForegroundRouteRule& rule);

  // Evaluates `input` via `backend_` with strict Fail-Open guarantees. Never
  // throws.
  asio::awaitable<ForegroundRouteResult> Evaluate(
      const ForegroundRouteInput& input,
      const CancelToken& cancel = {}) const;

  const ForegroundRouteRule& rule() const noexcept { return rule_; }

 private:
  std::shared_ptr<IDecisionBackend> backend_;
  ForegroundRouteRule rule_;
};

}  // namespace agentflow::accelerator

#endif  // AGENTFLOW_ACCELERATOR_FOREGROUND_ROUTE_TRIAGE_H_
