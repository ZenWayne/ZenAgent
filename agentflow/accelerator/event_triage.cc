// agentflow/accelerator/event_triage.cc
#include "agentflow/accelerator/event_triage.h"

#include <map>
#include <utility>

#include "absl/status/status.h"
#include <nlohmann/json.hpp>

#include "agentflow/accelerator/triage_common.h"
#include "agentflow/core/json_text.h"

namespace agentflow::accelerator {
namespace {

using json = nlohmann::json;

EventTriageFallbackReason FromChoiceFallbackReason(
    ChoiceTriageFallbackReason reason) noexcept {
  switch (reason) {
    case ChoiceTriageFallbackReason::kNone:
      return EventTriageFallbackReason::kNone;
    case ChoiceTriageFallbackReason::kBackendUnavailable:
      return EventTriageFallbackReason::kBackendUnavailable;
    case ChoiceTriageFallbackReason::kInvalidRule:
      return EventTriageFallbackReason::kInvalidRule;
    case ChoiceTriageFallbackReason::kInvalidInput:
      return EventTriageFallbackReason::kInvalidInput;
    case ChoiceTriageFallbackReason::kTimeout:
      return EventTriageFallbackReason::kTimeout;
    case ChoiceTriageFallbackReason::kCancelled:
      return EventTriageFallbackReason::kCancelled;
    case ChoiceTriageFallbackReason::kTransportError:
      return EventTriageFallbackReason::kTransportError;
    case ChoiceTriageFallbackReason::kProtocolError:
      return EventTriageFallbackReason::kProtocolError;
    case ChoiceTriageFallbackReason::kInvalidRequest:
      return EventTriageFallbackReason::kInvalidRequest;
    case ChoiceTriageFallbackReason::kMissingAnswer:
      return EventTriageFallbackReason::kMissingAnswer;
    case ChoiceTriageFallbackReason::kLowConfidence:
      return EventTriageFallbackReason::kLowConfidence;
    case ChoiceTriageFallbackReason::kLowProbability:
      return EventTriageFallbackReason::kLowProbability;
    case ChoiceTriageFallbackReason::kUnknownChoice:
      return EventTriageFallbackReason::kUnknownChoice;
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
      return ToString(ChoiceTriageFallbackReason::kNone);
    case EventTriageFallbackReason::kBackendUnavailable:
      return ToString(ChoiceTriageFallbackReason::kBackendUnavailable);
    case EventTriageFallbackReason::kInvalidRule:
      return ToString(ChoiceTriageFallbackReason::kInvalidRule);
    case EventTriageFallbackReason::kInvalidInput:
      return ToString(ChoiceTriageFallbackReason::kInvalidInput);
    case EventTriageFallbackReason::kTimeout:
      return ToString(ChoiceTriageFallbackReason::kTimeout);
    case EventTriageFallbackReason::kCancelled:
      return ToString(ChoiceTriageFallbackReason::kCancelled);
    case EventTriageFallbackReason::kTransportError:
      return ToString(ChoiceTriageFallbackReason::kTransportError);
    case EventTriageFallbackReason::kProtocolError:
      return ToString(ChoiceTriageFallbackReason::kProtocolError);
    case EventTriageFallbackReason::kInvalidRequest:
      return ToString(ChoiceTriageFallbackReason::kInvalidRequest);
    case EventTriageFallbackReason::kMissingAnswer:
      return ToString(ChoiceTriageFallbackReason::kMissingAnswer);
    case EventTriageFallbackReason::kLowConfidence:
      return ToString(ChoiceTriageFallbackReason::kLowConfidence);
    case EventTriageFallbackReason::kLowProbability:
      return ToString(ChoiceTriageFallbackReason::kLowProbability);
    case EventTriageFallbackReason::kUnknownChoice:
      return ToString(ChoiceTriageFallbackReason::kUnknownChoice);
  }
  return "unknown";
}

EventTriage::EventTriage(std::shared_ptr<IDecisionBackend> backend,
                         EventTriageRule rule)
    : backend_(std::move(backend)), rule_(std::move(rule)) {}

absl::Status EventTriage::ValidateRule(const EventTriageRule& rule) {
  return ValidateChoiceTriageRule(
      ChoiceTriageRuleSpec{
          .operator_name = "event triage",
          .question_id = rule.question_id,
          .instructions = rule.instructions,
          .min_confidence = rule.min_confidence,
          .min_probability = rule.min_probability,
          .timeout_override = rule.timeout_override,
      },
      {rule.run_with_tools_criteria, rule.run_text_only_criteria,
       rule.defer_criteria});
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

  const ChoiceTriageOutcome outcome = InterpretChoiceDecision(
      decision, rule.question_id, rule.min_confidence, rule.min_probability);
  if (outcome.degraded) {
    EventTriageResult out = MakeFallbackResult(
        rule, FromChoiceFallbackReason(outcome.fallback_reason),
        allow_tools_by_policy, decision);
    out.confidence = outcome.confidence;
    out.probability = outcome.probability;
    return out;
  }

  EventTriageAction mapped;
  if (outcome.winning_choice == kTriageChoiceRunWithTools) {
    mapped = EventTriageAction::kRunWithTools;
  } else if (outcome.winning_choice == kTriageChoiceRunTextOnly) {
    mapped = EventTriageAction::kRunTextOnly;
  } else if (outcome.winning_choice == kTriageChoiceDefer) {
    mapped = EventTriageAction::kDefer;
  } else {
    EventTriageResult out = MakeFallbackResult(
        rule, EventTriageFallbackReason::kUnknownChoice, allow_tools_by_policy,
        decision);
    out.confidence = outcome.confidence;
    out.probability = outcome.probability;
    return out;
  }

  EventTriageResult out;
  out.action = mapped;
  out.degraded = false;
  out.fallback_reason = EventTriageFallbackReason::kNone;
  out.confidence = outcome.confidence;
  out.probability = outcome.probability;
  out.decision_result = decision;
  ApplyContinuationPolicy(&out, allow_tools_by_policy);
  return out;
}

asio::awaitable<EventTriageResult> EventTriage::Evaluate(
    const EventTriageInput& input, const CancelToken& cancel) const {
  auto step = co_await EvaluateChoiceTriageBackend(
      backend_, "event triage", ValidateRule(rule_),
      [&]() { return BuildRequest(input, rule_); }, cancel);
  EventTriageResult out =
      step.pre_error != ChoiceTriageFallbackReason::kNone
          ? MakeFallbackResult(rule_, FromChoiceFallbackReason(step.pre_error),
                               input.allow_tools_by_policy,
                               std::move(step.decision))
          : InterpretResult(step.decision, rule_, input.allow_tools_by_policy);
  out.elapsed = step.elapsed;
  co_return out;
}

}  // namespace agentflow::accelerator
