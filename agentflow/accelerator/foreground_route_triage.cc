// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/foreground_route_triage.cc
#include "agentflow/accelerator/foreground_route_triage.h"

#include <cmath>
#include <exception>
#include <map>
#include <string>
#include <utility>
#include <vector>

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

ForegroundRouteFallbackReason MapDecisionFallbackReason(
    DecisionFallbackReason reason) noexcept {
  switch (reason) {
    case DecisionFallbackReason::kNone:
      return ForegroundRouteFallbackReason::kNone;
    case DecisionFallbackReason::kTimeout:
      return ForegroundRouteFallbackReason::kTimeout;
    case DecisionFallbackReason::kCancelled:
      return ForegroundRouteFallbackReason::kCancelled;
    case DecisionFallbackReason::kTransportError:
      return ForegroundRouteFallbackReason::kTransportError;
    case DecisionFallbackReason::kProtocolError:
      return ForegroundRouteFallbackReason::kProtocolError;
    case DecisionFallbackReason::kInvalidRequest:
      return ForegroundRouteFallbackReason::kInvalidRequest;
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

absl::Status ValidateDecisionInputPart(const DecisionInputPart& part) {
  switch (part.kind) {
    case DecisionInputPart::Kind::kText:
      if (part.text.empty()) {
        return absl::InvalidArgumentError(
            "foreground route user_input text part must not be empty");
      }
      return absl::OkStatus();
    case DecisionInputPart::Kind::kInlineMedia:
      if (part.media_type.empty() || part.mime_type.empty() ||
          part.data.empty()) {
        return absl::InvalidArgumentError(
            "foreground route user_input inline media part requires "
            "media_type, mime_type, and data");
      }
      return absl::OkStatus();
    case DecisionInputPart::Kind::kFileUri:
      if (part.media_type.empty() || part.mime_type.empty() ||
          part.uri.empty()) {
        return absl::InvalidArgumentError(
            "foreground route user_input file_uri part requires "
            "media_type, mime_type, and uri");
      }
      return absl::OkStatus();
  }
  return absl::InvalidArgumentError(
      "foreground route user_input contains unknown part kind");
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
      return "none";
    case ForegroundRouteFallbackReason::kBackendUnavailable:
      return "backend_unavailable";
    case ForegroundRouteFallbackReason::kInvalidRule:
      return "invalid_rule";
    case ForegroundRouteFallbackReason::kInvalidInput:
      return "invalid_input";
    case ForegroundRouteFallbackReason::kTimeout:
      return "timeout";
    case ForegroundRouteFallbackReason::kCancelled:
      return "cancelled";
    case ForegroundRouteFallbackReason::kTransportError:
      return "transport_error";
    case ForegroundRouteFallbackReason::kProtocolError:
      return "protocol_error";
    case ForegroundRouteFallbackReason::kInvalidRequest:
      return "invalid_request";
    case ForegroundRouteFallbackReason::kMissingAnswer:
      return "missing_answer";
    case ForegroundRouteFallbackReason::kLowConfidence:
      return "low_confidence";
    case ForegroundRouteFallbackReason::kLowProbability:
      return "low_probability";
    case ForegroundRouteFallbackReason::kUnknownChoice:
      return "unknown_choice";
  }
  return "unknown";
}

ForegroundRouteTriage::ForegroundRouteTriage(
    std::shared_ptr<IDecisionBackend> backend, ForegroundRouteRule rule)
    : backend_(std::move(backend)), rule_(std::move(rule)) {}

absl::Status ForegroundRouteTriage::ValidateRule(
    const ForegroundRouteRule& rule) {
  if (rule.question_id.empty()) {
    return absl::InvalidArgumentError(
        "foreground route triage question_id must not be empty");
  }
  if (rule.instructions.empty()) {
    return absl::InvalidArgumentError(
        "foreground route triage instructions must not be empty");
  }
  if (rule.continue_delegate_criteria.empty() ||
      rule.complete_to_parent_criteria.empty() ||
      rule.abort_to_parent_criteria.empty()) {
    return absl::InvalidArgumentError(
        "foreground route triage choice criteria must all be non-empty");
  }
  if (!IsValidUnitThreshold(rule.min_confidence)) {
    return absl::InvalidArgumentError(
        "foreground route triage min_confidence must be finite in [0.0, 1.0]");
  }
  if (!IsValidUnitThreshold(rule.min_probability)) {
    return absl::InvalidArgumentError(
        "foreground route triage min_probability must be finite in [0.0, 1.0]");
  }
  if (rule.timeout_override.has_value() &&
      *rule.timeout_override <= std::chrono::milliseconds::zero()) {
    return absl::InvalidArgumentError(
        "foreground route triage timeout_override must be positive when set");
  }
  return absl::OkStatus();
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
    const json parsed =
        json::parse(input.user_input.raw_json, nullptr, false);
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
      if (auto s = ValidateDecisionInputPart(part); !s.ok()) return s;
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
  if (decision.degraded) {
    ForegroundRouteFallbackReason reason =
        MapDecisionFallbackReason(decision.fallback_reason);
    if (reason == ForegroundRouteFallbackReason::kNone) {
      reason = ForegroundRouteFallbackReason::kTransportError;
    }
    return MakeFallbackResult(rule, reason, decision);
  }

  auto ans_it = decision.answers.find(rule.question_id);
  const ChoiceAnswer* answer =
      (ans_it != decision.answers.end()) ? ans_it->second.AsChoice() : nullptr;
  if (answer == nullptr) {
    return MakeFallbackResult(
        rule, ForegroundRouteFallbackReason::kMissingAnswer, decision);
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
    ForegroundRouteResult out = MakeFallbackResult(
        rule, ForegroundRouteFallbackReason::kLowConfidence, decision);
    out.confidence = confidence;
    out.probability = probability;
    return out;
  }

  if (rule.min_probability > 0.0 &&
      (!has_probability || probability < rule.min_probability)) {
    ForegroundRouteResult out = MakeFallbackResult(
        rule, ForegroundRouteFallbackReason::kLowProbability, decision);
    out.confidence = confidence;
    out.probability = probability;
    return out;
  }

  ForegroundRouteAction mapped;
  if (answer->choice == kForegroundRouteChoiceContinueDelegate) {
    mapped = ForegroundRouteAction::kContinueDelegate;
  } else if (answer->choice == kForegroundRouteChoiceCompleteToParent) {
    mapped = ForegroundRouteAction::kCompleteToParent;
  } else if (answer->choice == kForegroundRouteChoiceAbortToParent) {
    mapped = ForegroundRouteAction::kAbortToParent;
  } else {
    ForegroundRouteResult out = MakeFallbackResult(
        rule, ForegroundRouteFallbackReason::kUnknownChoice, decision);
    out.confidence = confidence;
    out.probability = probability;
    return out;
  }

  ForegroundRouteResult out;
  out.action = mapped;
  out.degraded = false;
  out.fallback_reason = ForegroundRouteFallbackReason::kNone;
  out.confidence = confidence;
  out.probability = probability;
  out.decision_result = decision;
  return out;
}

asio::awaitable<ForegroundRouteResult> ForegroundRouteTriage::Evaluate(
    const ForegroundRouteInput& input, const CancelToken& cancel) const {
  const auto started = std::chrono::steady_clock::now();
  auto finish = [started](ForegroundRouteResult res) {
    res.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    return res;
  };

  if (cancel.IsCancelled()) {
    DecisionResult degraded;
    degraded.degraded = true;
    degraded.fallback_reason = DecisionFallbackReason::kCancelled;
    degraded.status =
        absl::CancelledError("foreground route triage cancelled");
    co_return finish(MakeFallbackResult(
        rule_, ForegroundRouteFallbackReason::kCancelled, std::move(degraded)));
  }

  if (!backend_) {
    DecisionResult degraded;
    degraded.degraded = true;
    degraded.fallback_reason = DecisionFallbackReason::kTransportError;
    degraded.status = absl::UnavailableError(
        "foreground route triage decision backend not configured");
    co_return finish(MakeFallbackResult(
        rule_, ForegroundRouteFallbackReason::kBackendUnavailable,
        std::move(degraded)));
  }

  if (auto rule_status = ValidateRule(rule_); !rule_status.ok()) {
    DecisionResult degraded;
    degraded.degraded = true;
    degraded.fallback_reason = DecisionFallbackReason::kInvalidRequest;
    degraded.status = std::move(rule_status);
    co_return finish(MakeFallbackResult(
        rule_, ForegroundRouteFallbackReason::kInvalidRule,
        std::move(degraded)));
  }

  auto req_or = BuildRequest(input, rule_);
  if (!req_or.ok()) {
    DecisionResult degraded;
    degraded.degraded = true;
    degraded.fallback_reason = DecisionFallbackReason::kInvalidRequest;
    degraded.status = req_or.status();
    co_return finish(MakeFallbackResult(
        rule_, ForegroundRouteFallbackReason::kInvalidInput,
        std::move(degraded)));
  }

  DecisionResult decision;
  try {
    decision = co_await backend_->Evaluate(std::move(*req_or), cancel);
  } catch (const std::exception& e) {
    decision.degraded = true;
    decision.fallback_reason = DecisionFallbackReason::kTransportError;
    decision.status = absl::InternalError(absl::StrCat(
        "foreground route triage backend threw exception: ", e.what()));
  } catch (...) {
    decision.degraded = true;
    decision.fallback_reason = DecisionFallbackReason::kTransportError;
    decision.status = absl::InternalError(
        "foreground route triage backend threw unknown exception");
  }

  co_return finish(InterpretResult(decision, rule_));
}

}  // namespace agentflow::accelerator
