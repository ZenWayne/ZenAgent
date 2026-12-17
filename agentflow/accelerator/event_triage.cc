// agentflow/accelerator/event_triage.cc
#include "agentflow/accelerator/event_triage.h"

#include <cmath>
#include <exception>
#include <map>
#include <utility>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include <nlohmann/json.hpp>

#include "agentflow/core/json_text.h"

namespace agentflow::accelerator {
namespace {

using json = nlohmann::json;

bool IsValidUnitThreshold(double v) noexcept {
  return std::isfinite(v) && v >= 0.0 && v <= 1.0;
}

EventTriageFallbackReason MapDecisionFallbackReason(
    DecisionFallbackReason reason) noexcept {
  switch (reason) {
    case DecisionFallbackReason::kNone:
      return EventTriageFallbackReason::kNone;
    case DecisionFallbackReason::kTimeout:
      return EventTriageFallbackReason::kTimeout;
    case DecisionFallbackReason::kCancelled:
      return EventTriageFallbackReason::kCancelled;
    case DecisionFallbackReason::kTransportError:
      return EventTriageFallbackReason::kTransportError;
    case DecisionFallbackReason::kProtocolError:
      return EventTriageFallbackReason::kProtocolError;
    case DecisionFallbackReason::kInvalidRequest:
      return EventTriageFallbackReason::kInvalidRequest;
  }
  return EventTriageFallbackReason::kTransportError;
}

void ApplyContinuationPolicy(EventTriageResult* result,
                             bool allow_tools_by_policy) noexcept {
  if (!allow_tools_by_policy &&
      result->action == EventTriageAction::kRunWithTools) {
    result->action = EventTriageAction::kRunTextOnly;
    result->policy_downgraded = true;
  }
}

EventTriageResult MakeFallbackResult(const EventTriageRule& rule,
                                     EventTriageFallbackReason reason,
                                     bool allow_tools_by_policy,
                                     DecisionResult decision = {}) {
  EventTriageResult out;
  out.action = rule.fallback_action;
  out.degraded = true;
  out.fallback_reason = reason;
  out.decision_result = std::move(decision);
  ApplyContinuationPolicy(&out, allow_tools_by_policy);
  return out;
}

std::string SerializeEventEnvelope(const EventTriageInput& input) {
  json envelope = json::object();
  if (!input.event_type.empty()) {
    envelope["event_type"] = input.event_type;
  }
  if (!input.event_payload.empty()) {
    const json parsed = json::parse(input.event_payload, nullptr, false);
    if (!parsed.is_discarded()) {
      envelope["event_payload"] = parsed;
    } else {
      envelope["event_payload"] = input.event_payload;
    }
  }
  if (!input.goal_context.empty()) {
    envelope["goal_context"] = input.goal_context;
  }
  return DumpJsonLenient(envelope);
}

}  // namespace

std::string_view ToString(EventTriageAction action) noexcept {
  switch (action) {
    case EventTriageAction::kRunWithTools:
      return kTriageChoiceRunWithTools;
    case EventTriageAction::kRunTextOnly:
      return kTriageChoiceRunTextOnly;
    case EventTriageAction::kDefer:
      return kTriageChoiceDefer;
  }
  return "unknown";
}

std::string_view ToString(EventTriageFallbackReason reason) noexcept {
  switch (reason) {
    case EventTriageFallbackReason::kNone:
      return "none";
    case EventTriageFallbackReason::kBackendUnavailable:
      return "backend_unavailable";
    case EventTriageFallbackReason::kInvalidRule:
      return "invalid_rule";
    case EventTriageFallbackReason::kInvalidInput:
      return "invalid_input";
    case EventTriageFallbackReason::kTimeout:
      return "timeout";
    case EventTriageFallbackReason::kCancelled:
      return "cancelled";
    case EventTriageFallbackReason::kTransportError:
      return "transport_error";
    case EventTriageFallbackReason::kProtocolError:
      return "protocol_error";
    case EventTriageFallbackReason::kInvalidRequest:
      return "invalid_request";
    case EventTriageFallbackReason::kMissingAnswer:
      return "missing_answer";
    case EventTriageFallbackReason::kLowConfidence:
      return "low_confidence";
    case EventTriageFallbackReason::kLowProbability:
      return "low_probability";
    case EventTriageFallbackReason::kUnknownChoice:
      return "unknown_choice";
  }
  return "unknown";
}

EventTriage::EventTriage(std::shared_ptr<IDecisionBackend> backend,
                         EventTriageRule rule)
    : backend_(std::move(backend)), rule_(std::move(rule)) {}

absl::Status EventTriage::ValidateRule(const EventTriageRule& rule) {
  if (rule.question_id.empty()) {
    return absl::InvalidArgumentError("event triage question_id must not be empty");
  }
  if (rule.instructions.empty()) {
    return absl::InvalidArgumentError(
        "event triage instructions must not be empty");
  }
  if (rule.run_with_tools_criteria.empty() ||
      rule.run_text_only_criteria.empty() || rule.defer_criteria.empty()) {
    return absl::InvalidArgumentError(
        "event triage choice criteria must all be non-empty");
  }
  if (!IsValidUnitThreshold(rule.min_confidence)) {
    return absl::InvalidArgumentError(
        "event triage min_confidence must be finite in [0.0, 1.0]");
  }
  if (!IsValidUnitThreshold(rule.min_probability)) {
    return absl::InvalidArgumentError(
        "event triage min_probability must be finite in [0.0, 1.0]");
  }
  if (rule.timeout_override.has_value() &&
      *rule.timeout_override <= std::chrono::milliseconds::zero()) {
    return absl::InvalidArgumentError(
        "event triage timeout_override must be positive when set");
  }
  return absl::OkStatus();
}

absl::StatusOr<DecisionRequest> EventTriage::BuildRequest(
    const EventTriageInput& input, const EventTriageRule& rule) {
  if (auto s = ValidateRule(rule); !s.ok()) return s;

  const bool has_text_envelope = !input.event_payload.empty() ||
                                 !input.event_type.empty() ||
                                 !input.goal_context.empty();
  if (!has_text_envelope && input.extra_parts.empty()) {
    return absl::InvalidArgumentError(
        "event triage input requires payload, goal context, or media parts");
  }

  DecisionRequest req;
  if (input.extra_parts.empty()) {
    req.input = DecisionInput::FromJson(SerializeEventEnvelope(input));
  } else {
    std::vector<DecisionInputPart> parts;
    parts.reserve(input.extra_parts.size() + (has_text_envelope ? 1 : 0));
    if (has_text_envelope) {
      parts.push_back(DecisionInputPart::Text(SerializeEventEnvelope(input)));
    }
    for (const auto& part : input.extra_parts) {
      parts.push_back(part);
    }
    req.input = DecisionInput::FromParts(std::move(parts));
  }

  std::map<std::string, std::string> options = {
      {std::string(kTriageChoiceRunWithTools), rule.run_with_tools_criteria},
      {std::string(kTriageChoiceRunTextOnly), rule.run_text_only_criteria},
      {std::string(kTriageChoiceDefer), rule.defer_criteria},
  };
  req.questions.emplace(
      rule.question_id,
      DecisionQuestion::Choice(rule.instructions, std::move(options)));

  if (rule.timeout_override.has_value()) {
    req.timeout_override = rule.timeout_override;
  }
  return req;
}

EventTriageResult EventTriage::InterpretResult(const DecisionResult& decision,
                                               const EventTriageRule& rule,
                                               bool allow_tools_by_policy) {
  if (auto s = ValidateRule(rule); !s.ok()) {
    return MakeFallbackResult(rule, EventTriageFallbackReason::kInvalidRule,
                              allow_tools_by_policy, decision);
  }
  if (decision.degraded) {
    EventTriageFallbackReason reason =
        MapDecisionFallbackReason(decision.fallback_reason);
    if (reason == EventTriageFallbackReason::kNone) {
      reason = EventTriageFallbackReason::kTransportError;
    }
    return MakeFallbackResult(rule, reason, allow_tools_by_policy, decision);
  }

  auto ans_it = decision.answers.find(rule.question_id);
  const ChoiceAnswer* answer =
      (ans_it != decision.answers.end()) ? ans_it->second.AsChoice() : nullptr;
  if (answer == nullptr) {
    return MakeFallbackResult(rule, EventTriageFallbackReason::kMissingAnswer,
                              allow_tools_by_policy, decision);
  }

  const bool confidence_valid = IsValidUnitThreshold(answer->confidence);
  const double confidence = confidence_valid ? answer->confidence : 0.0;
  double probability = 0.0;
  bool has_probability = false;
  if (auto it = answer->probabilities.find(answer->choice);
      it != answer->probabilities.end() && IsValidUnitThreshold(it->second)) {
    probability = it->second;
    has_probability = true;
  }

  if (!confidence_valid || confidence < rule.min_confidence) {
    EventTriageResult out = MakeFallbackResult(
        rule, EventTriageFallbackReason::kLowConfidence,
        allow_tools_by_policy, decision);
    out.confidence = confidence;
    out.probability = probability;
    return out;
  }

  if (rule.min_probability > 0.0 &&
      (!has_probability || probability < rule.min_probability)) {
    EventTriageResult out = MakeFallbackResult(
        rule, EventTriageFallbackReason::kLowProbability,
        allow_tools_by_policy, decision);
    out.confidence = confidence;
    out.probability = probability;
    return out;
  }

  EventTriageAction mapped;
  if (answer->choice == kTriageChoiceRunWithTools) {
    mapped = EventTriageAction::kRunWithTools;
  } else if (answer->choice == kTriageChoiceRunTextOnly) {
    mapped = EventTriageAction::kRunTextOnly;
  } else if (answer->choice == kTriageChoiceDefer) {
    mapped = EventTriageAction::kDefer;
  } else {
    EventTriageResult out = MakeFallbackResult(
        rule, EventTriageFallbackReason::kUnknownChoice,
        allow_tools_by_policy, decision);
    out.confidence = confidence;
    out.probability = probability;
    return out;
  }

  EventTriageResult out;
  out.action = mapped;
  out.degraded = false;
  out.fallback_reason = EventTriageFallbackReason::kNone;
  out.confidence = confidence;
  out.probability = probability;
  out.decision_result = decision;
  ApplyContinuationPolicy(&out, allow_tools_by_policy);
  return out;
}

asio::awaitable<EventTriageResult> EventTriage::Evaluate(
    const EventTriageInput& input, const CancelToken& cancel) const {
  const auto started = std::chrono::steady_clock::now();
  auto finish = [started](EventTriageResult res) {
    res.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    return res;
  };

  if (cancel.IsCancelled()) {
    DecisionResult degraded;
    degraded.degraded = true;
    degraded.fallback_reason = DecisionFallbackReason::kCancelled;
    degraded.status = absl::CancelledError("event triage cancelled");
    co_return finish(MakeFallbackResult(rule_,
                                        EventTriageFallbackReason::kCancelled,
                                        input.allow_tools_by_policy,
                                        std::move(degraded)));
  }

  if (!backend_) {
    DecisionResult degraded;
    degraded.degraded = true;
    degraded.fallback_reason = DecisionFallbackReason::kTransportError;
    degraded.status =
        absl::UnavailableError("event triage decision backend not configured");
    co_return finish(MakeFallbackResult(
        rule_, EventTriageFallbackReason::kBackendUnavailable,
        input.allow_tools_by_policy, std::move(degraded)));
  }

  if (auto rule_status = ValidateRule(rule_); !rule_status.ok()) {
    DecisionResult degraded;
    degraded.degraded = true;
    degraded.fallback_reason = DecisionFallbackReason::kInvalidRequest;
    degraded.status = std::move(rule_status);
    co_return finish(MakeFallbackResult(
        rule_, EventTriageFallbackReason::kInvalidRule,
        input.allow_tools_by_policy, std::move(degraded)));
  }

  auto req_or = BuildRequest(input, rule_);
  if (!req_or.ok()) {
    DecisionResult degraded;
    degraded.degraded = true;
    degraded.fallback_reason = DecisionFallbackReason::kInvalidRequest;
    degraded.status = req_or.status();
    co_return finish(MakeFallbackResult(
        rule_, EventTriageFallbackReason::kInvalidInput,
        input.allow_tools_by_policy, std::move(degraded)));
  }

  DecisionResult decision;
  try {
    decision = co_await backend_->Evaluate(std::move(*req_or), cancel);
  } catch (const std::exception& e) {
    decision.degraded = true;
    decision.fallback_reason = DecisionFallbackReason::kTransportError;
    decision.status = absl::InternalError(
        absl::StrCat("event triage backend threw exception: ", e.what()));
  } catch (...) {
    decision.degraded = true;
    decision.fallback_reason = DecisionFallbackReason::kTransportError;
    decision.status = absl::InternalError(
        "event triage backend threw unknown exception");
  }

  co_return finish(
      InterpretResult(decision, rule_, input.allow_tools_by_policy));
}

}  // namespace agentflow::accelerator
