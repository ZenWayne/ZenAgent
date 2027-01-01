// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/inference/openai/message_map.cc
#include "agentflow/inference/openai/message_map.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <unordered_set>

#include "absl/status/status.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"

#include "agentflow/core/json_text.h"

namespace agentflow::openai {
namespace {

using json = nlohmann::json;

// Flattens a canonical content array into a single string. Canonical content
// is [{"type":"text","text":"..."}]; OpenAI wants a plain string.
std::string FlattenContent(const json& content) {
  if (content.is_string()) return content.get<std::string>();
  if (!content.is_array()) return {};
  std::string out;
  for (const auto& item : content) {
    // json::value() THROWS type_error.306 on a non-object and
    // type_error.302 when a present key has the wrong type (e.g.
    // {"type":42}). Remote model output is untrusted — never read a field
    // without proving BOTH that its container is an object AND that the
    // field has the type we are about to read it as. Same shape as
    // StreamAccumulator::Feed.
    if (JsonStringView(item, "type") != "text") continue;
    if (auto text = JsonStringOpt(item, "text")) {
      out.append(*text);
    }
  }
  return out;
}

bool IsImageRef(const json& item) {
  return JsonStringView(item, "type") == "image_ref" &&
         !JsonStringView(item, "key").empty();
}

bool HasImageRef(const json& content) {
  if (!content.is_array()) return false;
  return std::any_of(content.begin(), content.end(), IsImageRef);
}

// text + image_ref 保序输出；其它类型丢弃（与 FlattenContent 同样的防御）。
json UserContentWithImages(const json& content) {
  json out = json::array();
  for (const auto& item : content) {
    const std::string_view type = JsonStringView(item, "type");
    if (type == "image_ref") {
      if (const auto key = JsonStringOpt(item, "key"); key && !key->empty()) {
        out.push_back({{"type", "image_ref"}, {"key", std::string(*key)}});
      }
    } else if (type == "text") {
      if (const auto text = JsonStringOpt(item, "text")) {
        out.push_back({{"type", "text"}, {"text", std::string(*text)}});
      }
    }
  }
  return out;
}

constexpr std::size_t kMaxToolAttachedImages = 4;

std::optional<json> BuildToolAttachedImagesMessage(const json& canonical_msg) {
  const json* attached = JsonArrayPtr(canonical_msg, "attached_images");
  if (attached == nullptr || attached->empty()) return std::nullopt;

  json parts = json::array();
  std::vector<std::string_view> seen_keys;
  seen_keys.reserve(kMaxToolAttachedImages);
  for (const auto& item : *attached) {
    if (seen_keys.size() >= kMaxToolAttachedImages) break;
    if (!item.is_object()) continue;
    const auto key = JsonStringOpt(item, "key");
    if (!key || absl::StripAsciiWhitespace(*key).empty()) continue;
    if (std::find(seen_keys.begin(), seen_keys.end(), *key) !=
        seen_keys.end()) {
      continue;
    }
    seen_keys.push_back(*key);

    std::string text = "[Tool image attachment]";
    if (const auto label = JsonStringOpt(item, "label")) {
      const std::string_view clean_label = absl::StripAsciiWhitespace(*label);
      if (!clean_label.empty()) {
        text = absl::StrCat("[Tool image attachment: ", clean_label, "]");
      }
    }
    parts.push_back({{"type", "text"}, {"text", std::move(text)}});
    parts.push_back({{"type", "image_ref"}, {"key", std::string(*key)}});
  }
  if (parts.empty()) return std::nullopt;
  return json{{"role", "user"}, {"content", std::move(parts)}};
}

}  // namespace

std::optional<nlohmann::json> SystemMessage(
    std::string_view system_message_json) {
  if (system_message_json.empty()) return std::nullopt;
  json arr = json::parse(system_message_json, nullptr, false);
  if (arr.is_discarded()) return std::nullopt;
  std::string text = FlattenContent(arr);
  if (text.empty()) return std::nullopt;
  return json{{"role", "system"}, {"content", std::move(text)}};
}

absl::StatusOr<std::vector<nlohmann::json>> ToOpenAiMessages(
    std::string_view canonical_message_json) {
  json m = json::parse(canonical_message_json, nullptr, false);
  if (m.is_discarded() || !m.is_object()) {
    return absl::InvalidArgumentError("canonical message is not a JSON object");
  }
  const std::string_view role = JsonStringView(m, "role");
  std::vector<json> out;

  if (role == "tool") {
    const json* content = JsonArrayPtr(m, "content");
    if (content == nullptr) {
      return absl::InvalidArgumentError("tool message has no content array");
    }
    for (const auto& entry : *content) {
      // json::value() THROWS type_error.306 on a non-object and
      // type_error.302 on a present-but-wrong-typed key. Same guard as
      // FlattenContent — this loop must not be the one place that omits it.
      if (!entry.is_object()) continue;
      const std::string_view id = JsonStringView(entry, "id");
      if (id.empty()) {
        const std::string_view name = JsonStringView(entry, "name", "?");
        return absl::InvalidArgumentError(absl::StrCat(
            "tool result for '", name,
            "' has no id; OpenAI requires tool_call_id on every tool message"));
      }
      std::string value;
      if (const json* response = JsonObjectPtr(entry, "response")) {
        if (const json* v = JsonField(*response, "value")) {
          value = v->is_string() ? v->get<std::string>() : v->dump();
        }
      }
      out.push_back({{"role", "tool"},
                     {"tool_call_id", std::string(id)},
                     {"content", std::move(value)}});
    }
    if (auto attached_user = BuildToolAttachedImagesMessage(m)) {
      out.push_back(std::move(*attached_user));
    }
    return out;
  }

  const std::string_view out_role =
      role.empty() ? std::string_view("user") : role;
  json msg = {{"role", std::string(out_role)}};
  if (const json* content = JsonField(m, "content")) {
    if (out_role == "user" && HasImageRef(*content)) {
      msg["content"] = UserContentWithImages(*content);
    } else {
      msg["content"] = FlattenContent(*content);
    }
  } else {
    msg["content"] = std::string{};
  }
  // Thinking-mode round-trip: DeepSeek v4 requires the previous turn's
  // reasoning_content to be passed back when that turn emitted tool_calls.
  if (const auto reasoning = JsonStringOpt(m, "reasoning_content")) {
    msg["reasoning_content"] = std::string(*reasoning);
  }
  if (const json* tool_calls = JsonArrayPtr(m, "tool_calls");
      tool_calls != nullptr && !tool_calls->empty()) {
    json calls = json::array();
    for (const auto& tc : *tool_calls) {
      json call = tc;
      // OpenAI requires an explicit type discriminator; LiteRT-LM omits it.
      if (!call.contains("type")) call["type"] = "function";
      calls.push_back(std::move(call));
    }
    msg["tool_calls"] = std::move(calls);
  }
  out.push_back(std::move(msg));
  return out;
}

void RepairToolCallPairing(std::vector<nlohmann::json>* messages) {
  if (messages == nullptr) return;
  // Placeholder for a call whose result never arrived. Shaped like every other
  // in-band tool failure the agent already feeds back (an {"error": ...}
  // object), so the model reads it as a failed call rather than as data.
  static constexpr char kNotExecuted[] =
      R"({"error":"tool call was not executed: the turn ended before the )"
      R"(result was produced"})";

  for (size_t i = 0; i < messages->size(); ++i) {
    const json& m = (*messages)[i];
    if (JsonStringView(m, "role") != "assistant") continue;
    const json* calls = JsonArrayPtr(m, "tool_calls");
    if (calls == nullptr || calls->empty()) continue;

    // The ids this assistant turn asked to have answered, in order.
    std::vector<std::string> want;
    for (const auto& c : *calls) {
      // An empty id cannot be paired with anything; ToOpenAiMessages already
      // refuses to build a tool result for one, so leave it alone here.
      if (const std::string_view id = JsonStringView(c, "id"); !id.empty()) {
        want.emplace_back(id);
      }
    }

    // The run of tool messages directly after it is the only place a result
    // may live — the provider stops looking at the first non-tool message.
    size_t end = i + 1;
    std::vector<std::string> answered;
    while (end < messages->size() &&
           JsonStringView((*messages)[end], "role") == "tool") {
      answered.emplace_back(JsonStringView((*messages)[end], "tool_call_id"));
      ++end;
    }

    std::vector<json> missing;
    for (const auto& id : want) {
      if (std::find(answered.begin(), answered.end(), id) == answered.end()) {
        missing.push_back({{"role", "tool"},
                           {"tool_call_id", id},
                           {"content", kNotExecuted}});
      }
    }
    if (!missing.empty()) {
      messages->insert(messages->begin() + end, missing.begin(),
                       missing.end());
    }
    // Skip the whole paired run; ++i then lands on the message after it.
    i = end + missing.size() - 1;
  }
}

