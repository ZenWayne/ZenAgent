// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/inference/openai/stream_accumulator.cc
#include "agentflow/inference/openai/stream_accumulator.h"

#include <nlohmann/json.hpp>

#include "agentflow/core/json_text.h"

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
  if (model_.empty()) {
    if (auto model = JsonStringOpt(f, "model")) {
      model_.assign(*model);
    }
  }
  if (const json* u = JsonObjectPtr(f, "usage")) {
    if (const auto prompt = JsonInt64Opt(*u, "prompt_tokens");
        prompt && *prompt >= 0) {
      usage_.input_tokens = *prompt;
    }
    if (auto output = OutputTokenCount(*u, provider_)) {
      usage_.output_tokens = *output;
    }
    if (auto cached = CachedInputTokenCount(*u, provider_)) {
      usage_.cached_input_tokens = *cached;
    }
  }
  const json* choices = JsonArrayPtr(f, "choices");
  if (choices == nullptr || choices->empty()) {
    return {};
  }
  const json& choice = (*choices)[0];
  if (!choice.is_object()) return {};

  // finish_reason hangs off the CHOICE, not the delta, and the chunk carrying
  // it usually has an empty delta -- or, from some providers, no delta key at
  // all. Read it BEFORE the delta guard below, or that guard swallows it.
  // JsonStringOpt also screens out the null every non-final chunk sends.
  if (auto finish_reason = JsonStringOpt(choice, "finish_reason")) {
    finish_reason_.assign(*finish_reason);
  }

  const json* delta = JsonObjectPtr(choice, "delta");
  if (delta == nullptr) return {};

  std::string text_delta;
  if (auto content = JsonStringOpt(*delta, "content")) {
    text_delta.assign(*content);
    text_.append(*content);
  }

  // Thinking mode: reasoning_content arrives as its own delta field, parallel
  // to content. Accumulate it so the canonical assistant message can carry it
  // back — DeepSeek rejects a follow-up request (with tools) that drops it.
  if (auto reasoning = JsonStringOpt(*delta, "reasoning_content")) {
    reasoning_.append(*reasoning);
  }

  if (const json* tool_calls = JsonArrayPtr(*delta, "tool_calls")) {
    for (const auto& tc : *tool_calls) {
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
      int index = 0;
      if (const json* idx_field = JsonField(tc, "index")) {
        if (!idx_field->is_number_integer()) continue;
        index = idx_field->get<int>();
      }
      PartialCall& call = calls_[index];
      if (auto metadata = ReadToolHistoryMetadata(family_, tc); !metadata.is_null()) {
        call.history_metadata = std::move(metadata);
      }
      // id and name appear only in this index's FIRST frame; never overwrite
      // them with a later frame's absent value.
      if (auto id = JsonStringOpt(tc, "id")) {
        call.id.assign(*id);
      }
      if (const json* fn = JsonObjectPtr(tc, "function")) {
        if (auto name = JsonStringOpt(*fn, "name")) {
          call.name.assign(*name);
        }
        if (auto args = JsonStringOpt(*fn, "arguments")) {
          // Fragment — append, never replace.
          call.arguments.append(*args);
        }
      }
    }
  }
  return text_delta;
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
  if (!usage_.empty()) {
    json u = {{"input_tokens", usage_.input_tokens},
              {"output_tokens", usage_.output_tokens}};
    if (usage_.cached_input_tokens > 0) {
      u["cached_input_tokens"] = usage_.cached_input_tokens;
    }
    out["usage"] = std::move(u);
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
