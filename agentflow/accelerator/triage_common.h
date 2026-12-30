// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/triage_common.h
//
// Shared closed-set Choice triage primitives for accelerator triage operators
// (EventTriage, ForegroundRouteTriage, etc.):
//   - Canonical ChoiceTriageFallbackReason enum + ToString + mapping from
//     DecisionFallbackReason.
//   - Common rule validation (question_id, instructions, choice criteria,
//     unit thresholds, positive timeout_override).
//   - Closed-set Choice DecisionResult confidence/probability arbitration.
//   - Fail-Open backend Evaluate coroutine wrapper with timing & exception
//     isolation.
#ifndef AGENTFLOW_ACCELERATOR_TRIAGE_COMMON_H_
#define AGENTFLOW_ACCELERATOR_TRIAGE_COMMON_H_

#include <chrono>
#include <functional>
#include <initializer_list>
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

enum class ChoiceTriageFallbackReason {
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

std::string_view ToString(ChoiceTriageFallbackReason reason) noexcept;

ChoiceTriageFallbackReason MapDecisionFallbackReason(
    DecisionFallbackReason reason) noexcept;

struct ChoiceTriageRuleSpec {
  std::string_view operator_name;
  std::string_view question_id;
  std::string_view instructions;
  double min_confidence = 0.70;
  double min_probability = 0.0;
  std::optional<std::chrono::milliseconds> timeout_override;
};

absl::Status ValidateChoiceTriageRule(
    const ChoiceTriageRuleSpec& spec,
    std::initializer_list<std::string_view> criteria);

struct ChoiceTriageOutcome {
  bool degraded = false;
  ChoiceTriageFallbackReason fallback_reason =
      ChoiceTriageFallbackReason::kNone;
  std::string winning_choice;
  double confidence = 0.0;
  double probability = 0.0;
};

// Arbitrates a closed-set Choice answer from `decision` against `question_id`,
// `min_confidence`, and `min_probability`. Caller is responsible for mapping
// `winning_choice` to its domain enum (returning kUnknownChoice if unmapped).
ChoiceTriageOutcome InterpretChoiceDecision(const DecisionResult& decision,
                                            std::string_view question_id,
                                            double min_confidence,
                                            double min_probability);

struct ChoiceTriageEvalStep {
  // Non-kNone when evaluation short-circuited before invoking the backend
  // (kCancelled, kBackendUnavailable, kInvalidRule, kInvalidInput).
  ChoiceTriageFallbackReason pre_error = ChoiceTriageFallbackReason::kNone;
  DecisionResult decision;
  std::chrono::milliseconds elapsed{0};
};

// Shared Fail-Open evaluation shell for closed-set Choice triage operators.
// Handles cancellation check, null backend check, rule validation status,
// request construction, exception-isolated backend invocation, and elapsed
// timing. Never throws.
asio::awaitable<ChoiceTriageEvalStep> EvaluateChoiceTriageBackend(
    const std::shared_ptr<IDecisionBackend>& backend,
    std::string_view operator_name, const absl::Status& rule_status,
    const std::function<absl::StatusOr<DecisionRequest>()>& build_request,
    const CancelToken& cancel);

}  // namespace agentflow::accelerator

#endif  // AGENTFLOW_ACCELERATOR_TRIAGE_COMMON_H_
