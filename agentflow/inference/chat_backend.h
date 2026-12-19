// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/inference/chat_backend.h
#ifndef AGENTFLOW_INFERENCE_CHAT_BACKEND_H_
#define AGENTFLOW_INFERENCE_CHAT_BACKEND_H_

#include <functional>
#include <map>
#include <vector>
#include <memory>
#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/awaitable.hpp>

#include "agentflow/core/cancel.h"
#include "agentflow/inference/model_name.h"
#include "agentflow/observability/trace_context.h"

namespace agentflow {

// One text delta from the model.
//
// Returns an awaitable and is ALWAYS co_awaited by its caller, so a consumer
// that is not keeping up applies back-pressure to the decode loop instead of
// having its tokens dropped. An empty (falsy) sink means "nobody wants
// deltas" — check it before calling.
using TokenSink =
    std::function<asio::awaitable<void>(std::string_view delta)>;

// 把历史里的 image_ref key 解析成可取回的 URL。每次真正发请求前调用一次
// （含工具循环的每一轮），返回 key→url；解析不到的 key 不放进结果即可。
using ImageRefResolver = std::function<asio::awaitable<
    absl::StatusOr<std::map<std::string, std::string>>>(std::vector<std::string> keys)>;

struct ChatConversationOptions {
  // A bare content ARRAY, not a {role,content} object:
  //   [{"type":"text","text":"You are ..."}]
  // LiteRT-LM wraps it into {role:system, content:<this>} itself; see
  // AgentNode::BuildSystemMessageJson. Empty means no system message.
  std::string system_message_json;

  // OpenAI tools shape, which is what AgentNode::BuildToolsJson already
  // emits: [{"type":"function","function":{name,description,parameters}}].
  std::string tools_json = "[]";

  // LiteRT-only: initial history, canonical shape, fed to the on-device
  // engine's KV cache at conversation start. OpenAiConversation never reads
  // this field — a remote backend's IConversation OWNS its own `messages_`
  // array from scratch (see the class comment below) and starts empty; it
  // has no equivalent notion of pre-seeding history at construction time.
  std::string messages_json = "[]";

  int max_output_tokens = 1024;

  // LiteRT-only: attach an LLGuidance grammar derived from tools_json.
  // A remote backend cannot honour this; it emits a trace warning and runs
  // unconstrained rather than degrading silently (design spec §6).
  bool constrained_tool_calls = false;
  // Remote-only. Empty: any image_ref in history fails the send with
  // attachment_invalid (an image the model would silently never see is worse).
  ImageRefResolver image_ref_resolver;

  // Optional seed history (an OpenAI wire message array) imported before the
  // first SendAsync, used by fork delegation. Empty means none. A backend that
  // cannot fork its history ignores this; SubAgentRuntime rejects a fork onto
  // such a backend instead of silently falling back to a clean context.
  std::string initial_history_json;

  // Optional conversation-level trace context (e.g. session_id, user_id).
  // Per-turn SendOptions::trace_context overrides any overlapping fields.
  observability::RequestTraceContext trace_context;

  // Optional stable session key for Prompt Cache affinity (header /
  // prompt_cache_key). When empty, remote backends fall back to
  // trace_context.session_id if available. Never injected into prompt prefix.
  std::string prompt_cache_key;
};

// Single-turn request overrides applied ONLY to one SendAsync invocation.
// Conversation-level defaults (sticky model, tools_json, system_message_json)
// stay untouched for subsequent turns so cloud Prefix KV Cache remains stable.
struct SendOptions {
  // When non-empty, overrides the model for this single SendAsync request.
  std::string model_override;
  // When false, omits tool schemas for this single SendAsync request without
  // mutating the conversation's configured tools_json.
  bool allow_tools = true;
  // Per-turn request trace context propagated to outbound LLM HTTP headers
  // (X-Request-Id, traceparent, X-Turn-Id) and structured JSON telemetry logs.
  observability::RequestTraceContext trace_context;
};

// One multi-turn conversation. The implementation OWNS history: locally the
// engine does (so KV cache is reused across turns), remotely an internal
// messages array does. Callers never thread history between turns.
class IConversation {
 public:
  virtual ~IConversation() = default;

  // Call on the conversation's executor BETWEEN SendAsync requests. Updates
  // only this conversation; history, tools and backend defaults stay intact.
  virtual absl::Status SetModel(std::string_view /*model_name*/) {
    return absl::UnimplementedError("runtime model switching unsupported");
  }

  // Sends one message JSON and awaits the full canonical assistant JSON:
  //   {"role":"assistant",
  //    "content":[{"type":"text","text":"..."}],
  //    "tool_calls":[{"id":"...","function":{"name":"...",
  //                                          "arguments":"{...}"}}]}
  // When `on_token` is set, each text delta is delivered as it arrives.
  // The return value is always canonical, whatever the backend.
  virtual asio::awaitable<absl::StatusOr<std::string>> SendAsync(
      std::string message_json, const TokenSink& on_token,
      const CancelToken& cancel) = 0;

