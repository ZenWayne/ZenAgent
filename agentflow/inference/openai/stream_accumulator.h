// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/inference/openai/stream_accumulator.h
#ifndef AGENTFLOW_INFERENCE_OPENAI_STREAM_ACCUMULATOR_H_
#define AGENTFLOW_INFERENCE_OPENAI_STREAM_ACCUMULATOR_H_

#include <map>
#include <string>
#include <string_view>

#include "agentflow/inference/openai/token_usage.h"
#include "agentflow/inference/openai/tool_history.h"

namespace agentflow::openai {

// Accumulates OpenAI streaming frames into one canonical assistant message.
//
// Tool-call arguments arrive fragmented: for a given `index`, the first frame
// carries `id` and `function.name`, and every later frame carries only another
// piece of `function.arguments` to concatenate. Getting this wrong produces
// truncated or interleaved JSON arguments, so it is covered exhaustively by
// stream_accumulator_test.
//
// Malformed frames are ignored rather than treated as errors — a stray
// keep-alive must not abort a half-finished answer.
class StreamAccumulator {
 public:
  explicit StreamAccumulator(UsageProvider provider = UsageProvider::kOpenAi,
                             ModelFamily family = ModelFamily::kGeneric)
      : provider_(provider), family_(family) {}

  // Feeds one SSE data payload (already stripped; never "[DONE]").
  // Returns the text delta this frame contained, or "" if it carried none.
  std::string Feed(std::string_view frame_json);

  // The canonical assistant JSON for everything fed so far.
  std::string Canonical() const;

  // Adds private continuation metadata to the assistant message kept in history.
  void SaveToolHistory(const ToolHistoryOrigin& origin,
                       nlohmann::json& assistant) const;

  long long input_tokens() const { return usage_.input_tokens; }
  long long output_tokens() const { return usage_.output_tokens; }
  long long cached_input_tokens() const { return usage_.cached_input_tokens; }
  const TokenUsage& usage() const { return usage_; }
  const std::string& finish_reason() const { return finish_reason_; }
  const std::string& served_model() const { return model_; }

 private:
  UsageProvider provider_;
  ModelFamily family_;

  struct PartialCall {
    std::string id;
    std::string name;
    std::string arguments;
    nlohmann::json history_metadata;
  };

  std::string text_;
  // choices[0].finish_reason: "stop" | "length" | "tool_calls" |
  // "content_filter". Carried into the canonical message because it is the
  // only thing that distinguishes "the model had nothing to say" from "the
  // model was cut off at the token limit" -- both otherwise arrive as an
  // empty assistant turn. Every non-final chunk sends it as null, which is
  // NOT a value and must never overwrite a real one.
  std::string finish_reason_;
  // Thinking-mode (reasoner) content. DeepSeek requires the previous turn's
  // reasoning_content to be passed back when the request carries tools;
  // dropping it makes the next request fail (see guides/thinking_mode).
  std::string reasoning_;
  // Keyed by the stream's `index` so parallel calls stay separate and ordered.
  std::map<int, PartialCall> calls_;
  // Token usage for billing and prompt-cache observability. With
  // stream_options.include_usage the provider sends it on the last frame
  // (whose choices array is empty). All zeros means none was received, and
  // Canonical() then omits the usage key.
  TokenUsage usage_;
  // The model the provider says it served (top-level "model" of the frames),
  // which can differ from the requested one; empty when none was sent.
  std::string model_;
};

}  // namespace agentflow::openai
#endif  // AGENTFLOW_INFERENCE_OPENAI_STREAM_ACCUMULATOR_H_
