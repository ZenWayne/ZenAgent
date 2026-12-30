// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/triage_common.cc
#include "agentflow/accelerator/triage_common.h"

#include <exception>
#include <utility>

#include "absl/strings/str_cat.h"

namespace agentflow::accelerator {

std::string_view ToString(ChoiceTriageFallbackReason reason) noexcept {
  switch (reason) {
    case ChoiceTriageFallbackReason::kNone:
      return "none";
    case ChoiceTriageFallbackReason::kBackendUnavailable:
      return "backend_unavailable";
    case ChoiceTriageFallbackReason::kInvalidRule:
      return "invalid_rule";
    case ChoiceTriageFallbackReason::kInvalidInput:
      return "invalid_input";
    case ChoiceTriageFallbackReason::kTimeout:
      return "timeout";
    case ChoiceTriageFallbackReason::kCancelled:
      return "cancelled";
    case ChoiceTriageFallbackReason::kTransportError:
      return "transport_error";
    case ChoiceTriageFallbackReason::kProtocolError:
      return "protocol_error";
    case ChoiceTriageFallbackReason::kInvalidRequest:
      return "invalid_request";
    case ChoiceTriageFallbackReason::kMissingAnswer:
      return "missing_answer";
    case ChoiceTriageFallbackReason::kLowConfidence:
      return "low_confidence";
    case ChoiceTriageFallbackReason::kLowProbability:
      return "low_probability";
    case ChoiceTriageFallbackReason::kUnknownChoice:
      return "unknown_choice";
  }
  return "unknown";
}

ChoiceTriageFallbackReason MapDecisionFallbackReason(
    DecisionFallbackReason reason) noexcept {
  switch (reason) {
    case DecisionFallbackReason::kNone:
      return ChoiceTriageFallbackReason::kNone;
    case DecisionFallbackReason::kTimeout:
      return ChoiceTriageFallbackReason::kTimeout;
    case DecisionFallbackReason::kCancelled:
      return ChoiceTriageFallbackReason::kCancelled;
    case DecisionFallbackReason::kTransportError:
      return ChoiceTriageFallbackReason::kTransportError;
    case DecisionFallbackReason::kProtocolError:
      return ChoiceTriageFallbackReason::kProtocolError;
    case DecisionFallbackReason::kInvalidRequest:
      return ChoiceTriageFallbackReason::kInvalidRequest;
  }
  return ChoiceTriageFallbackReason::kTransportError;
}

absl::Status ValidateChoiceTriageRule(
    const ChoiceTriageRuleSpec& spec,
    std::initializer_list<std::string_view> criteria) {
  if (spec.question_id.empty()) {
    return absl::InvalidArgumentError(
        absl::StrCat(spec.operator_name, " question_id must not be empty"));
  }
  if (spec.instructions.empty()) {
    return absl::InvalidArgumentError(
        absl::StrCat(spec.operator_name, " instructions must not be empty"));
  }
  for (std::string_view c : criteria) {
    if (c.empty()) {
      return absl::InvalidArgumentError(absl::StrCat(
          spec.operator_name, " choice criteria must all be non-empty"));
    }
  }
  if (!IsValidUnitProbability(spec.min_confidence)) {
    return absl::InvalidArgumentError(absl::StrCat(
        spec.operator_name, " min_confidence must be finite in [0.0, 1.0]"));
  }
  if (!IsValidUnitProbability(spec.min_probability)) {
    return absl::InvalidArgumentError(absl::StrCat(
        spec.operator_name, " min_probability must be finite in [0.0, 1.0]"));
  }
  if (spec.timeout_override.has_value() &&
      *spec.timeout_override <= std::chrono::milliseconds::zero()) {
    return absl::InvalidArgumentError(absl::StrCat(
        spec.operator_name, " timeout_override must be positive when set"));
  }
  return absl::OkStatus();
}

ChoiceTriageOutcome InterpretChoiceDecision(const DecisionResult& decision,
                                            std::string_view question_id,
                                            double min_confidence,
                                            double min_probability) {
  ChoiceTriageOutcome out;
  if (decision.degraded) {
    ChoiceTriageFallbackReason reason =
        MapDecisionFallbackReason(decision.fallback_reason);
    if (reason == ChoiceTriageFallbackReason::kNone) {
      reason = ChoiceTriageFallbackReason::kTransportError;
    }
    out.degraded = true;
    out.fallback_reason = reason;
    return out;
  }

  auto ans_it = decision.answers.find(question_id);
  const ChoiceAnswer* answer =
      (ans_it != decision.answers.end()) ? ans_it->second.AsChoice() : nullptr;
  if (answer == nullptr) {
    out.degraded = true;
    out.fallback_reason = ChoiceTriageFallbackReason::kMissingAnswer;
    return out;
  }

  const bool confidence_valid = IsValidUnitProbability(answer->confidence);
  out.confidence = confidence_valid ? answer->confidence : 0.0;
  bool has_probability = false;
  if (auto it = answer->probabilities.find(answer->choice);
      it != answer->probabilities.end() &&
      IsValidUnitProbability(it->second)) {
    out.probability = it->second;
    has_probability = true;
  }

  if (!confidence_valid || out.confidence < min_confidence) {
    out.degraded = true;
    out.fallback_reason = ChoiceTriageFallbackReason::kLowConfidence;
    return out;
  }

  if (min_probability > 0.0 &&
      (!has_probability || out.probability < min_probability)) {
    out.degraded = true;
    out.fallback_reason = ChoiceTriageFallbackReason::kLowProbability;
    return out;
  }

  out.degraded = false;
  out.fallback_reason = ChoiceTriageFallbackReason::kNone;
  out.winning_choice = answer->choice;
  return out;
}

asio::awaitable<ChoiceTriageEvalStep> EvaluateChoiceTriageBackend(
    const std::shared_ptr<IDecisionBackend>& backend,
    std::string_view operator_name, const absl::Status& rule_status,
    const std::function<absl::StatusOr<DecisionRequest>()>& build_request,
    const CancelToken& cancel) {
  const auto started = std::chrono::steady_clock::now();
  auto finish = [started](ChoiceTriageEvalStep step) {
    step.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    return step;
  };

  if (cancel.IsCancelled()) {
    ChoiceTriageEvalStep step;
    step.pre_error = ChoiceTriageFallbackReason::kCancelled;
    step.decision.degraded = true;
    step.decision.fallback_reason = DecisionFallbackReason::kCancelled;
    step.decision.status =
        absl::CancelledError(absl::StrCat(operator_name, " cancelled"));
    co_return finish(std::move(step));
  }

  if (!backend) {
    ChoiceTriageEvalStep step;
    step.pre_error = ChoiceTriageFallbackReason::kBackendUnavailable;
    step.decision.degraded = true;
    step.decision.fallback_reason = DecisionFallbackReason::kTransportError;
    step.decision.status = absl::UnavailableError(
        absl::StrCat(operator_name, " decision backend not configured"));
    co_return finish(std::move(step));
  }

  if (!rule_status.ok()) {
    ChoiceTriageEvalStep step;
    step.pre_error = ChoiceTriageFallbackReason::kInvalidRule;
    step.decision.degraded = true;
    step.decision.fallback_reason = DecisionFallbackReason::kInvalidRequest;
    step.decision.status = rule_status;
    co_return finish(std::move(step));
  }

  auto req_or = build_request();
  if (!req_or.ok()) {
    ChoiceTriageEvalStep step;
    step.pre_error = ChoiceTriageFallbackReason::kInvalidInput;
    step.decision.degraded = true;
    step.decision.fallback_reason = DecisionFallbackReason::kInvalidRequest;
    step.decision.status = req_or.status();
    co_return finish(std::move(step));
  }

  ChoiceTriageEvalStep step;
  try {
    step.decision = co_await backend->Evaluate(std::move(*req_or), cancel);
  } catch (const std::exception& e) {
    step.decision.degraded = true;
    step.decision.fallback_reason = DecisionFallbackReason::kTransportError;
    step.decision.status = absl::InternalError(
        absl::StrCat(operator_name, " backend threw exception: ", e.what()));
  } catch (...) {
    step.decision.degraded = true;
    step.decision.fallback_reason = DecisionFallbackReason::kTransportError;
    step.decision.status = absl::InternalError(
        absl::StrCat(operator_name, " backend threw unknown exception"));
  }
  co_return finish(std::move(step));
}

}  // namespace agentflow::accelerator
