// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/nodes/agent_node.cc
#include "agentflow/nodes/agent_node.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include <asio/as_tuple.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/experimental/channel.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#include "agentflow/core/errors.h"
#include "agentflow/core/json_text.h"
#include "agentflow/inference/canonical_message.h"
#include "agentflow/inference/chat_backend.h"

namespace agentflow {
namespace {

using json = nlohmann::json;

bool HasToolNamed(const std::vector<std::shared_ptr<Tool>>& tools,
                  std::string_view name) {
  for (const auto& tool : tools) {
    if (tool && tool->Schema().name == name) return true;
  }
  return false;
}

void AppendToolSchema(json* arr, const std::shared_ptr<Tool>& tool) {
  if (!tool) return;
  const auto& schema = tool->Schema();
  json entry = {
      {"type", "function"},
      {"function",
       {{"name", schema.name},
        {"description", schema.description},
        {"parameters", json::parse(schema.params_json_schema)}}}};
  arr->push_back(std::move(entry));
}

std::string BuildUserTextMessageJson(std::string_view text) {
  json msg = {
      {"role", "user"},
      {"content", json::array({{{"type", "text"}, {"text", std::string(text)}}})},
  };
  return DumpJsonLenient(msg);
}

bool IsSuccessfulUpdateStepsResult(std::string_view result_json) {
  const json parsed = json::parse(result_json, nullptr, false);
  return !parsed.is_discarded() && JsonBool(parsed, "ok", false);
}

std::vector<detail::NormalizedToolCall> ParseToolCalls(
    const json& tool_calls) {
  std::vector<detail::NormalizedToolCall> calls;
  calls.reserve(tool_calls.size());
  for (const auto& tc : tool_calls) {
    if (!tc.is_object()) continue;
    detail::NormalizedToolCall c;
    const json* fn = JsonObjectPtr(tc, "function");
    if (const auto n = JsonStringOpt(tc, "name")) {
      c.name.assign(*n);
    } else if (fn != nullptr) {
      if (const auto fn_name = JsonStringOpt(*fn, "name")) {
        c.name.assign(*fn_name);
      }
    }
    c.call_id.assign(JsonStringView(tc, "id"));
    if (const json* a = JsonField(tc, "arguments")) {
      c.args = a->is_string() ? a->get<std::string>() : a->dump();
    } else if (fn != nullptr) {
      if (const json* fn_args = JsonField(*fn, "arguments")) {
        c.args = fn_args->is_string() ? fn_args->get<std::string>()
                                      : fn_args->dump();
      }
    }
    calls.push_back(std::move(c));
  }
  return calls;
}

}  // namespace

AgentNode::AgentNode(AgentNodeConfig cfg)
    : cfg_(std::move(cfg)),
      id_("agent") {}

std::string AgentNode::BuildSystemMessageJson() const {
  if (cfg_.system_prompt.empty()) return {};
  // LiteRT-LM wraps this into {role:system, content:<this>}. The Gemma
  // jinja template iterates content as a sequence of {type,text} items, so
  // pass an array — a single object falls through both string and sequence
  // branches and gets silently dropped.
  json sys = json::array({{{"type", "text"}, {"text", cfg_.system_prompt}}});
  return sys.dump();
}

std::string AgentNode::BuildToolsJson(
    const std::shared_ptr<Tool>& step_tool) const {
  if (!cfg_.tool_registry && !cfg_.tool_view && cfg_.extra_tools.empty() &&
      !step_tool) {
    return "[]";
  }
  json arr;
  if (cfg_.tool_view) {
    arr = json::parse(cfg_.tool_view->ExportToolsJson());
  } else if (cfg_.tool_registry) {
    arr = json::parse(cfg_.tool_registry->ExportToolsJson(cfg_.tool_names));
  } else {
    arr = json::array();
  }
  for (const auto& tool : cfg_.extra_tools) {
    AppendToolSchema(&arr, tool);
  }
  if (step_tool) {
    AppendToolSchema(&arr, step_tool);
  }
  return arr.dump();
}

std::string AgentNode::BuildUserMessageJson(const State& state) const {
  return BuildUserTextMessageJson(ReadStringField(state, cfg_.input_field));
}

void AgentNode::WriteOutput(State& state, const std::string& text) const {
  WriteStringField(state, cfg_.output_field, text);
}

asio::awaitable<std::string> AgentNode::ExecuteToolRound(
    const std::vector<detail::NormalizedToolCall>& calls,
    const std::shared_ptr<Tool>& step_tool,
    const std::shared_ptr<workflow::StepTracker>& tracker,
    const CancelToken& cancel, EventEmitter& emit) {
  // Concurrent dispatch: one channel per call — the same ResultChannel pattern
  // TeamNode::RunParallelGather uses. A closed channel means the coroutine
  // caught a non-std exception; yield an error placeholder so the result array
  // stays 1:1 with the calls.
  using ResultChannel =
      asio::experimental::channel<void(asio::error_code, std::string)>;
  auto exec = co_await asio::this_coro::executor;
  std::vector<std::shared_ptr<ResultChannel>> channels;
  channels.reserve(calls.size());
  for (const auto& c : calls) {
    auto ch = std::make_shared<ResultChannel>(exec, 1);
    channels.push_back(ch);
    asio::co_spawn(
        exec,
        [this, &cancel, &emit, ch, c, step_tool]() -> asio::awaitable<void> {
          try {
            std::string result = co_await DispatchTool(
                c.name, c.args, c.call_id, step_tool, cancel, emit);
            asio::error_code ec;
            ch->try_send(ec, std::move(result));
          } catch (...) {
            ch->close();
          }
        },
        asio::detached);
  }

  // Collect in ORIGINAL call order — completion order must not leak into the
  // tool-role message (OpenAI semantics: slots echo tool_call_id).
  json tool_content = json::array();
  bool updated_steps_this_round = false;
  for (std::size_t i = 0; i < calls.size(); ++i) {
    auto [ec, result] = co_await channels[i]->async_receive(
        asio::as_tuple(asio::use_awaitable));
    std::string value =
        ec ? std::string(R"({"error":"tool_execution_failed"})")
           : std::move(result);
    if (!ec && calls[i].name == workflow::kUpdateStepsToolName &&
        IsSuccessfulUpdateStepsResult(value)) {
      updated_steps_this_round = true;
    }
    // Per the Gemma jinja template each content item carries `name` +
    // `response` directly; `id` is additive and ignored on that path.
    json entry = {
        {"name", calls[i].name},
        {"response", {{"value", std::move(value)}}},
    };
    if (!calls[i].call_id.empty()) entry["id"] = calls[i].call_id;
    tool_content.push_back(std::move(entry));
  }

  if (tracker) {
    tracker->OnToolRoundCompleted(updated_steps_this_round);
    if (auto reminder = tracker->TakePendingReminder();
        reminder.has_value() && !tool_content.empty()) {
      auto& last_val =
          tool_content.back()["response"]["value"].get_ref<std::string&>();
      absl::StrAppend(&last_val, "\n\n", *reminder);
    }
  }

  json tool_message = {{"role", "tool"}, {"content", std::move(tool_content)}};
  co_return DumpJsonLenient(tool_message);
}

asio::awaitable<State> AgentNode::Run(
    State state, const CancelToken& cancel, EventEmitter& emit) {
  if (!cfg_.backend || !cfg_.io_ctx) {
    throw AgentflowError("AgentNode: backend and io_ctx must be configured");
  }
  if (cancel.IsCancelled()) co_return std::move(state);

  std::shared_ptr<workflow::StepTracker> tracker;
  std::shared_ptr<Tool> step_tool;
  if (cfg_.step_tracker.has_value() && cfg_.step_tracker->enabled) {
    tracker = std::make_shared<workflow::StepTracker>(*cfg_.step_tracker);
    if (!HasToolNamed(cfg_.extra_tools, workflow::kUpdateStepsToolName)) {
      step_tool = workflow::MakeUpdateStepsTool(tracker);
    }
  }

  // One conversation per Run. The backend owns history across turns.
  ChatConversationOptions opts;
  opts.system_message_json = BuildSystemMessageJson();
  opts.tools_json = BuildToolsJson(step_tool);
  opts.max_output_tokens = cfg_.max_output_tokens;
  opts.constrained_tool_calls = cfg_.constrained_tool_calls;

  auto conv = cfg_.backend->CreateConversation(std::move(opts));
  if (!conv) {
    throw AgentflowError(
        "AgentNode: failed to create conversation on backend " +
        std::string(cfg_.backend->Describe()));
  }
  // Runtime-only wiring: the conversation lives for this Run, and a fork
  // delegation during this run exports from it.
  if (cfg_.history) cfg_.history->conversation = conv;

  // Cooperative cancellation: break the in-flight request so a streaming turn
  // stops mid-decode, not only at the next turn boundary. Safe from any thread.
  cancel.OnCancel([conv]() { conv->Cancel(); });

  std::string message_json = BuildUserMessageJson(state);
  std::string final_answer;

  for (int iter = 0; iter < cfg_.max_iter; ++iter) {
    if (cancel.IsCancelled()) break;

    TokenSink sink;
    if (cfg_.stream_tokens) {
      sink = [this, &emit](std::string_view delta) -> asio::awaitable<void> {
        emit.EmitToken(Id(), delta);
        if (cfg_.token_channel) {
          auto [ec] = co_await cfg_.token_channel->async_send(
              asio::error_code{}, std::string(delta),
              asio::as_tuple(asio::use_awaitable));
          (void)ec;
        }
        co_return;
      };
    }

    auto resp_or = co_await conv->SendAsync(message_json, sink, cancel);
    if (!resp_or.ok()) {
      if (absl::IsCancelled(resp_or.status())) break;
      throw AgentflowError("AgentNode: backend send failed: " +
                           std::string(resp_or.status().message()));
    }
    std::string resp_str = *resp_or;

    json resp;
    try {
      resp = json::parse(resp_str);
    } catch (const json::exception&) {
      final_answer = resp_str;  // fall back to raw text
      break;
    }

    if (const json* tool_calls = JsonArrayPtr(resp, "tool_calls");
        tool_calls != nullptr && !tool_calls->empty()) {
      const auto calls = ParseToolCalls(*tool_calls);
      message_json = co_await ExecuteToolRound(calls, step_tool, tracker,
                                               cancel, emit);
      continue;
    }

    // No tool calls — extract the assistant text and evaluate the stop guard.
    final_answer = ExtractAssistantText(resp_str);
    if (final_answer.empty()) final_answer = resp_str;
    if (tracker) {
      workflow::StopGuardContext stop_ctx;
      stop_ctx.cancelled = cancel.IsCancelled();
      stop_ctx.hit_limit = (iter + 1 >= cfg_.max_iter);
      const auto decision = tracker->EvaluateStopGuard(stop_ctx);
      if (!decision.allow_stop) {
        message_json = BuildUserTextMessageJson(decision.continuation_prompt);
        final_answer.clear();
        continue;
      }
    }
    break;
  }

  if (final_answer.empty() && !cancel.IsCancelled()) {
    WriteOutput(state, "Agent reached maximum iterations without a final answer.");
  } else {
    WriteOutput(state, final_answer);
  }

  co_return std::move(state);
}

asio::awaitable<std::string> AgentNode::DispatchTool(
    const std::string& name, const std::string& args,
    const std::string& call_id, const std::shared_ptr<Tool>& step_tool,
    const CancelToken& cancel, EventEmitter& emit) {
  // Extras take precedence over built-in step tool and registry on collisions.
  std::shared_ptr<Tool> direct_tool;
  for (const auto& tool : cfg_.extra_tools) {
    if (tool && tool->Schema().name == name) {
      direct_tool = tool;
      break;
    }
  }
  if (!direct_tool && step_tool && step_tool->Schema().name == name) {
    direct_tool = step_tool;
  }
  if (!direct_tool && !cfg_.tool_registry && !cfg_.tool_view) {
    co_return std::string{};
  }

  emit.EmitToolCall(Id(), name, args, call_id);
  std::string result;
  try {
    if (direct_tool) {
      result = co_await direct_tool->Invoke(args, call_id, cancel);
    } else if (cfg_.tool_view) {
      result = co_await cfg_.tool_view->Invoke(name, args, call_id, cancel);
    } else {
      result = co_await cfg_.tool_registry->Invoke(name, args, call_id, cancel);
    }
  } catch (const std::exception& e) {
    result = std::string("Tool error: ") + e.what();
  }
  emit.EmitToolReturn(Id(), name, result, call_id);
  co_return result;
}

}  // namespace agentflow