  // Sends one message JSON with per-turn `SendOptions` overrides. Backends that
  // do not support per-turn overrides still accept default options seamlessly
  // and reject unsupported non-default overrides explicitly instead of dropping
  // them silently.
  virtual asio::awaitable<absl::StatusOr<std::string>> SendAsync(
      std::string message_json, const TokenSink& on_token,
      const CancelToken& cancel, SendOptions send_opts) {
    if (!send_opts.model_override.empty()) {
      if (auto s = ValidateModelName(send_opts.model_override); !s.ok()) {
        co_return s;
      }
      co_return absl::UnimplementedError(
          "single-turn model override unsupported");
    }
    if (!send_opts.allow_tools) {
      co_return absl::UnimplementedError(
          "single-turn tool suppression unsupported");
    }
    co_return co_await SendAsync(std::move(message_json), on_token, cancel);
  }

  // Records a completed canonical tool-result message without inference. Call
  // between SendAsync requests when the tool loop ends before another send.
  // Backends without mutable message history retain their existing behavior.
  virtual absl::Status AppendToolResults(std::string_view /*message_json*/) {
    return absl::UnimplementedError("tool-result append unsupported");
  }

  // Appends a synthetic paired assistant tool_call + tool result exchange
  // without running inference:
  //   {"role":"assistant", "content":null,
  //    "tool_calls":[{"id":call_id, "type":"function",
  //                   "function":{"name":tool_name, "arguments":args_json}}]}
  //   {"role":"tool", "tool_call_id":call_id, "content":result_json}
  // Keeps the static `system_prompt` byte-for-byte unchanged so cloud Prefix KV
  // Cache hits 100%. Call on the conversation's executor between sends.
  virtual bool SupportsSyntheticToolExchange() const { return false; }
  virtual absl::Status InjectSyntheticToolExchange(
      std::string_view /*call_id*/, std::string_view /*tool_name*/,
      std::string_view /*args_json*/, std::string_view /*result_json*/) {
    return absl::UnimplementedError(
        "synthetic tool exchange injection unsupported");
  }

  // Append one externally executed tool call and its result together, without
  // inference. Call on the conversation's executor between sends.
  virtual bool SupportsToolExchange() const { return false; }
  virtual absl::Status AppendToolExchange(std::string_view /*call_id*/,
                                          std::string_view /*name*/,
                                          std::string_view /*arguments_json*/,
                                          std::string_view /*result*/) {
    return absl::UnimplementedError("tool exchange append unsupported");
  }

  // Breaks the in-flight request. Safe to call from any thread.
  //
  // This method itself is NOT the only legal way to satisfy that contract:
  // an implementation MAY make it a deliberate no-op if it instead wires
  // cancellation through the same CancelToken that SendAsync/PostSse
  // already receive per call (register a hook via CancelToken::OnCancel on
  // the transport object, e.g. the live socket/connection). OpenAiConversation
  // does exactly that — see its Cancel() override and HttpsClient, which is
  // what actually breaks the in-flight request via the OnCancel hook it
  // registers on that same token. Whichever path an implementation picks,
  // SOME code must register on the token the caller passes to SendAsync, or
  // cancellation silently does nothing.
  virtual void Cancel() = 0;

  // Whether this backend can export a forkable message history and import it
  // into another conversation. Default false; LiteRT-LM keeps its history in
  // the engine and is not forkable in this phase.
  virtual bool SupportsHistoryFork() const { return false; }

  // Returns the settled message array as JSON. Implementations must exclude
  // their own system message and any dangling tool_calls batch.
  virtual absl::StatusOr<std::string> ExportHistory() const {
    return absl::UnimplementedError("history export unsupported");
  }

  // Imports a message array before the first SendAsync. The implementation
  // keeps its own system message and inserts the history after it.
  virtual absl::Status ImportHistory(std::string_view /*messages_json*/) {
    return absl::UnimplementedError("history import unsupported");
  }

  // Replaces the tools this conversation advertises. The next SendAsync (for
  // example the next round of the same turn's tool loop) requests the new
  // OpenAI tools array. A backend that cannot change tools mid-conversation
  // returns Unimplemented("tool update unsupported"), and a skill load that
  // needs new tools then fails instead of returning a body the model cannot
  // act on.
  virtual absl::Status UpdateTools(std::string_view /*tools_json*/) {
    return absl::UnimplementedError("tool update unsupported");
  }
};

// Reads a conversation's settled history for a fork delegation. Holds the
// conversation weakly: the provider is attached to a node's config for the
// whole run, while the conversation is created per Run.
//
// This lives next to IConversation rather than in the delegating layer: it is
// the only consumer of ExportHistory(), and both the node that owns the parent
// conversation and the delegate runtime that seeds a child depend on it.
class ConversationHistoryProvider {
 public:
  std::weak_ptr<IConversation> conversation;

  absl::StatusOr<std::string> Export() const {
    auto conv = conversation.lock();
    if (!conv) {
      return absl::FailedPreconditionError("parent conversation unavailable");
    }
    return conv->ExportHistory();
  }
};

class IChatBackend {
 public:
  virtual ~IChatBackend() = default;

  virtual std::shared_ptr<IConversation> CreateConversation(
      ChatConversationOptions opts) = 0;

  // For traces and error messages, e.g. "litert-lm" or
  // "openai:deepseek-chat". MUST NOT contain credentials.
  virtual std::string_view Describe() const = 0;
};

}  // namespace agentflow
#endif  // AGENTFLOW_INFERENCE_CHAT_BACKEND_H_
