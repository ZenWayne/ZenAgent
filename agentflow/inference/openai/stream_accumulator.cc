// agentflow/inference/openai/stream_accumulator.cc
#include "agentflow/inference/openai/stream_accumulator.h"

#include <nlohmann/json.hpp>

namespace agentflow::openai {
namespace {
using json = nlohmann::json;
}  // namespace

std::string StreamAccumulator::Feed(std::string_view frame_json) {
  json f = json::parse(frame_json, nullptr, /*allow_exceptions=*/false);
  if (f.is_discarded()) return {};
  // Read usage BEFORE the choices guard: the include_usage frame carries an
  // empty choices array, which that guard rejects. Type-checked per field so
  // a null/wrong-typed usage is ignored, not a crash.
  if (f.is_object() && model_.empty() && f.contains("model") && f["model"].is_string()) {
    model_ = f["model"].get<std::string>();
  }
  if (f.is_object() && f.contains("usage") && f["usage"].is_object()) {
    const json& u = f["usage"];
    if (u.contains("prompt_tokens") && ValidTokenCount(u["prompt_tokens"])) {
      input_tokens_ = u["prompt_tokens"].get<long long>();
    }
    if (auto output = OutputTokenCount(u, provider_)) output_tokens_ = *output;
  }
  if (!f.contains("choices") || !f["choices"].is_array() ||
      f["choices"].empty()) {
    return {};
  }
  const json& choice = f["choices"][0];
  if (!choice.is_object()) return {};

  // finish_reason hangs off the CHOICE, not the delta, and the chunk carrying
  // it usually has an empty delta -- or, from some providers, no delta key at
  // all. Read it BEFORE the delta guard below, or that guard swallows it.
  // is_string() also screens out the null every non-final chunk sends.
  if (choice.contains("finish_reason") && choice["finish_reason"].is_string()) {
    finish_reason_ = choice["finish_reason"].get<std::string>();
  }

  if (!choice.contains("delta") || !choice["delta"].is_object()) return {};
  const json& delta = choice["delta"];

  std::string text_delta;
  if (delta.contains("content") && delta["content"].is_string()) {
    text_delta = delta["content"].get<std::string>();
    text_.append(text_delta);
  }

  // Thinking mode: reasoning_content arrives as its own delta field, parallel
  // to content. Accumulate it so the canonical assistant message can carry it
  // back — DeepSeek rejects a follow-up request (with tools) that drops it.
  if (delta.contains("reasoning_content") &&
      delta["reasoning_content"].is_string()) {
    reasoning_.append(delta["reasoning_content"].get<std::string>());
  }

  if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
    for (const auto& tc : delta["tool_calls"]) {
      // Guard: an element of tool_calls that is not an object (stray
      // number/string/null from a malformed frame) would make
      // tc.value() throw type_error.306 — skip it instead of crashing.
      if (!tc.is_object()) continue;
      // is_object() alone is NOT enough: value() also throws type_error.302
      // when the key exists with the wrong type, e.g. {"index": null}.
      //
      // Absent index -> 0. OpenAI always sends one, but defaulting keeps a
      // single-tool-call stream working if a provider omits it.
      //
      // PRESENT but wrong-typed -> DROP the entry. Do NOT fall back to 0:
      // that collides the junk with a genuine index-0 call, overwriting its
      // id and name and concatenating its arguments into invalid JSON. A
      // malformed frame must never corrupt a valid tool call.
      if (tc.contains("index") && !tc["index"].is_number_integer()) continue;
      const int index = tc.contains("index") ? tc["index"].get<int>() : 0;
      PartialCall& call = calls_[index];
      if (auto metadata = ReadToolHistoryMetadata(family_, tc); !metadata.is_null()) {
        call.history_metadata = std::move(metadata);
      }
      // id and name appear only in this index's FIRST frame; never overwrite
      // them with a later frame's absent value.
      if (tc.contains("id") && tc["id"].is_string()) {
        call.id = tc["id"].get<std::string>();
      }
      if (tc.contains("function") && tc["function"].is_object()) {
        const json& fn = tc["function"];
        if (fn.contains("name") && fn["name"].is_string()) {
          call.name = fn["name"].get<std::string>();
        }
        if (fn.contains("arguments") && fn["arguments"].is_string()) {
          // Fragment — append, never replace.
          call.arguments.append(fn["arguments"].get<std::string>());
        }
      }
      if (!call.start_reported && !call.name.empty()) {
        call.start_reported = true;
        started_calls_.push_back(StartedToolCall{call.id, call.name});
      }
    }
  }
  return text_delta;
}

std::vector<StreamAccumulator::StartedToolCall>
StreamAccumulator::TakeStartedToolCalls() {
  std::vector<StartedToolCall> out;
  out.swap(started_calls_);
  return out;
}

void StreamAccumulator::SaveToolHistory(const ToolHistoryOrigin& origin,
                                        json& assistant) const {
  if (calls_.empty()) return;
  assistant[kToolHistoryOrigin] = EncodeToolHistoryOrigin(origin);
  auto& tool_calls = assistant.at("tool_calls");
  size_t position = 0;
  for (const auto& [index, call] : calls_) {
    if (!call.history_metadata.is_null()) {
      tool_calls.at(position)[kToolHistoryMetadata] = call.history_metadata;
    }
    ++position;
  }
}

std::string StreamAccumulator::Canonical() const {
  json out = {{"role", "assistant"}};
  out["content"] = json::array({{{"type", "text"}, {"text", text_}}});
  if (!reasoning_.empty()) out["reasoning_content"] = reasoning_;
  if (!finish_reason_.empty()) out["finish_reason"] = finish_reason_;
  if (input_tokens_ > 0 || output_tokens_ > 0) {
    out["usage"] = {{"input_tokens", input_tokens_},
                    {"output_tokens", output_tokens_}};
  }
  if (!model_.empty()) out["model"] = model_;

  if (!calls_.empty()) {
    json arr = json::array();
    for (const auto& [index, call] : calls_) {  // std::map → ordered by index
      arr.push_back({{"id", call.id},
                     {"type", "function"},
                     {"function",
                      {{"name", call.name}, {"arguments", call.arguments}}}});
    }
    out["tool_calls"] = std::move(arr);
  }
  return out.dump();
}

}  // namespace agentflow::openai
