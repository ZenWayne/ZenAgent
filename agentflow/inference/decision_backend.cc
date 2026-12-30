// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/inference/decision_backend.cc
#include "agentflow/inference/decision_backend.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <utility>

#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/strip.h"
#include <asio/as_tuple.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <nlohmann/json.hpp>

#include "agentflow/core/json_text.h"
#include "agentflow/inference/model_name.h"

namespace agentflow {
namespace {

using json = nlohmann::json;

constexpr size_t kMaxDecisionQuestions = 1000;
constexpr size_t kMinClosedSetItems = 2;
constexpr size_t kMaxClosedSetItems = 255;

bool ReadFiniteDouble(const json& obj, std::string_view key, double* out) {
  if (!obj.is_object()) return false;
  auto it = obj.find(key);
  if (it == obj.end() || !it->is_number()) return false;
  const double v = it->get<double>();
  if (!std::isfinite(v)) return false;
  *out = v;
  return true;
}

bool ReadNonNegativeInt64(const json& obj, std::string_view key, int64_t* out) {
  if (!obj.is_object()) return false;
  auto it = obj.find(key);
  if (it == obj.end() || !it->is_number_integer()) return false;
  const int64_t v = it->get<int64_t>();
  if (v < 0) return false;
  *out = v;
  return true;
}

absl::Status ScrubStatus(const absl::Status& status, std::string_view secret) {
  if (status.ok() || secret.empty()) return status;
  if (status.message().find(secret) == std::string_view::npos) return status;
  return absl::Status(
      status.code(),
      absl::StrReplaceAll(status.message(), {{secret, "[REDACTED]"}}));
}

DecisionResult MakeDegradedResult(DecisionFallbackReason reason,
                                  absl::Status status) {
  DecisionResult out;
  out.degraded = true;
  out.fallback_reason = reason;
  out.status = std::move(status);
  return out;
}

absl::StatusOr<json> BuildInputJson(const DecisionInput& input) {
  if (input.is_raw_json) {
    if (input.raw_json.empty()) {
      return absl::InvalidArgumentError("decision raw_json input is empty");
    }
    json parsed = json::parse(input.raw_json, nullptr, false);
    if (parsed.is_discarded()) {
      return absl::InvalidArgumentError(
          "decision raw_json input is not valid JSON");
    }
    return parsed;
  }

  if (input.parts.empty()) {
    return absl::InvalidArgumentError("decision input has no parts");
  }

  if (input.parts.size() == 1 &&
      input.parts[0].kind == DecisionInputPart::Kind::kText) {
    if (input.parts[0].text.empty()) {
      return absl::InvalidArgumentError("decision text input is empty");
    }
    return json(input.parts[0].text);
  }

  json arr = json::array();
  for (const auto& part : input.parts) {
    if (auto s = ValidateDecisionInputPart(part, "decision"); !s.ok()) {
      return s;
    }
    switch (part.kind) {
      case DecisionInputPart::Kind::kText: {
        arr.push_back({{"type", "text"}, {"text", part.text}});
        break;
      }
      case DecisionInputPart::Kind::kInlineMedia: {
        json item = {{"type", part.media_type},
                     {"mime_type", part.mime_type},
                     {"data", part.data}};
        if (!part.resolution.empty()) {
          item["resolution"] = part.resolution;
        }
        arr.push_back(std::move(item));
        break;
      }
      case DecisionInputPart::Kind::kFileUri: {
        json item = {{"type", part.media_type},
                     {"mime_type", part.mime_type},
                     {"file_uri", part.uri}};
        if (!part.resolution.empty()) {
          item["resolution"] = part.resolution;
        }
        arr.push_back(std::move(item));
        break;
      }
    }
  }
  return arr;
}

absl::StatusOr<json> BuildQuestionsJson(
    const std::map<std::string, DecisionQuestion>& questions) {
  if (questions.empty()) {
    return absl::InvalidArgumentError(
        "decision request must contain at least one question");
  }
  if (questions.size() > kMaxDecisionQuestions) {
    return absl::InvalidArgumentError(
        "decision request exceeds maximum of 1000 questions");
  }

  json out = json::object();
  for (const auto& [qid, question] : questions) {
    if (qid.empty()) {
      return absl::InvalidArgumentError("decision question id must not be empty");
    }
    if (const auto* noul = std::get_if<NoulQuestion>(&question.payload)) {
      if (noul->instructions.empty()) {
        return absl::InvalidArgumentError(
            absl::StrCat("noul question '", qid, "' has empty instructions"));
      }
      json q = {{"type", "noul"}, {"instructions", noul->instructions}};
      if (!noul->true_criteria.empty() || !noul->false_criteria.empty()) {
        json criteria = json::object();
        if (!noul->true_criteria.empty()) {
          criteria["true"] = noul->true_criteria;
        }
        if (!noul->false_criteria.empty()) {
          criteria["false"] = noul->false_criteria;
        }
        q["criteria"] = std::move(criteria);
      }
      out[qid] = std::move(q);
    } else if (const auto* choice =
                   std::get_if<ChoiceQuestion>(&question.payload)) {
      if (choice->instructions.empty()) {
        return absl::InvalidArgumentError(
            absl::StrCat("choice question '", qid, "' has empty instructions"));
      }
      if (choice->options.size() < kMinClosedSetItems ||
          choice->options.size() > kMaxClosedSetItems) {
        return absl::InvalidArgumentError(absl::StrCat(
            "choice question '", qid, "' must define 2 to 255 options"));
      }
      json criteria = json::object();
      for (const auto& [opt_key, opt_desc] : choice->options) {
        if (opt_key.empty() || opt_desc.empty()) {
          return absl::InvalidArgumentError(absl::StrCat(
              "choice question '", qid,
              "' option keys and descriptions must be non-empty"));
        }
        criteria[opt_key] = opt_desc;
      }
      out[qid] = {{"type", "choice"},
                  {"instructions", choice->instructions},
                  {"criteria", std::move(criteria)}};
    } else if (const auto* score =
                   std::get_if<ScoreQuestion>(&question.payload)) {
      if (score->instructions.empty()) {
        return absl::InvalidArgumentError(
            absl::StrCat("score question '", qid, "' has empty instructions"));
      }
      if (score->levels.size() < kMinClosedSetItems ||
          score->levels.size() > kMaxClosedSetItems) {
        return absl::InvalidArgumentError(absl::StrCat(
            "score question '", qid, "' must define 2 to 255 rubric levels"));
      }
      json criteria = json::array();
      for (const auto& level : score->levels) {
        if (level.empty()) {
          return absl::InvalidArgumentError(absl::StrCat(
              "score question '", qid, "' rubric levels must be non-empty"));
        }
        criteria.push_back(level);
      }
      out[qid] = {{"type", "score"},
                  {"instructions", score->instructions},
                  {"criteria", std::move(criteria)}};
    }
  }
  return out;
}

DecisionTokenUsage ParseUsage(const json& resp) {
  DecisionTokenUsage usage;
  if (resp.contains("usage") && resp["usage"].is_object()) {
    const json& u = resp["usage"];
    if (!ReadNonNegativeInt64(u, "total_input_tokens", &usage.input_tokens) &&
        !ReadNonNegativeInt64(u, "input_tokens", &usage.input_tokens)) {
      ReadNonNegativeInt64(u, "prompt_tokens", &usage.input_tokens);
    }
    if (!ReadNonNegativeInt64(u, "total_output_tokens", &usage.output_tokens) &&
        !ReadNonNegativeInt64(u, "output_tokens", &usage.output_tokens)) {
      ReadNonNegativeInt64(u, "completion_tokens", &usage.output_tokens);
    }
  } else if (resp.contains("usageMetadata") &&
             resp["usageMetadata"].is_object()) {
    const json& u = resp["usageMetadata"];
    ReadNonNegativeInt64(u, "promptTokenCount", &usage.input_tokens);
    ReadNonNegativeInt64(u, "candidatesTokenCount", &usage.output_tokens);
  }
  return usage;
}

absl::Status ParseOptionalConfidence(const json& raw, std::string_view qid,
                                     std::optional<double>* out) {
  auto it = raw.find("confidence");
  if (it == raw.end() || it->is_null()) {
    *out = std::nullopt;
    return absl::OkStatus();
  }
  if (!it->is_number()) {
    return absl::InternalError(
        absl::StrCat("decision answer '", qid, "' confidence must be numeric"));
  }
  const double v = it->get<double>();
  if (!IsValidUnitProbability(v)) {
    return absl::InternalError(
        absl::StrCat("decision answer '", qid, "' confidence out of [0, 1]"));
  }
  *out = v;
  return absl::OkStatus();
}

absl::StatusOr<DecisionAnswer> ParseSingleAnswer(
    std::string_view qid, const DecisionQuestion& question, const json& raw) {
  if (!raw.is_object()) {
    return absl::InternalError(
        absl::StrCat("decision answer '", qid, "' is not a JSON object"));
  }

  std::optional<double> explicit_conf;
  if (auto s = ParseOptionalConfidence(raw, qid, &explicit_conf); !s.ok()) {
    return s;
  }

  if (std::holds_alternative<NoulQuestion>(question.payload)) {
    double prob = 0.0;
    if (!ReadFiniteDouble(raw, "noul", &prob) &&
        !ReadFiniteDouble(raw, "probability", &prob)) {
      return absl::InternalError(
          absl::StrCat("noul answer '", qid, "' missing numeric probability"));
    }
    if (!IsValidUnitProbability(prob)) {
      return absl::InternalError(
          absl::StrCat("noul answer '", qid, "' probability out of [0, 1]"));
    }
    const double conf = explicit_conf.value_or(std::max(prob, 1.0 - prob));
    return DecisionAnswer{
        .payload = NoulAnswer{.probability = prob, .confidence = conf}};
  }

  if (const auto* choice_q = std::get_if<ChoiceQuestion>(&question.payload)) {
    std::string selected;
    if (raw.contains("choice") && raw["choice"].is_string()) {
      selected = raw["choice"].get<std::string>();
    } else if (raw.contains("winner") && raw["winner"].is_string()) {
      selected = raw["winner"].get<std::string>();
    }
    if (selected.empty() ||
        choice_q->options.find(selected) == choice_q->options.end()) {
      return absl::InternalError(absl::StrCat(
          "choice answer '", qid, "' selected undeclared option '", selected,
          "'"));
    }
    ChoiceAnswer ans;
    ans.choice = std::move(selected);
    if (auto probs_it = raw.find("probabilities");
        probs_it != raw.end() && !probs_it->is_null()) {
      if (!probs_it->is_object()) {
        return absl::InternalError(absl::StrCat(
            "choice answer '", qid, "' probabilities must be a JSON object"));
      }
      for (const auto& [k, v] : probs_it->items()) {
        if (!v.is_number()) {
          return absl::InternalError(absl::StrCat(
              "choice answer '", qid, "' option probability must be numeric"));
        }
        const double p = v.get<double>();
        if (!IsValidUnitProbability(p)) {
          return absl::InternalError(absl::StrCat(
              "choice answer '", qid, "' option probability out of [0, 1]"));
        }
        if (choice_q->options.find(k) != choice_q->options.end()) {
          ans.probabilities[k] = p;
        }
      }
    }
    if (explicit_conf.has_value()) {
      ans.confidence = *explicit_conf;
    } else if (auto it = ans.probabilities.find(ans.choice);
               it != ans.probabilities.end()) {
      ans.confidence = it->second;
    }
    return DecisionAnswer{.payload = std::move(ans)};
  }

  const auto& score_q = std::get<ScoreQuestion>(question.payload);
  if (score_q.levels.size() < kMinClosedSetItems) {
    return absl::InvalidArgumentError(absl::StrCat(
        "score question '", qid, "' must define at least 2 rubric levels"));
  }
  double score_val = 0.0;
  if (!ReadFiniteDouble(raw, "score", &score_val)) {
    return absl::InternalError(
        absl::StrCat("score answer '", qid, "' missing numeric score"));
  }
  const double max_level = static_cast<double>(score_q.levels.size() - 1);
  constexpr double kEpsilon = 1e-6;
  if (score_val < -kEpsilon || score_val > max_level + kEpsilon) {
    return absl::InternalError(
        absl::StrCat("score answer '", qid, "' out of rubric bounds"));
  }
  ScoreAnswer ans;
  ans.score = std::clamp(score_val, 0.0, max_level);

  if (auto probs_it = raw.find("probabilities");
      probs_it != raw.end() && !probs_it->is_null()) {
    if (probs_it->is_object()) {
      for (const auto& [k, v] : probs_it->items()) {
        int idx = -1;
        if (!absl::SimpleAtoi(k, &idx) || idx < 0 ||
            static_cast<size_t>(idx) >= score_q.levels.size()) {
          return absl::InternalError(absl::StrCat(
              "score answer '", qid, "' has invalid level key '", k, "'"));
        }
        if (!v.is_number()) {
          return absl::InternalError(absl::StrCat(
              "score answer '", qid, "' level probability must be numeric"));
        }
        const double p = v.get<double>();
        if (!IsValidUnitProbability(p)) {
          return absl::InternalError(absl::StrCat(
              "score answer '", qid, "' level probability out of [0, 1]"));
        }
        ans.probabilities[idx] = p;
      }
    } else if (probs_it->is_array()) {
      if (probs_it->size() > score_q.levels.size()) {
        return absl::InternalError(absl::StrCat(
            "score answer '", qid, "' probabilities exceed rubric levels"));
      }
      for (size_t i = 0; i < probs_it->size(); ++i) {
        const json& elem = (*probs_it)[i];
        if (!elem.is_number()) {
          return absl::InternalError(absl::StrCat(
              "score answer '", qid, "' level probability must be numeric"));
        }
        const double p = elem.get<double>();
        if (!IsValidUnitProbability(p)) {
          return absl::InternalError(absl::StrCat(
              "score answer '", qid, "' level probability out of [0, 1]"));
        }
        ans.probabilities[static_cast<int>(i)] = p;
      }
    } else {
      return absl::InternalError(absl::StrCat(
          "score answer '", qid,
          "' probabilities must be a JSON object or array"));
    }
  }

  if (explicit_conf.has_value()) {
    ans.confidence = *explicit_conf;
  } else {
    double best_prob = 0.0;
    for (const auto& [_, p] : ans.probabilities) {
      best_prob = std::max(best_prob, p);
    }
    ans.confidence = best_prob;
  }
  return DecisionAnswer{.payload = std::move(ans)};
}

}  // namespace

DecisionInputPart DecisionInputPart::Text(std::string text_value) {
  DecisionInputPart p;
  p.kind = Kind::kText;
  p.media_type = "text";
  p.text = std::move(text_value);
  return p;
}

DecisionInputPart DecisionInputPart::ImageBase64(std::string mime_type_value,
                                                 std::string base64_data,
                                                 std::string resolution_value) {
  return InlineMedia("image", std::move(mime_type_value),
                     std::move(base64_data), std::move(resolution_value));
}

DecisionInputPart DecisionInputPart::InlineMedia(std::string media_type_value,
                                                 std::string mime_type_value,
                                                 std::string base64_data,
                                                 std::string resolution_value) {
  DecisionInputPart p;
  p.kind = Kind::kInlineMedia;
  p.media_type = std::move(media_type_value);
  p.mime_type = std::move(mime_type_value);
  p.data = std::move(base64_data);
  p.resolution = std::move(resolution_value);
  return p;
}

DecisionInputPart DecisionInputPart::FileUri(std::string mime_type_value,
                                             std::string file_uri,
                                             std::string media_type_value) {
  DecisionInputPart p;
  p.kind = Kind::kFileUri;
  p.media_type = std::move(media_type_value);
  p.mime_type = std::move(mime_type_value);
  p.uri = std::move(file_uri);
  return p;
}

DecisionInput DecisionInput::FromText(std::string text) {
  DecisionInput in;
  in.parts.push_back(DecisionInputPart::Text(std::move(text)));
  return in;
}

DecisionInput DecisionInput::FromParts(
    std::vector<DecisionInputPart> parts_list) {
  DecisionInput in;
  in.parts = std::move(parts_list);
  return in;
}

DecisionInput DecisionInput::FromJson(std::string json_payload) {
  DecisionInput in;
  in.is_raw_json = true;
  in.raw_json = std::move(json_payload);
  return in;
}

DecisionQuestionKind DecisionQuestion::kind() const noexcept {
  if (std::holds_alternative<NoulQuestion>(payload)) {
    return DecisionQuestionKind::kNoul;
  }
  if (std::holds_alternative<ChoiceQuestion>(payload)) {
    return DecisionQuestionKind::kChoice;
  }
  return DecisionQuestionKind::kScore;
}

DecisionQuestion DecisionQuestion::Noul(std::string instructions,
                                        std::string true_criteria,
                                        std::string false_criteria) {
  return DecisionQuestion{
      .payload = NoulQuestion{.instructions = std::move(instructions),
                              .true_criteria = std::move(true_criteria),
                              .false_criteria = std::move(false_criteria)}};
}

DecisionQuestion DecisionQuestion::Choice(
    std::string instructions, std::map<std::string, std::string> options) {
  return DecisionQuestion{
      .payload = ChoiceQuestion{.instructions = std::move(instructions),
                                .options = std::move(options)}};
}

DecisionQuestion DecisionQuestion::Score(std::string instructions,
                                         std::vector<std::string> levels) {
  return DecisionQuestion{
      .payload = ScoreQuestion{.instructions = std::move(instructions),
                               .levels = std::move(levels)}};
}

DecisionQuestionKind DecisionAnswer::kind() const noexcept {
  if (std::holds_alternative<NoulAnswer>(payload)) {
    return DecisionQuestionKind::kNoul;
  }
  if (std::holds_alternative<ChoiceAnswer>(payload)) {
    return DecisionQuestionKind::kChoice;
  }
  return DecisionQuestionKind::kScore;
}

double DecisionAnswer::confidence() const noexcept {
  return std::visit([](const auto& v) { return v.confidence; }, payload);
}

const NoulAnswer* DecisionAnswer::AsNoul() const noexcept {
  return std::get_if<NoulAnswer>(&payload);
}

const ChoiceAnswer* DecisionAnswer::AsChoice() const noexcept {
  return std::get_if<ChoiceAnswer>(&payload);
}

const ScoreAnswer* DecisionAnswer::AsScore() const noexcept {
  return std::get_if<ScoreAnswer>(&payload);
}

const DecisionAnswer* DecisionResult::FindAnswer(
    std::string_view question_id, double min_confidence) const noexcept {
  if (degraded) return nullptr;
  auto it = answers.find(question_id);
  if (it == answers.end()) return nullptr;
  if (!(it->second.confidence() >= min_confidence)) return nullptr;
  return &it->second;
}

const NoulAnswer* DecisionResult::FindNoul(
    std::string_view question_id, double min_confidence) const noexcept {
  const DecisionAnswer* ans = FindAnswer(question_id, min_confidence);
  return ans ? ans->AsNoul() : nullptr;
}

const ChoiceAnswer* DecisionResult::FindChoice(
    std::string_view question_id, double min_confidence) const noexcept {
  const DecisionAnswer* ans = FindAnswer(question_id, min_confidence);
  return ans ? ans->AsChoice() : nullptr;
}

const ScoreAnswer* DecisionResult::FindScore(
    std::string_view question_id, double min_confidence) const noexcept {
  const DecisionAnswer* ans = FindAnswer(question_id, min_confidence);
  return ans ? ans->AsScore() : nullptr;
}

absl::Status ValidateDecisionInputPart(const DecisionInputPart& part,
                                       std::string_view context_prefix) {
  switch (part.kind) {
    case DecisionInputPart::Kind::kText:
      if (part.text.empty()) {
        return absl::InvalidArgumentError(
            absl::StrCat(context_prefix, " text part must not be empty"));
      }
      return absl::OkStatus();
    case DecisionInputPart::Kind::kInlineMedia:
      if (part.media_type.empty() || part.mime_type.empty() ||
          part.data.empty()) {
        return absl::InvalidArgumentError(absl::StrCat(
            context_prefix,
            " inline media part requires media_type, mime_type, and data"));
      }
      return absl::OkStatus();
    case DecisionInputPart::Kind::kFileUri:
      if (part.media_type.empty() || part.mime_type.empty() ||
          part.uri.empty()) {
        return absl::InvalidArgumentError(absl::StrCat(
            context_prefix,
            " file_uri part requires media_type, mime_type, and uri"));
      }
      return absl::OkStatus();
  }
  return absl::InvalidArgumentError(
      absl::StrCat(context_prefix, " contains unknown part kind"));
}

absl::StatusOr<std::string> BuildDecisionRequestBody(
    std::string_view model, const DecisionRequest& req,
    DecisionWireProtocol protocol) {
  if (auto s = ValidateModelName(model); !s.ok()) return s;

  auto input_json = BuildInputJson(req.input);
  if (!input_json.ok()) return input_json.status();

  auto questions_json = BuildQuestionsJson(req.questions);
  if (!questions_json.ok()) return questions_json.status();

  json body = json::object();
  body["model"] = std::string(model);
  const char* input_field =
      protocol == DecisionWireProtocol::kSystemOne ? "state" : "input";
  body[input_field] = *std::move(input_json);
  body["questions"] = *std::move(questions_json);
  return DumpJsonLenient(body);
}

absl::StatusOr<DecisionResult> ParseDecisionResponse(
    std::string_view body, const DecisionRequest& req) {
  if (req.questions.empty()) {
    return absl::InvalidArgumentError(
        "decision request must contain at least one question");
  }

  json resp = json::parse(body, nullptr, false);
  if (resp.is_discarded() || !resp.is_object()) {
    return absl::InternalError("decision response is not a valid JSON object");
  }
  if (!resp.contains("answers") || !resp["answers"].is_object()) {
    return absl::InternalError("decision response missing 'answers' object");
  }

  DecisionResult out;
  if (resp.contains("model") && resp["model"].is_string()) {
    out.model = resp["model"].get<std::string>();
  }
  out.usage = ParseUsage(resp);

  const json& answers_obj = resp["answers"];
  for (const auto& [qid, question] : req.questions) {
    auto it = answers_obj.find(qid);
    if (it == answers_obj.end()) {
      return absl::InternalError(absl::StrCat(
          "decision response omitted answer for question '", qid, "'"));
    }
    auto parsed = ParseSingleAnswer(qid, question, *it);
    if (!parsed.ok()) return parsed.status();
    out.answers.emplace(qid, *std::move(parsed));
  }
  return out;
}

GeminiDecisionBackend::GeminiDecisionBackend(GeminiDecisionOptions opts,
                                             net::IHttpClient& http)
    : opts_(std::move(opts)),
      http_(http),
      describe_(absl::StrCat(
          opts_.protocol == DecisionWireProtocol::kSystemOne
              ? "systemone:"
              : "gemini-decision:",
          opts_.model)) {}

std::shared_ptr<GeminiDecisionBackend> GeminiDecisionBackend::Create(
    GeminiDecisionOptions opts, net::IHttpClient& http) {
  return std::shared_ptr<GeminiDecisionBackend>(
      new GeminiDecisionBackend(std::move(opts), http));
}

asio::awaitable<DecisionResult> GeminiDecisionBackend::Evaluate(
    DecisionRequest req, const CancelToken& cancel) {
  bool timed_out = false;
  try {
    if (cancel.IsCancelled()) {
      co_return MakeDegradedResult(DecisionFallbackReason::kCancelled,
                                   absl::CancelledError("cancelled"));
    }

    const auto deadline_budget = req.timeout_override.value_or(opts_.timeout);
    if (deadline_budget <= std::chrono::milliseconds::zero()) {
      co_return MakeDegradedResult(
          DecisionFallbackReason::kTimeout,
          absl::DeadlineExceededError(
              "decision deadline budget is non-positive"));
    }

    if (opts_.base_url.empty()) {
      co_return MakeDegradedResult(
          DecisionFallbackReason::kInvalidRequest,
          absl::InvalidArgumentError("decision base_url must not be empty"));
    }

    auto body_or = BuildDecisionRequestBody(opts_.model, req, opts_.protocol);
    if (!body_or.ok()) {
      co_return MakeDegradedResult(DecisionFallbackReason::kInvalidRequest,
                                   body_or.status());
    }

    std::string_view base = absl::StripSuffix(opts_.base_url, "/");
    const std::string_view endpoint =
        opts_.protocol == DecisionWireProtocol::kSystemOne ? "/systemone"
                                                           : "/decisions";

    net::HttpRequest http_req;
    http_req.url = absl::StrCat(base, endpoint);
    http_req.body = *std::move(body_or);
    http_req.headers = {{"Content-Type", "application/json"}};
    if (!opts_.api_key.empty()) {
      if (opts_.protocol == DecisionWireProtocol::kSystemOne) {
        http_req.headers.emplace_back(
            "Authorization", absl::StrCat("Bearer ", opts_.api_key));
      } else {
        http_req.headers.emplace_back("x-goog-api-key", opts_.api_key);
      }
    }

    // Per-call CancelSource bridged via weak_ptr from `cancel` so we never
    // accumulate dangling closures on long-lived session CancelSources.
    auto call_cancel = std::make_shared<CancelSource>();
    cancel.OnCancel([w = std::weak_ptr<CancelSource>(call_cancel)]() {
      if (auto c = w.lock()) c->Cancel();
    });

    auto wait_deadline = [&]() -> asio::awaitable<void> {
      auto exec = co_await asio::this_coro::executor;
      auto timer = std::make_shared<asio::steady_timer>(exec);
      timer->expires_after(deadline_budget);
      call_cancel->Token().OnCancel(
          [exec, w = std::weak_ptr<asio::steady_timer>(timer)]() {
            asio::post(exec, [w]() {
              if (auto t = w.lock()) t->cancel();
            });
          });
      auto [ec] =
          co_await timer->async_wait(asio::as_tuple(asio::use_awaitable));
      if (!ec) {
        timed_out = true;
        call_cancel->Cancel();
      }
      co_return;
    };

    using namespace asio::experimental::awaitable_operators;
    net::HttpResponseHead head;
    auto raced = co_await (
        http_.Post(std::move(http_req), call_cancel->Token(), &head) ||
        wait_deadline());

    if (cancel.IsCancelled()) {
      co_return MakeDegradedResult(DecisionFallbackReason::kCancelled,
                                   absl::CancelledError("cancelled"));
    }
    if (timed_out || raced.index() == 1) {
      co_return MakeDegradedResult(
          DecisionFallbackReason::kTimeout,
          absl::DeadlineExceededError(absl::StrCat(
              "decision request exceeded ", deadline_budget.count(), "ms")));
    }

    auto& post_result = std::get<0>(raced);
    if (!post_result.ok()) {
      co_return MakeDegradedResult(
          DecisionFallbackReason::kTransportError,
          ScrubStatus(post_result.status(), opts_.api_key));
    }

    auto parsed = ParseDecisionResponse(*post_result, req);
    if (!parsed.ok()) {
      co_return MakeDegradedResult(
          DecisionFallbackReason::kProtocolError,
          ScrubStatus(parsed.status(), opts_.api_key));
    }
    co_return *std::move(parsed);
  } catch (const std::exception& ex) {
    if (cancel.IsCancelled()) {
      co_return MakeDegradedResult(DecisionFallbackReason::kCancelled,
                                   absl::CancelledError("cancelled"));
    }
    if (timed_out) {
      co_return MakeDegradedResult(
          DecisionFallbackReason::kTimeout,
          absl::DeadlineExceededError("decision request timed out"));
    }
    co_return MakeDegradedResult(
        DecisionFallbackReason::kTransportError,
        ScrubStatus(absl::UnavailableError(ex.what()), opts_.api_key));
  }
}

}  // namespace agentflow
