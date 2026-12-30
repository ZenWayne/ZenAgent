// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/foreground_route_triage.cc
#include "agentflow/accelerator/foreground_route_triage.h"

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include <nlohmann/json.hpp>

#include "agentflow/accelerator/triage_common.h"
#include "agentflow/core/json_text.h"

namespace agentflow::accelerator {
namespace {

using json = nlohmann::json;

ForegroundRouteFallbackReason FromChoiceFallbackReason(
    ChoiceTriageFallbackReason reason) noexcept {
  switch (reason) {
    case ChoiceTriageFallbackReason::kNone:
      return ForegroundRouteFallbackReason::kNone;
    case ChoiceTriageFallbackReason::kBackendUnavailable:
      return ForegroundRouteFallbackReason::kBackendUnavailable;
    case ChoiceTriageFallbackReason::kInvalidRule:
      return ForegroundRouteFallbackReason::kInvalidRule;
    case ChoiceTriageFallbackReason::kInvalidInput:
      return ForegroundRouteFallbackReason::kInvalidInput;
    case ChoiceTriageFallbackReason::kTimeout:
      return ForegroundRouteFallbackReason::kTimeout;
    case ChoiceTriageFallbackReason::kCancelled:
      return ForegroundRouteFallbackReason::kCancelled;
    case ChoiceTriageFallbackReason::kTransportError:
      return ForegroundRouteFallbackReason::kTransportError;
    case ChoiceTriageFallbackReason::kProtocolError:
      return ForegroundRouteFallbackReason::kProtocolError;
    case ChoiceTriageFallbackReason::kInvalidRequest:
      return ForegroundRouteFallbackReason::kInvalidRequest;
    case ChoiceTriageFallbackReason::kMissingAnswer:
      return ForegroundRouteFallbackReason::kMissingAnswer;
    case ChoiceTriageFallbackReason::kLowConfidence:
      return ForegroundRouteFallbackReason::kLowConfidence;
    case ChoiceTriageFallbackReason::kLowProbability:
      return ForegroundRouteFallbackReason::kLowProbability;
    case ChoiceTriageFallbackReason::kUnknownChoice:
      return ForegroundRouteFallbackReason::kUnknownChoice;
  }
  return ForegroundRouteFallbackReason::kTransportError;
}

ForegroundRouteResult MakeFallbackResult(
    const ForegroundRouteRule& rule, ForegroundRouteFallbackReason reason,
    DecisionResult decision = {}) {
  ForegroundRouteResult out;
  out.action = rule.fallback_action;
  out.degraded = true;
  out.fallback_reason = reason;
  out.decision_result = std::move(decision);
  return out;
}

json BuildContextEnvelope(const ForegroundRouteInput& input) {
  json envelope = json::object();
  if (!input.delegated_goal.empty()) {
    envelope["delegated_goal"] = input.delegated_goal;
  }
  if (!input.exit_criteria.empty()) {
    envelope["exit_criteria"] = input.exit_criteria;
  }
  if (!input.last_delegate_reply.empty()) {
    envelope["last_delegate_reply"] = input.last_delegate_reply;
  }
  return envelope;
}

}  // namespace

std::string_view ToString(ForegroundRouteAction action) noexcept {
  switch (action) {
    case ForegroundRouteAction::kContinueDelegate:
      return kForegroundRouteChoiceContinueDelegate;
    case ForegroundRouteAction::kCompleteToParent:
      return kForegroundRouteChoiceCompleteToParent;
    case ForegroundRouteAction::kAbortToParent:
      return kForegroundRouteChoiceAbortToParent;
  }
  return "unknown";
}

std::string_view ToString(ForegroundRouteFallbackReason reason) noexcept {
  switch (reason) {
    case ForegroundRouteFallbackReason::kNone:
      return ToString(ChoiceTriageFallbackReason::kNone);
    case ForegroundRouteFallbackReason::kBackendUnavailable:
      return ToString(ChoiceTriageFallbackReason::kBackendUnavailable);
    case ForegroundRouteFallbackReason::kInvalidRule:
      return ToString(ChoiceTriageFallbackReason::kInvalidRule);
    case ForegroundRouteFallbackReason::kInvalidInput:
      return ToString(ChoiceTriageFallbackReason::kInvalidInput);
    case ForegroundRouteFallbackReason::kTimeout:
      return ToString(ChoiceTriageFallbackReason::kTimeout);
    case ForegroundRouteFallbackReason::kCancelled:
      return ToString(ChoiceTriageFallbackReason::kCancelled);
    case ForegroundRouteFallbackReason::kTransportError:
      return ToString(ChoiceTriageFallbackReason::kTransportError);
    case ForegroundRouteFallbackReason::kProtocolError:
      return ToString(ChoiceTriageFallbackReason::kProtocolError);
    case ForegroundRouteFallbackReason::kInvalidRequest:
      return ToString(ChoiceTriageFallbackReason::kInvalidRequest);
    case ForegroundRouteFallbackReason::kMissingAnswer:
      return ToString(ChoiceTriageFallbackReason::kMissingAnswer);
    case ForegroundRouteFallbackReason::kLowConfidence:
      return ToString(ChoiceTriageFallbackReason::kLowConfidence);
    case ForegroundRouteFallbackReason::kLowProbability:
      return ToString(ChoiceTriageFallbackReason::kLowProbability);
    case ForegroundRouteFallbackReason::kUnknownChoice:
      return ToString(ChoiceTriageFallbackReason::kUnknownChoice);
  }
  return "unknown";
}

ForegroundRouteTriage::ForegroundRouteTriage(
    std::shared_ptr<IDecisionBackend> backend, ForegroundRouteRule rule)
    : backend_(std::move(backend)), rule_(std::move(rule)) {}

absl::Status ForegroundRouteTriage::ValidateRule(
    const ForegroundRouteRule& rule) {
  return ValidateChoiceTriageRule(
      ChoiceTriageRuleSpec{
          .operator_name = "foreground route triage",
          .question_id = rule.question_id,
          .instructions = rule.instructions,
          .min_confidence = rule.min_confidence,
          .min_probability = rule.min_probability,
          .timeout_override = rule.timeout_override,
      },
      {rule.continue_delegate_criteria, rule.complete_to_parent_criteria,
       rule.abort_to_parent_criteria});
}

absl::StatusOr<DecisionRequest> ForegroundRouteTriage::BuildRequest(
    const ForegroundRouteInput& input, const ForegroundRouteRule& rule) {
  if (auto s = ValidateRule(rule); !s.ok()) return s;

  DecisionRequest req;
  if (input.user_input.is_raw_json) {
    if (input.user_input.raw_json.empty()) {
      return absl::InvalidArgumentError(
          "foreground route user_input raw_json must not be empty");
    }
    const json parsed = json::parse(input.user_input.raw_json, nullptr, false);
    if (parsed.is_discarded()) {
      return absl::InvalidArgumentError(
          "foreground route user_input raw_json is not valid JSON");
    }
    json envelope = BuildContextEnvelope(input);
    envelope["user_input"] = parsed;
    req.input = DecisionInput::FromJson(DumpJsonLenient(envelope));
  } else {
    if (input.user_input.parts.empty()) {
      return absl::InvalidArgumentError(
          "foreground route user_input must not be empty");
    }
    bool has_media = false;
    for (const auto& part : input.user_input.parts) {
      if (auto s = ValidateDecisionInputPart(part, "foreground route user_input");
          !s.ok()) {
        return s;
      }
      if (part.kind != DecisionInputPart::Kind::kText) {
        has_media = true;
      }
    }

    json context_envelope = BuildContextEnvelope(input);
    if (!has_media) {
      std::string combined_text;
      for (std::size_t i = 0; i < input.user_input.parts.size(); ++i) {
        if (i > 0) combined_text.push_back('\n');
        combined_text.append(input.user_input.parts[i].text);
      }
      context_envelope["user_input"] = std::move(combined_text);
      req.input = DecisionInput::FromJson(DumpJsonLenient(context_envelope));
    } else {
      std::vector<DecisionInputPart> parts;
      parts.reserve(input.user_input.parts.size() +
                    (context_envelope.empty() ? 0 : 1));
      if (!context_envelope.empty()) {
        parts.push_back(
            DecisionInputPart::Text(DumpJsonLenient(context_envelope)));
      }
      for (const auto& part : input.user_input.parts) {
        parts.push_back(part);
      }
      req.input = DecisionInput::FromParts(std::move(parts));
    }
  }

  std::map<std::string, std::string> options = {
      {std::string(kForegroundRouteChoiceContinueDelegate),
       rule.continue_delegate_criteria},
      {std::string(kForegroundRouteChoiceCompleteToParent),
       rule.complete_to_parent_criteria},
      {std::string(kForegroundRouteChoiceAbortToParent),
       rule.abort_to_parent_criteria},
  };
  req.questions.emplace(
      rule.question_id,
      DecisionQuestion::Choice(rule.instructions, std::move(options)));

  if (rule.timeout_override.has_value()) {
    req.timeout_override = rule.timeout_override;
  }
  return req;
}

ForegroundRouteResult ForegroundRouteTriage::InterpretResult(
    const DecisionResult& decision, const ForegroundRouteRule& rule) {
  if (auto s = ValidateRule(rule); !s.ok()) {
    return MakeFallbackResult(
        rule, ForegroundRouteFallbackReason::kInvalidRule, decision);
  }

  const ChoiceTriageOutcome outcome = InterpretChoiceDecision(
      decision, rule.question_id, rule.min_confidence, rule.min_probability);
  if (outcome.degraded) {
    ForegroundRouteResult out = MakeFallbackResult(
        rule, FromChoiceFallbackReason(outcome.fallback_reason), decision);
    out.confidence = outcome.confidence;
    out.probability = outcome.probability;
    return out;
  }

  ForegroundRouteAction mapped;
  if (outcome.winning_choice == kForegroundRouteChoiceContinueDelegate) {
    mapped = ForegroundRouteAction::kContinueDelegate;
  } else if (outcome.winning_choice == kForegroundRouteChoiceCompleteToParent) {
    mapped = ForegroundRouteAction::kCompleteToParent;
  } else if (outcome.winning_choice == kForegroundRouteChoiceAbortToParent) {
    mapped = ForegroundRouteAction::kAbortToParent;
  } else {
    ForegroundRouteResult out = MakeFallbackResult(
        rule, ForegroundRouteFallbackReason::kUnknownChoice, decision);
    out.confidence = outcome.confidence;
    out.probability = outcome.probability;
    return out;
  }

  ForegroundRouteResult out;
  out.action = mapped;
  out.degraded = false;
  out.fallback_reason = ForegroundRouteFallbackReason::kNone;
  out.confidence = outcome.confidence;
  out.probability = outcome.probability;
  out.decision_result = decision;
  return out;
}

asio::awaitable<ForegroundRouteResult> ForegroundRouteTriage::Evaluate(
    const ForegroundRouteInput& input, const CancelToken& cancel) const {
  auto step = co_await EvaluateChoiceTriageBackend(
      backend_, "foreground route triage", ValidateRule(rule_),
      [&]() { return BuildRequest(input, rule_); }, cancel);
  ForegroundRouteResult out =
      step.pre_error != ChoiceTriageFallbackReason::kNone
          ? MakeFallbackResult(rule_, FromChoiceFallbackReason(step.pre_error),
                               std::move(step.decision))
          : InterpretResult(step.decision, rule_);
  out.elapsed = step.elapsed;
  co_return out;
}

}  // namespace agentflow::accelerator