void DropDanglingToolCalls(std::vector<nlohmann::json>* messages) {
  if (messages == nullptr) return;

  // The last assistant turn that asked for tool results.
  size_t last_calls = messages->size();
  for (size_t i = messages->size(); i > 0; --i) {
    const json& m = (*messages)[i - 1];
    if (JsonStringView(m, "role") != "assistant") continue;
    if (const json* calls = JsonArrayPtr(m, "tool_calls");
        calls != nullptr && !calls->empty()) {
      last_calls = i - 1;
      break;
    }
  }

  if (last_calls == messages->size()) {
    // No assistant tool call at all: a trailing tool message has no owner, and
    // no provider accepts one.
    size_t end = messages->size();
    while (end > 0 && JsonStringView((*messages)[end - 1], "role") == "tool") {
      --end;
    }
    if (end != messages->size()) {
      messages->erase(messages->begin() + static_cast<std::ptrdiff_t>(end),
                      messages->end());
    }
    return;
  }

  std::vector<std::string> wanted;
  if (const json* calls = JsonArrayPtr((*messages)[last_calls], "tool_calls")) {
    for (const auto& c : *calls) {
      if (const std::string_view id = JsonStringView(c, "id"); !id.empty()) {
        wanted.emplace_back(id);
      }
    }
  }

  // The run of tool messages directly after the call is the only place its
  // results may live — the provider stops looking at the first non-tool
  // message.
  size_t run_end = last_calls + 1;
  std::vector<std::string> answered;
  while (run_end < messages->size() &&
         JsonStringView((*messages)[run_end], "role") == "tool") {
    answered.emplace_back(JsonStringView((*messages)[run_end], "tool_call_id"));
    ++run_end;
  }

  const bool covered =
      !wanted.empty() &&
      std::all_of(wanted.begin(), wanted.end(),
                  [&](const std::string& id) {
                    return std::find(answered.begin(), answered.end(), id) !=
                           answered.end();
                  });
  if (!covered) {
    // The in-flight call is not settled: drop it and everything after it so
    // the exported history stays a valid prefix.
    messages->erase(messages->begin() + static_cast<std::ptrdiff_t>(last_calls),
                    messages->end());
    return;
  }

  // The call is settled. A tool result in the same run that answers no call of
  // this turn is still invalid, so drop it. Orphans before this point are
  // rejected by the export validation instead of being silently repaired.
  for (size_t i = run_end; i > last_calls + 1; --i) {
    const std::string_view id =
        JsonStringView((*messages)[i - 1], "tool_call_id");
    if (std::find(wanted.begin(), wanted.end(), id) == wanted.end()) {
      messages->erase(messages->begin() + static_cast<std::ptrdiff_t>(i - 1));
    }
  }
}

