// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/inference/decision_backend.h
//
// Vendor-agnostic System 1 structured decision interface (Noul / Choice / Score
// with calibrated probabilities and confidence) and the built-in
// GeminiDecisionBackend for Google's Gemini Decisions API
// (POST /v1beta/decisions, default model "gemini-decision-1", zero output
// tokens, native multimodal input), plus lightweight wire mapping for
// System One endpoints (TypeSafe jev / OpenRouter POST /v1/systemone).
//
// Strict Fail-Open contract: Evaluate() enforces a hard latency budget
// (default 180ms) via CancelToken + Asio deadline cancellation and NEVER throws
// or aborts a turn on timeout, transport error, or malformed upstream JSON;
// instead it returns a degraded DecisionResult so callers safely fall back to
// default System 2 behavior.
#ifndef AGENTFLOW_INFERENCE_DECISION_BACKEND_H_
#define AGENTFLOW_INFERENCE_DECISION_BACKEND_H_

#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/awaitable.hpp>

#include "agentflow/core/cancel.h"
#include "agentflow/net/http_client.h"

namespace agentflow {

enum class DecisionQuestionKind {
  kNoul,
  kChoice,
  kScore,
};

// One part of a multimodal or text decision input.
struct DecisionInputPart {
  enum class Kind {
    kText,
    kInlineMedia,
    kFileUri,
  };

  Kind kind = Kind::kText;
  // Wire discriminator for media blocks: "text", "image", "audio", "video",
  // or "document".
  std::string media_type = "text";
  std::string text;
  std::string mime_type;
  // Base64-encoded payload for kInlineMedia.
  std::string data;
  // Remote / Files API URI for kFileUri.
  std::string uri;
  // Optional resolution hint ("low", "medium", "high", "ultra_high").
  std::string resolution;

  static DecisionInputPart Text(std::string text_value);
  static DecisionInputPart ImageBase64(std::string mime_type_value,
                                       std::string base64_data,
                                       std::string resolution_value = "");
  static DecisionInputPart InlineMedia(std::string media_type_value,
                                       std::string mime_type_value,
                                       std::string base64_data,
                                       std::string resolution_value = "");
  static DecisionInputPart FileUri(std::string mime_type_value,
                                   std::string file_uri,
                                   std::string media_type_value = "document");
};

// Shared input evaluated simultaneously against all questions in a request.
struct DecisionInput {
  std::vector<DecisionInputPart> parts;
  // When true, `raw_json` carries a pre-serialized JSON value (object, array,
  // or primitive) sent verbatim as the structured input/state payload.
  bool is_raw_json = false;
  std::string raw_json;

  static DecisionInput FromText(std::string text);
  static DecisionInput FromParts(std::vector<DecisionInputPart> parts_list);
  static DecisionInput FromJson(std::string json_payload);
};

// Yes/No boolean probability question ("noul").
struct NoulQuestion {
  std::string instructions;
  // Optional disambiguation descriptions for true ("yes") and false ("no").
  std::string true_criteria;
  std::string false_criteria;
};

// Closed-set mutually exclusive single-choice question (2..255 options).
struct ChoiceQuestion {
  std::string instructions;
  // Maps option key -> description of when that option applies.
  std::map<std::string, std::string> options;
};

// Ordered rubric scale question (2..255 levels indexed 0..N-1).
struct ScoreQuestion {
  std::string instructions;
  // Ordered rubric descriptions from level 0 (lowest) to level N-1 (highest).
  std::vector<std::string> levels;
};

struct DecisionQuestion {
  using Payload = std::variant<NoulQuestion, ChoiceQuestion, ScoreQuestion>;
  Payload payload;

  DecisionQuestionKind kind() const noexcept;

  static DecisionQuestion Noul(std::string instructions,
                               std::string true_criteria = "",
                               std::string false_criteria = "");
  static DecisionQuestion Choice(std::string instructions,
                                 std::map<std::string, std::string> options);
  static DecisionQuestion Score(std::string instructions,
                                std::vector<std::string> levels);
};

struct DecisionRequest {
  DecisionInput input;
  // Maps caller-defined question_id -> typed question definition.
  std::map<std::string, DecisionQuestion> questions;
  // Optional per-call hard deadline override; falls back to backend default.
  std::optional<std::chrono::milliseconds> timeout_override;
};

struct NoulAnswer {
  double probability = 0.0;  // Calibrated P(yes) in [0.0, 1.0].
  double confidence = 0.0;   // Certainty in [0.0, 1.0].
};

struct ChoiceAnswer {
  std::string choice;                           // Winning option key.
  double confidence = 0.0;                      // Certainty in [0.0, 1.0].
  std::map<std::string, double> probabilities;  // Per-option probabilities.
};

struct ScoreAnswer {
  double score = 0.0;                   // Probability-weighted expected level.
  double confidence = 0.0;              // Certainty in [0.0, 1.0].
  std::map<int, double> probabilities;  // Level index -> probability.
};

struct DecisionAnswer {
  using Payload = std::variant<NoulAnswer, ChoiceAnswer, ScoreAnswer>;
  Payload payload;

