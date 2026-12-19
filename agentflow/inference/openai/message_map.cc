// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/inference/openai/message_map.cc
#include "agentflow/inference/openai/message_map.h"

#include <algorithm>
#include <functional>
#include <unordered_set>

#include "absl/status/status.h"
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
    if (!item.is_object()) continue;
    if (!item.contains("type") || !item["type"].is_string() ||
        item["type"].get<std::string>() != "text") {
      continue;
    }
    if (item.contains("text") && item["text"].is_string()) {
      out.append(item["text"].get<std::string>());
    }
  }
  return out;
}

bool IsImageRef(const json& item) {
  return item.is_object() && item.contains("type") && item["type"].is_string() &&
         item["type"].get<std::string>() == "image_ref" && item.contains("key") &&
         item["key"].is_string() && !item["key"].get<std::string>().empty();
}

bool HasImageRef(const json& content) {
  if (!content.is_array()) return false;
  return std::any_of(content.begin(), content.end(), IsImageRef);
}

// text + image_ref 保序输出；其它类型丢弃（与 FlattenContent 同样的防御）。
json UserContentWithImages(const json& content) {
  json out = json::array();
  for (const auto& item : content) {
    if (IsImageRef(item)) {
      out.push_back({{"type", "image_ref"}, {"key", item["key"]}});
    } else if (item.is_object() && item.contains("type") && item["type"].is_string() &&
               item["type"].get<std::string>() == "text" && item.contains("text") &&
               item["text"].is_string()) {
      out.push_back({{"type", "text"}, {"text", item["text"]}});
    }
  }
  return out;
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
  std::string role;
  if (m.contains("role") && m["role"].is_string()) {
    role = m["role"].get<std::string>();
  }
  std::vector<json> out;

  if (role == "tool") {
    if (!m.contains("content") || !m["content"].is_array()) {
      return absl::InvalidArgumentError("tool message has no content array");
    }
    for (const auto& entry : m["content"]) {
      // json::value() THROWS type_error.306 on a non-object and
      // type_error.302 on a present-but-wrong-typed key. Same guard as
      // FlattenContent — this loop must not be the one place that omits it.
      if (!entry.is_object()) continue;
      std::string id;
      if (entry.contains("id") && entry["id"].is_string()) {
        id = entry["id"].get<std::string>();
      }
      if (id.empty()) {
        std::string name = "?";
        if (entry.contains("name") && entry["name"].is_string()) {
          name = entry["name"].get<std::string>();
        }
        return absl::InvalidArgumentError(absl::StrCat(
            "tool result for '", name,
            "' has no id; OpenAI requires tool_call_id on every tool message"));
      }
      std::string value;
      if (entry.contains("response") && entry["response"].contains("value")) {
        const auto& v = entry["response"]["value"];
        value = v.is_string() ? v.get<std::string>() : v.dump();
      }
      out.push_back({{"role", "tool"},
                     {"tool_call_id", id},
                     {"content", std::move(value)}});
    }
    return out;
  }

  json msg = {{"role", role.empty() ? "user" : role}};
  if (msg["role"] == "user" && m.contains("content") && HasImageRef(m["content"])) {
    msg["content"] = UserContentWithImages(m["content"]);
  } else {
    msg["content"] = m.contains("content") ? FlattenContent(m["content"])
                                            : std::string{};
  }
  // Thinking-mode round-trip: DeepSeek v4 requires the previous turn's
  // reasoning_content to be passed back when that turn emitted tool_calls.
  if (m.contains("reasoning_content") && m["reasoning_content"].is_string()) {
    msg["reasoning_content"] = m["reasoning_content"].get<std::string>();
  }
  if (m.contains("tool_calls") && m["tool_calls"].is_array() &&
      !m["tool_calls"].empty()) {
    json calls = json::array();
    for (const auto& tc : m["tool_calls"]) {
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
    if (!m.is_object() || m.value("role", "") != "assistant") continue;
    auto calls = m.find("tool_calls");
    if (calls == m.end() || !calls->is_array() || calls->empty()) continue;

    // The ids this assistant turn asked to have answered, in order.
    std::vector<std::string> want;
    for (const auto& c : *calls) {
      if (c.is_object() && c.contains("id") && c["id"].is_string()) {
        const auto& id = c["id"].get_ref<const std::string&>();
        // An empty id cannot be paired with anything; ToOpenAiMessages already
        // refuses to build a tool result for one, so leave it alone here.
        if (!id.empty()) want.push_back(id);
      }
    }

    // The run of tool messages directly after it is the only place a result
    // may live — the provider stops looking at the first non-tool message.
    size_t end = i + 1;
    std::vector<std::string> answered;
    while (end < messages->size() && (*messages)[end].is_object() &&
           (*messages)[end].value("role", "") == "tool") {
      answered.push_back((*messages)[end].value("tool_call_id", ""));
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
  auto role_of = [](const json& m) -> std::string {
    return m.is_object() ? m.value("role", std::string()) : std::string();
  };

  // The last assistant turn that asked for tool results.
  size_t last_calls = messages->size();
  for (size_t i = messages->size(); i > 0; --i) {
    const json& m = (*messages)[i - 1];
    if (role_of(m) != "assistant") continue;
    auto calls = m.find("tool_calls");
    if (calls != m.end() && calls->is_array() && !calls->empty()) {
      last_calls = i - 1;
      break;
    }
  }

  if (last_calls == messages->size()) {
    // No assistant tool call at all: a trailing tool message has no owner, and
    // no provider accepts one.
    size_t end = messages->size();
    while (end > 0 && role_of((*messages)[end - 1]) == "tool") --end;
    if (end != messages->size()) {
      messages->erase(messages->begin() + static_cast<std::ptrdiff_t>(end),
                      messages->end());
    }
    return;
  }

  std::vector<std::string> wanted;
  for (const auto& c : (*messages)[last_calls]["tool_calls"]) {
    if (c.is_object() && c.contains("id") && c["id"].is_string()) {
      const auto& id = c["id"].get_ref<const std::string&>();
      if (!id.empty()) wanted.push_back(id);
    }
  }

  // The run of tool messages directly after the call is the only place its
  // results may live — the provider stops looking at the first non-tool
  // message.
  size_t run_end = last_calls + 1;
  std::vector<std::string> answered;
  while (run_end < messages->size() &&
         role_of((*messages)[run_end]) == "tool") {
    answered.push_back((*messages)[run_end].value("tool_call_id", ""));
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
    const std::string id = (*messages)[i - 1].value("tool_call_id", "");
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
    const std::string role = m.value("role", std::string());
    if (first && role == "tool") {
      return absl::InvalidArgumentError("history starts with a tool result");
    }
    if (role == "assistant") {
      // A new assistant turn may only start after every earlier call was
      // answered; providers reject anything else.
      if (!open_calls.empty()) {
        return absl::InvalidArgumentError("history has an unanswered tool call");
      }
      if (m.contains("tool_calls") && m["tool_calls"].is_array()) {
        for (const auto& c : m["tool_calls"]) {
          if (!c.is_object() || !c.contains("id") || !c["id"].is_string()) {
            continue;
          }
          const auto& id = c["id"].get_ref<const std::string&>();
          if (!id.empty()) open_calls.insert(id);
        }
      }
    } else if (role == "tool") {
      const std::string id = m.value("tool_call_id", std::string());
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
      if (node.value("type", "") == "object") {
        const auto& props = node.find("properties");
        if (props == node.end() || !props->is_object() ||
            props->empty()) {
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
  if (func.contains("parameters") && func["parameters"].is_object()) {
    const auto& params = func["parameters"];
    bool has_props = params.contains("properties") && params["properties"].is_object() &&
                     !params["properties"].empty();
    if (!has_props) return func;
    // Nested empty object anywhere → this whole function cannot be strict.
    if (HasEmptyObject(params)) return func;
  }
  func["strict"] = true;
  if (func.contains("parameters") && func["parameters"].is_object()) {
    std::function<void(json&)> recurse = [&](json& p) -> void {
      if (!p.is_object()) return;
      if (p.contains("properties") && p["properties"].is_object()) {
        std::vector<std::string> req;
        for (auto& [key, val] : p["properties"].items()) {
          req.push_back(key);
          // Delete DeepSeek-unsupported validation keywords from every
          // property node (strict schema validation rejects them).
          if (val.is_object()) {
            for (const char* k : {"minLength", "maxLength", "minItems",
                                  "maxItems"}) {
              val.erase(k);
            }
            if (val.value("type", "") == "object") recurse(val);
            if (val.contains("items") && val["items"].is_object()) {
              recurse(val["items"]);
            }
          }
        }
        p["required"] = req;
      }
      p["additionalProperties"] = false;
    };
    recurse(func["parameters"]);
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
          if (t.is_object() && t.contains("function") &&
              t["function"].is_object()) {
            t["function"] = NormalizeStrictSchema(t["function"]);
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
  if (!resp.contains("choices") || !resp["choices"].is_array() ||
      resp["choices"].empty()) {
    return absl::InternalError("OpenAI response has no choices");
  }
  // A provider can return anything. Indexing a non-object with a string key
  // throws type_error.305, so every hop is type-checked before it is taken.
  // A choice without a message object is an error, not an empty answer —
  // fabricating "" here would hand the agent a silent blank turn.
  const json& choice = resp["choices"][0];
  if (!choice.is_object() || !choice.contains("message") ||
      !choice["message"].is_object()) {
    return absl::InternalError(
        "OpenAI response choice has no message object");
  }
  const json& msg = choice["message"];

  json out = {{"role", "assistant"}};
  // The model the provider says it served, as StreamAccumulator records it.
  if (resp.contains("model") && resp["model"].is_string()) out["model"] = resp["model"];
  std::string text;
  if (msg.contains("content") && msg["content"].is_string()) {
    text = msg["content"].get<std::string>();
  }
  out["content"] = json::array({{{"type", "text"}, {"text", text}}});
  // Non-streaming path: preserve thinking-mode reasoning_content too.
  if (msg.contains("reasoning_content") &&
      msg["reasoning_content"].is_string()) {
    out["reasoning_content"] = msg["reasoning_content"].get<std::string>();
  }

  if (msg.contains("tool_calls") && msg["tool_calls"].is_array() &&
      !msg["tool_calls"].empty()) {
    out["tool_calls"] = msg["tool_calls"];
  }
  // Same canonical usage shape as StreamAccumulator, for billing.
  if (resp.contains("usage") && resp["usage"].is_object()) {
    const TokenUsage parsed = ParseTokenUsage(resp["usage"], provider);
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
    if (!m.is_object() || !m.contains("content") || !m["content"].is_array()) continue;
    for (const auto& item : m["content"]) {
      if (!IsImageRef(item)) continue;
      std::string k = item["key"].get<std::string>();
      if (std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(std::move(k));
    }
  }
  return keys;
}

std::vector<json> SubstituteImageRefs(const std::vector<json>& messages,
                                      const std::map<std::string, std::string>& urls,
                                      std::vector<std::string>* missing) {
  std::vector<json> wire = messages;
  for (auto& m : wire) {
    if (!m.is_object() || !m.contains("content") || !m["content"].is_array()) continue;
    for (auto& item : m["content"]) {
      if (!IsImageRef(item)) continue;
      const std::string k = item["key"].get<std::string>();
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
    if (!m.is_object() || !m.contains("content") || !m["content"].is_array()) continue;
    for (auto& item : m["content"]) {
      if (IsImageRef(item) &&
          std::find(keys.begin(), keys.end(), item["key"].get<std::string>()) != keys.end()) {
        item = {{"type", "text"}, {"text", "[图片已失效]"}};
      }
    }
  }
}

}  // namespace agentflow::openai