absl::Status ValidateForkableHistory(const std::vector<nlohmann::json>& messages) {
  std::unordered_set<std::string> open_calls;
  bool first = true;
  for (const auto& m : messages) {
    if (!m.is_object()) {
      return absl::InvalidArgumentError("history message is not an object");
    }
    const std::string_view role = JsonStringView(m, "role");
    if (first && role == "tool") {
      return absl::InvalidArgumentError("history starts with a tool result");
    }
    if (role == "assistant") {
      // A new assistant turn may only start after every earlier call was
      // answered; providers reject anything else.
      if (!open_calls.empty()) {
        return absl::InvalidArgumentError("history has an unanswered tool call");
      }
      if (const json* calls = JsonArrayPtr(m, "tool_calls")) {
        for (const auto& c : *calls) {
          if (const std::string_view id = JsonStringView(c, "id");
              !id.empty()) {
            open_calls.emplace(id);
          }
        }
      }
    } else if (role == "tool") {
      const std::string id(JsonStringView(m, "tool_call_id"));
      if (open_calls.erase(id) == 0) {
        return absl::InvalidArgumentError(
            "history has a tool result with no matching call");
      }
    } else if (role == "user" && !open_calls.empty()) {
      return absl::InvalidArgumentError("history has an unanswered tool call");
    }
    first = false;
  }
  if (!open_calls.empty()) {
    return absl::InvalidArgumentError("history has an unanswered tool call");
  }
  return absl::OkStatus();
}