  DecisionQuestionKind kind() const noexcept;
  double confidence() const noexcept;

  const NoulAnswer* AsNoul() const noexcept;
  const ChoiceAnswer* AsChoice() const noexcept;
  const ScoreAnswer* AsScore() const noexcept;
};

enum class DecisionFallbackReason {
  kNone,
  kTimeout,
  kCancelled,
  kTransportError,
  kProtocolError,
  kInvalidRequest,
};

struct DecisionTokenUsage {
  int64_t input_tokens = 0;
  int64_t output_tokens = 0;  // Zero output tokens for decision models.
};

struct DecisionResult {
  // True when strict Fail-Open triggered; `answers` is empty on degradation so
  // callers fall back cleanly without special-case error handling.
  bool degraded = false;
  DecisionFallbackReason fallback_reason = DecisionFallbackReason::kNone;
  absl::Status status = absl::OkStatus();
  std::string model;
  std::map<std::string, DecisionAnswer, std::less<>> answers;
  DecisionTokenUsage usage;

  // Returns nullptr when `degraded`, missing, wrong kind, or below
  // `min_confidence`.
  const DecisionAnswer* FindAnswer(std::string_view question_id,
                                   double min_confidence = 0.0) const noexcept;
  const NoulAnswer* FindNoul(std::string_view question_id,
                             double min_confidence = 0.0) const noexcept;
  const ChoiceAnswer* FindChoice(std::string_view question_id,
                                 double min_confidence = 0.0) const noexcept;
  const ScoreAnswer* FindScore(std::string_view question_id,
                               double min_confidence = 0.0) const noexcept;
};

// Vendor-agnostic System 1 decision backend seam.
class IDecisionBackend {
 public:
  virtual ~IDecisionBackend() = default;

  // Evaluates `req` within the configured hard latency budget. Always
  // Fail-Open: timeouts, cancellations, HTTP failures, and malformed payloads
  // return `DecisionResult{.degraded = true, ...}` rather than propagating an
  // error into the System 2 turn.
  virtual asio::awaitable<DecisionResult> Evaluate(
      DecisionRequest req, const CancelToken& cancel) = 0;

  // Human-readable identifier for traces (e.g. "gemini-decision:gemini-decision-1").
  // MUST NOT contain credentials.
  virtual std::string_view Describe() const = 0;
};

// Wire protocol dialect for HTTP decision backends.
enum class DecisionWireProtocol {
  // Google Gemini Decisions API:
  //   POST {base_url}/decisions
  //   Header: x-goog-api-key: <api_key>
  //   Body:   {"model": ..., "input": ..., "questions": ...}
  kGeminiDecisions,

  // TypeSafe Jev / OpenRouter System One API:
  //   POST {base_url}/systemone
  //   Header: Authorization: Bearer <api_key>
  //   Body:   {"model": ..., "state": ..., "questions": ...}
  kSystemOne,
};

struct GeminiDecisionOptions {
  // Base API URL without trailing endpoint suffix ("/decisions" or "/systemone"
  // is appended according to `protocol`).
  std::string base_url = "https://generativelanguage.googleapis.com/v1beta";
  // Sent exclusively in the protocol's auth header; omitted when empty; NEVER
  // placed in URLs, request bodies, Describe(), or returned error messages.
  std::string api_key;
  std::string model = "gemini-decision-1";
  DecisionWireProtocol protocol = DecisionWireProtocol::kGeminiDecisions;
  // Hard per-call deadline budget (150-200ms recommended for Pre-Turn System 1).
  std::chrono::milliseconds timeout{180};
};

// Pure validation and wire-mapping helpers exposed for shared reuse and direct
// unit testing.
inline bool IsValidUnitProbability(double v) noexcept {
  return std::isfinite(v) && v >= 0.0 && v <= 1.0;
}

absl::Status ValidateDecisionInputPart(
    const DecisionInputPart& part,
    std::string_view context_prefix = "decision");

absl::StatusOr<std::string> BuildDecisionRequestBody(
    std::string_view model, const DecisionRequest& req,
    DecisionWireProtocol protocol = DecisionWireProtocol::kGeminiDecisions);

absl::StatusOr<DecisionResult> ParseDecisionResponse(
    std::string_view body, const DecisionRequest& req);

class GeminiDecisionBackend : public IDecisionBackend {
 public:
  // `http` must outlive the backend.
  static std::shared_ptr<GeminiDecisionBackend> Create(
      GeminiDecisionOptions opts, net::IHttpClient& http);

  asio::awaitable<DecisionResult> Evaluate(DecisionRequest req,
                                           const CancelToken& cancel) override;

  std::string_view Describe() const override { return describe_; }

 private:
  GeminiDecisionBackend(GeminiDecisionOptions opts, net::IHttpClient& http);

  GeminiDecisionOptions opts_;
  net::IHttpClient& http_;
  std::string describe_;
};

}  // namespace agentflow

#endif  // AGENTFLOW_INFERENCE_DECISION_BACKEND_H_