// DeepSeek strict-mode normalization — family-specialized tool passing.
// Per https://api-docs.deepseek.com/zh-cn/guides/tool_calls#strict-模式beta:
//   every object's properties must ALL be `required` and `additionalProperties
//   : false`; unsupported keywords (minLength/maxLength/minItems/maxItems)
//   must be dropped; objects with NO properties cannot be strict at all
//   (verified against /beta: "An object with no properties is not allowed" —
//   even inside anyOf, even with additionalProperties:false). The accepted
//   strategy for such tools is to LEAVE THEM NON-STRICT (schema verbatim):
//   the beta endpoint accepts a mixed array of strict + non-strict functions
//   (12 strict + 5 non-strict verified ACCEPTED).
//
// Family gate: OTHER model families must never be normalized like this —
json NormalizeStrictSchema(json func) {
  // Scope: full-recursive check whether ANY object node (at any depth, in any
  // dict/array value) has type==object but no properties dict. Strict-mode
  // beta rejects such nodes; tools carrying them fall back to non-strict.
  auto HasEmptyObject = [](const json& p) -> bool {
    std::function<bool(const json&)> scan = [&](const json& node) -> bool {
      if (node.is_array()) {
        for (const auto& v : node)
          if (scan(v)) return true;
        return false;
      }
      if (!node.is_object()) return false;
      if (JsonStringView(node, "type") == "object") {
        const json* props = JsonObjectPtr(node, "properties");
        if (props == nullptr || props->empty()) {
          return true;
        }
      }
      for (const auto& [k, v] : node.items()) {
        if (scan(v)) return true;
      }
      return false;
    };
    return scan(p);
  };

  // Top level: no parameterized properties at all (e.g. list_projects) —
  // nothing to mark required; stay non-strict.
  if (const json* params = JsonObjectPtr(func, "parameters")) {
    const json* props = JsonObjectPtr(*params, "properties");
    if (props == nullptr || props->empty()) return func;
    // Nested empty object anywhere → this whole function cannot be strict.
    if (HasEmptyObject(*params)) return func;
  }
  func["strict"] = true;
  if (auto params_it = func.find("parameters");
      params_it != func.end() && params_it->is_object()) {
    std::function<void(json&)> recurse = [&](json& p) -> void {
      if (!p.is_object()) return;
      if (auto props_it = p.find("properties");
          props_it != p.end() && props_it->is_object()) {
        std::vector<std::string> req;
        for (auto& [key, val] : props_it->items()) {
          req.push_back(key);
          // Delete DeepSeek-unsupported validation keywords from every
          // property node (strict schema validation rejects them).
          if (val.is_object()) {
            for (const char* k : {"minLength", "maxLength", "minItems",
                                  "maxItems"}) {
              val.erase(k);
            }
            if (JsonStringView(val, "type") == "object") recurse(val);
            if (auto items_it = val.find("items");
                items_it != val.end() && items_it->is_object()) {
              recurse(*items_it);
            }
          }
        }
        p["required"] = req;
      }
      p["additionalProperties"] = false;
    };
    recurse(*params_it);
  }
  return func;
}

std::string BuildRequestBody(std::string_view model,
                              const ChatConversationOptions& opts,
                              const std::vector<nlohmann::json>& messages,
                              bool stream, bool strict_tools,
                              bool allow_tools,
                              std::string_view prompt_cache_key) {
  json body;
  body["model"] = std::string(model);
  body["messages"] = messages;
  body["stream"] = stream;
  // Billing needs each call's token usage. A non-streaming response always
  // carries it; a stream only does when asked via include_usage.
  if (stream) body["stream_options"] = {{"include_usage", true}};
  if (opts.max_output_tokens > 0) body["max_tokens"] = opts.max_output_tokens;
  if (!prompt_cache_key.empty()) {
    body["prompt_cache_key"] = std::string(prompt_cache_key);
  }

  if (allow_tools) {
    json tools = json::parse(opts.tools_json, nullptr, false);
    if (!tools.is_discarded() && tools.is_array() && !tools.empty()) {
      if (strict_tools) {
        for (auto& t : tools) {
          if (!t.is_object()) continue;
          if (auto fn_it = t.find("function");
              fn_it != t.end() && fn_it->is_object()) {
            *fn_it = NormalizeStrictSchema(*fn_it);
          }
        }
      }
      body["tools"] = std::move(tools);
    }
  }
  return DumpJsonLenient(body);
}

absl::StatusOr<std::string> ResponseToCanonical(
    std::string_view body, UsageProvider provider) {
  json resp = json::parse(body, nullptr, false);
  if (resp.is_discarded()) {
    return absl::InternalError("OpenAI response is not valid JSON");
  }
  const json* choices = JsonArrayPtr(resp, "choices");
  if (choices == nullptr || choices->empty()) {
    return absl::InternalError("OpenAI response has no choices");
  }
  // A provider can return anything. Indexing a non-object with a string key
  // throws type_error.305, so every hop is type-checked before it is taken.
  // A choice without a message object is an error, not an empty answer —
  // fabricating "" here would hand the agent a silent blank turn.
  const json* msg = JsonObjectPtr((*choices)[0], "message");
  if (msg == nullptr) {
    return absl::InternalError(
        "OpenAI response choice has no message object");
  }

  json out = {{"role", "assistant"}};
  // The model the provider says it served, as StreamAccumulator records it.
  if (auto model = JsonStringOpt(resp, "model")) {
    out["model"] = std::string(*model);
  }
  const std::string_view text = JsonStringView(*msg, "content");
  out["content"] = json::array({{{"type", "text"}, {"text", std::string(text)}}});
  // Non-streaming path: preserve thinking-mode reasoning_content too.
  if (auto reasoning = JsonStringOpt(*msg, "reasoning_content")) {
    out["reasoning_content"] = std::string(*reasoning);
  }

  if (const json* tool_calls = JsonArrayPtr(*msg, "tool_calls");
      tool_calls != nullptr && !tool_calls->empty()) {
    out["tool_calls"] = *tool_calls;
  }
  // Same canonical usage shape as StreamAccumulator, for billing.
  if (const json* usage = JsonObjectPtr(resp, "usage")) {
    const TokenUsage parsed = ParseTokenUsage(*usage, provider);
    if (!parsed.empty()) {
      json u = {{"input_tokens", parsed.input_tokens},
                {"output_tokens", parsed.output_tokens}};
      if (parsed.cached_input_tokens > 0) {
        u["cached_input_tokens"] = parsed.cached_input_tokens;
      }
      out["usage"] = std::move(u);
    }
  }
  return out.dump();
}

std::vector<std::string> CollectImageRefKeys(const std::vector<json>& messages) {
  std::vector<std::string> keys;
  for (const auto& m : messages) {
    const json* content = JsonArrayPtr(m, "content");
    if (content == nullptr) continue;
    for (const auto& item : *content) {
      if (!IsImageRef(item)) continue;
      const std::string_view k = JsonStringView(item, "key");
      if (std::find(keys.begin(), keys.end(), k) == keys.end()) {
        keys.emplace_back(k);
      }
    }
  }
  return keys;
}

std::vector<json> SubstituteImageRefs(const std::vector<json>& messages,
                                      const std::map<std::string, std::string>& urls,
                                      std::vector<std::string>* missing) {
  std::vector<json> wire = messages;
  for (auto& m : wire) {
    if (!m.is_object()) continue;
    auto content_it = m.find("content");
    if (content_it == m.end() || !content_it->is_array()) continue;
    for (auto& item : *content_it) {
      if (!IsImageRef(item)) continue;
      const std::string k(JsonStringView(item, "key"));
      auto it = urls.find(k);
      if (it == urls.end()) {
        if (missing && std::find(missing->begin(), missing->end(), k) == missing->end()) {
          missing->push_back(k);
        }
        continue;
      }
      item = {{"type", "image_url"}, {"image_url", {{"url", it->second}}}};
    }
  }
  return wire;
}

void MarkImageRefsExpired(std::vector<json>* messages, const std::vector<std::string>& keys) {
  if (messages == nullptr) return;
  for (auto& m : *messages) {
    if (!m.is_object()) continue;
    auto content_it = m.find("content");
    if (content_it == m.end() || !content_it->is_array()) continue;
    for (auto& item : *content_it) {
      if (IsImageRef(item) &&
          std::find(keys.begin(), keys.end(), JsonStringView(item, "key")) != keys.end()) {
        item = {{"type", "text"}, {"text", "[图片已失效]"}};
      }
    }
  }
}

}  // namespace agentflow::openai
