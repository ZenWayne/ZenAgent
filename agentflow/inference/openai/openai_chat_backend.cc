// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/inference/openai/openai_chat_backend.cc
#include "agentflow/inference/openai/openai_chat_backend.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include <asio/as_tuple.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <nlohmann/json.hpp>

#include "agentflow/core/json_text.h"
#include "agentflow/inference/model_name.h"
#include "agentflow/inference/openai/context_compactor.h"
#include "agentflow/inference/openai/message_map.h"
#include "agentflow/inference/openai/stream_accumulator.h"
#include "agentflow/observability/json_log.h"
#include "agentflow/observability/trace_context.h"

namespace agentflow::openai {
namespace {

using json = nlohmann::json;

// Only transport-level and server-side failures are worth another attempt.
// A 4xx will fail identically every time.
bool IsRetryable(const absl::Status& s) {
  return s.code() == absl::StatusCode::kUnavailable ||
         s.code() == absl::StatusCode::kResourceExhausted;
}

std::string SanitizeUtf8(std::string_view text) {
  const std::string dumped = DumpJsonLenient(json(std::string(text)));
  const json parsed = json::parse(dumped, nullptr, false);
  return parsed.is_string() ? parsed.get<std::string>() : std::string{};
}

bool ContainsImageUrl(const std::vector<json>& messages) {
  for (const auto& message : messages) {
    auto content = message.find("content");
    if (content == message.end() || !content->is_array()) continue;
    for (const auto& part : *content) {
      if (part.is_object() && part.contains("type") && part["type"] == "image_url") {
        return true;
      }
    }
  }
  return false;
}

bool HasTrailingToolImageAttachment(const std::vector<json>& incoming) {
  if (incoming.size() < 2) return false;
  if (JsonStringView(incoming.front(), "role") != "tool") return false;
  if (JsonStringView(incoming.back(), "role") != "user") return false;
  const json* content = JsonArrayPtr(incoming.back(), "content");
  if (content == nullptr) return false;
  return std::any_of(content->begin(), content->end(), [](const json& part) {
    return JsonStringView(part, "type") == "image_ref" &&
           !JsonStringView(part, "key").empty();
  });
}

class OpenAiConversation : public IConversation {
 public:
  OpenAiConversation(OpenAiOptions opts, net::IHttpClient& http,
                      ChatConversationOptions conv_opts)
      : opts_(std::move(opts)),
        http_(http),
        conv_opts_(std::move(conv_opts)) {
    if (auto sys = SystemMessage(conv_opts_.system_message_json)) {
      messages_.push_back(*std::move(sys));
      has_system_ = true;
    }
  }

  asio::awaitable<absl::StatusOr<std::string>> SendAsync(
      std::string message_json, const TokenSink& on_token,
      const CancelToken& cancel) override {
    co_return co_await SendAsync(std::move(message_json), on_token, cancel,
                                 SendOptions{});
  }

  asio::awaitable<absl::StatusOr<std::string>> SendAsync(
      std::string message_json, const TokenSink& on_token,
      const CancelToken& cancel, SendOptions send_opts) override {
    if (!send_opts.model_override.empty()) {
      if (auto s = ValidateModelName(send_opts.model_override); !s.ok()) {
        co_return s;
      }
    }
    const std::string effective_model = send_opts.model_override.empty()
                                            ? opts_.model
                                            : send_opts.model_override;

    const auto effective_trace =
        conv_opts_.trace_context.MergedWith(send_opts.trace_context);
    const auto send_start = std::chrono::steady_clock::now();
    std::string last_model = effective_model;
    std::string last_route =
        !send_opts.model_override.empty() ? "override" : "default";

    // Reject an already-cancelled call before mutating conversation history or
    // triggering compaction/archiving side effects.
    if (cancel.IsCancelled()) {
      observability::LogWarn(
          "llm.failed", "LLM request cancelled before attempt",
          effective_trace,
          {{"model", last_model},
           {"model_route", last_route},
           {"duration_ms", observability::ElapsedMs(send_start)},
           {"retries", 0},
           {"status_code", "CANCELLED"}});
      co_return absl::CancelledError("cancelled");
    }

    // ImportHistory is only legal before the conversation has anything of its
    // own; once a turn starts, the messages array is this conversation's
    // history and seeding it would corrupt the exchange.
    sent_ = true;
    auto incoming = ToOpenAiMessages(message_json);
    if (!incoming.ok()) co_return incoming.status();
    auto previous = messages_;
    const bool incoming_has_images = !CollectImageRefKeys(*incoming).empty();
    const bool trailing_tool_attachment =
        HasTrailingToolImageAttachment(*incoming);
    for (auto& m : *incoming) messages_.push_back(std::move(m));
    // AFTER appending, never before: when `incoming` IS the tool results for
    // the previous turn's tool_calls, appending first is what lets the repair
    // see them as answered. Repairing first would insert placeholders ahead of
    // the real results and answer every call twice.
    RepairToolCallPairing(&messages_);

    if (CollectImageRefKeys(messages_).size() > 20) {
      if (trailing_tool_attachment && !messages_.empty() &&
          JsonStringView(messages_.back(), "role") == "user") {
        messages_.pop_back();
      } else if (incoming_has_images) {
        messages_ = std::move(previous);
      }
      co_return absl::InvalidArgumentError("too many images in session (max 20)");
    }

    const std::string affinity_key = !conv_opts_.prompt_cache_key.empty()
                                         ? conv_opts_.prompt_cache_key
                                         : effective_trace.session_id;

    net::HttpRequest req;
    req.url = absl::StrCat(opts_.base_url, "/chat/completions");
    req.headers = {{"Content-Type", "application/json"}};
    // api_key is optional: some OpenAI-compatible endpoints (e.g. a local
    // Ollama) require no credential at all. Sending "Authorization: Bearer "
    // with nothing after it is not the same as sending no header, so omit it
    // entirely rather than encode an empty credential.
    if (!opts_.api_key.empty()) {
      req.headers.push_back(
          {"Authorization", absl::StrCat("Bearer ", opts_.api_key)});
    }
    effective_trace.AppendHttpHeaders(req.headers);
    if (opts_.prompt_cache.send_affinity_header && !affinity_key.empty()) {
      const std::string_view header_name =
          opts_.prompt_cache.affinity_header_name.empty()
              ? std::string_view("x-session-affinity")
              : std::string_view(opts_.prompt_cache.affinity_header_name);
      observability::RequestTraceContext::AppendHeaderIfAbsent(
          req.headers, header_name, affinity_key);
    }
    req.trace_context = effective_trace;

    std::optional<double> last_ttft_ms;
    int last_attempt = 0;
    bool compaction_checked = false;

    absl::Status last = absl::UnknownError("no attempt made");
    for (int attempt = 0; attempt < opts_.max_retries; ++attempt) {
      last_attempt = attempt;
      if (cancel.IsCancelled()) {
        observability::LogWarn(
            "llm.failed", "LLM request cancelled before attempt",
            effective_trace,
            {{"model", last_model},
             {"model_route", last_route},
             {"duration_ms", observability::ElapsedMs(send_start)},
             {"retries", attempt},
             {"status_code", "CANCELLED"}});
        co_return absl::CancelledError("cancelled");
      }

      // image_ref 只存 key；每次发请求前现解析成 URL，只改发出去的副本。
      std::vector<json> wire_storage;
      std::map<std::string, std::string> resolved_urls;
      if (auto keys = CollectImageRefKeys(messages_); !keys.empty()) {
        absl::Status fail;
        std::vector<std::string> missing;
        if (!conv_opts_.image_ref_resolver) {
          missing = keys;
        } else {
          auto urls = co_await conv_opts_.image_ref_resolver(keys);
          if (!urls.ok()) {
            fail = urls.status();
          } else {
            resolved_urls = *std::move(urls);
            wire_storage = SubstituteImageRefs(messages_, resolved_urls, &missing);
          }
        }
        if (fail.ok() && !missing.empty()) {
          fail = absl::FailedPreconditionError(
              absl::StrCat("attachment_invalid: ", absl::StrJoin(missing, ",")));
        }
        if (!fail.ok()) {
          // No rejected turn may enter history, including a plain text turn
          // rejected because an older image expired or resolution failed.
          // Expire known-invalid refs only after restoring accepted history.
          // For a tool-result batch carrying a trailing synthetic image
          // attachment, drop only that trailing attachment so paired tool
          // messages remain intact.
          if (trailing_tool_attachment && !messages_.empty() &&
              JsonStringView(messages_.back(), "role") == "user") {
            messages_.pop_back();
          } else {
            messages_ = std::move(previous);
          }
          MarkImageRefsExpired(&messages_, missing);
          co_return fail;
        }
      }

      // Soft-threshold context compaction (e.g. 0.6 L_max): run once per send
      // AFTER cancellation and image_ref validation succeed, and always keep
      // at least the active turn (keep_recent_turns >= 1) verbatim.
      if (!compaction_checked &&
          opts_.context_compaction.max_context_tokens > 0) {
        compaction_checked = true;
        ContextCompactionConfig effective_compaction = opts_.context_compaction;
        effective_compaction.keep_recent_turns =
            std::max<std::size_t>(1, effective_compaction.keep_recent_turns);
        const std::optional<long long> observed =
            last_prompt_tokens_ > 0
                ? std::optional<long long>(last_prompt_tokens_)
                : std::nullopt;
        auto compacted = CompactContext(messages_, effective_compaction,
                                        opts_.history_archive_callback,
                                        opts_.summary_generator, observed);
        if (compacted.ok() && compacted->compacted) {
          messages_ = std::move(compacted->messages);
          last_prompt_tokens_ = 0;
          if (!resolved_urls.empty()) {
            wire_storage =
                SubstituteImageRefs(messages_, resolved_urls, nullptr);
          } else {
            wire_storage.clear();
          }
          json compact_fields = {
              {"estimated_tokens_before", compacted->estimated_tokens_before},
              {"estimated_tokens_after", compacted->estimated_tokens_after},
              {"compacted_messages", compacted->compacted_message_count},
              {"preserved_recent_turns", compacted->preserved_recent_turns},
              {"masked_tool_messages", compacted->masked_tool_messages},
              {"masked_tokens_saved", compacted->masked_tokens_saved},
              {"preserved_user_messages", compacted->preserved_user_messages},
              {"preserved_user_tokens", compacted->preserved_user_tokens},
              {"isolated_synthetic_turns", compacted->isolated_synthetic_turns},
          };
          if (!compacted->archive_ref.empty()) {
            compact_fields["archive_ref"] = compacted->archive_ref;
          }
          observability::LogInfo(
              "llm.context_compacted",
              "Compacted conversation context at soft threshold",
              effective_trace, compact_fields);
        }
      }

      if (wire_storage.empty()) wire_storage = messages_;
      const bool has_override = !send_opts.model_override.empty();
      const bool vision = !has_override && !opts_.vision_model.empty() &&
                          ContainsImageUrl(wire_storage);
      const ToolHistoryOrigin origin{
          vision ? opts_.vision_model_family : opts_.model_family,
          opts_.history_route.empty() ? opts_.base_url : opts_.history_route,
          has_override ? effective_model
                       : (vision ? opts_.vision_model : opts_.model)};
      const std::string_view model_route =
          vision ? "vision_fallback" : (has_override ? "override" : "default");
      last_model = origin.model;
      last_route = std::string(model_route);

      if (auto status = AdaptToolHistory(origin, wire_storage); !status.ok()) {
        co_return status;
      }
      const bool effective_strict_tools =
          opts_.strict_tools &&
          (!has_override || effective_model == opts_.model ||
           absl::StartsWith(effective_model, "deepseek"));
      const std::string_view body_cache_key =
          (opts_.prompt_cache.send_prompt_cache_key && !affinity_key.empty())
              ? std::string_view(affinity_key)
              : std::string_view{};
      req.body = BuildRequestBody(origin.model, conv_opts_, wire_storage,
                                  /*stream=*/true, effective_strict_tools,
                                  send_opts.allow_tools, body_cache_key);

      StreamAccumulator acc(opts_.provider, origin.family);
      bool emitted = false;
      const auto attempt_start = std::chrono::steady_clock::now();
      std::optional<double> ttft_ms;
      auto status = co_await http_.PostSse(
          req,
          [&](std::string_view frame) -> asio::awaitable<void> {
            if (!ttft_ms.has_value()) {
              ttft_ms = observability::ElapsedMs(attempt_start);
            }
            std::string delta = acc.Feed(frame);
            if (delta.empty()) co_return;
            emitted = true;
            // co_await, so a slow consumer back-pressures the socket read.
            if (on_token) co_await on_token(delta);
            co_return;
          },
          cancel);
      last_ttft_ms = ttft_ms;

      if (status.ok()) {
        if (acc.input_tokens() > 0) {
          last_prompt_tokens_ = acc.input_tokens();
        }
        json telemetry = {
            {"model", origin.model},
            {"model_route", model_route},
            {"duration_ms", observability::ElapsedMs(send_start)},
            {"prompt_tokens", acc.input_tokens()},
            {"cached_input_tokens", acc.cached_input_tokens()},
            {"completion_tokens", acc.output_tokens()},
            {"retries", attempt},
        };
        if (ttft_ms.has_value()) telemetry["ttft_ms"] = *ttft_ms;
        if (!acc.served_model().empty()) {
          telemetry["served_model"] = acc.served_model();
        }
        if (vision || has_override) {
          telemetry["configured_model"] = opts_.model;
        }
        if (!acc.finish_reason().empty()) {
          telemetry["finish_reason"] = acc.finish_reason();
        }
        observability::LogInfo("llm.complete", "LLM streaming completion succeeded",
                               effective_trace, telemetry);

        std::string canonical = acc.Canonical();
        // Record the assistant turn so the next Send resends full history —
        // HTTP is stateless, unlike the on-device engine.
        auto assistant = ToOpenAiMessages(canonical);
        if (assistant.ok()) {
          for (auto& m : *assistant) {
            acc.SaveToolHistory(origin, m);
            messages_.push_back(std::move(m));
          }
        }
        co_return canonical;
      }

      last = status;
      if (cancel.IsCancelled()) {
        json fail_fields = {
            {"model", origin.model},
            {"model_route", model_route},
            {"duration_ms", observability::ElapsedMs(send_start)},
            {"retries", attempt},
            {"partial_output", emitted},
            {"status_code", "CANCELLED"},
        };
        if (ttft_ms.has_value()) fail_fields["ttft_ms"] = *ttft_ms;
        observability::LogWarn("llm.failed", "LLM request cancelled",
                               effective_trace, fail_fields);
        co_return absl::CancelledError("cancelled");
      }

      // The UI-protecting rule (design spec §6): once the user has seen part
      // of an answer, retrying would duplicate it on screen. Report instead.
      if (emitted) {
        auto interrupted = absl::Status(
            status.code(),
            absl::StrCat("stream interrupted after partial output: ",
                          status.message()));
        json fail_fields = {
            {"model", origin.model},
            {"model_route", model_route},
            {"duration_ms", observability::ElapsedMs(send_start)},
            {"retries", attempt},
            {"partial_output", true},
            {"status_code", absl::StatusCodeToString(status.code())},
            {"error", observability::TruncateUtf8(interrupted.message(), 512)},
        };
        if (ttft_ms.has_value()) fail_fields["ttft_ms"] = *ttft_ms;
        observability::LogError("llm.failed",
                                "LLM stream interrupted after partial output",
                                effective_trace, fail_fields);
        co_return interrupted;
      }
      if (!IsRetryable(status)) {
        json fail_fields = {
            {"model", origin.model},
            {"model_route", model_route},
            {"duration_ms", observability::ElapsedMs(send_start)},
            {"retries", attempt},
            {"partial_output", false},
            {"status_code", absl::StatusCodeToString(status.code())},
            {"error", observability::TruncateUtf8(status.message(), 512)},
        };
        if (ttft_ms.has_value()) fail_fields["ttft_ms"] = *ttft_ms;
        observability::LogError("llm.failed",
                                "LLM request failed with non-retryable status",
                                effective_trace, fail_fields);
        co_return status;
      }
      if (attempt + 1 >= opts_.max_retries) break;

      const auto backoff = opts_.retry_base_delay * (1 << attempt);
      observability::LogWarn(
          "llm.retry", "Retrying LLM request after transient failure",
          effective_trace,
          {{"model", origin.model},
           {"model_route", model_route},
           {"attempt", attempt + 1},
           {"max_retries", opts_.max_retries},
           {"backoff_ms", backoff.count()},
           {"duration_ms", observability::ElapsedMs(attempt_start)},
           {"status_code", absl::StatusCodeToString(status.code())},
           {"error", observability::TruncateUtf8(status.message(), 512)}});

      // Exponential backoff: base, 2×base, 4×base…
      asio::steady_timer timer(co_await asio::this_coro::executor);
      timer.expires_after(backoff);
      auto [ec] = co_await timer.async_wait(
          asio::as_tuple(asio::use_awaitable));
      (void)ec;
    }

    json exhausted_fields = {
        {"model", last_model},
        {"model_route", last_route},
        {"duration_ms", observability::ElapsedMs(send_start)},
        {"retries", last_attempt},
        {"partial_output", false},
        {"status_code", absl::StatusCodeToString(last.code())},
        {"error", observability::TruncateUtf8(last.message(), 512)},
    };
    if (last_ttft_ms.has_value()) exhausted_fields["ttft_ms"] = *last_ttft_ms;
    observability::LogError("llm.failed", "LLM request exhausted retries",
                            effective_trace, exhausted_fields);
    co_return last;
  }

  absl::Status SetModel(std::string_view model_name) override {
    if (auto status = ValidateModelName(model_name); !status.ok()) return status;
    opts_.model = std::string(model_name);
    return absl::OkStatus();
  }

  absl::Status AppendToolResults(std::string_view message_json) override {
    auto incoming = ToOpenAiMessages(message_json);
    if (!incoming.ok()) return incoming.status();
    const bool has_trailing_attachment =
        HasTrailingToolImageAttachment(*incoming);
    const auto tool_end =
        has_trailing_attachment ? std::prev(incoming->end()) : incoming->end();
    if (incoming->empty() ||
        std::any_of(incoming->begin(), tool_end, [](const json& message) {
          return JsonStringView(message, "role") != "tool";
        })) {
      return absl::InvalidArgumentError("expected a nonempty tool-result message");
    }
    auto settled = messages_;
    settled.insert(settled.end(), incoming->begin(), incoming->end());
    if (auto status = ValidateForkableHistory(settled); !status.ok()) return status;
    messages_ = std::move(settled);
    return absl::OkStatus();
  }

  bool SupportsSyntheticToolExchange() const override { return true; }

  absl::Status InjectSyntheticToolExchange(
      std::string_view call_id, std::string_view tool_name,
      std::string_view args_json, std::string_view result_json) override {
    if (auto s = ValidatePrintableToken(call_id, "call_id"); !s.ok()) return s;
    if (auto s = ValidatePrintableToken(tool_name, "tool_name"); !s.ok()) {
      return s;
    }
    const json parsed_args = json::parse(args_json, nullptr, false);
    if (parsed_args.is_discarded() || !parsed_args.is_object()) {
      return absl::InvalidArgumentError(
          "args_json must be a valid JSON object string");
    }

    json call = {{"id", std::string(call_id)},
                 {"type", "function"},
                 {"function",
                  {{"name", std::string(tool_name)},
                   {"arguments", std::string(args_json)}}}};
    json reply = {{"role", "tool"},
                  {"tool_call_id", std::string(call_id)},
                  {"content", SanitizeUtf8(result_json)}};

    for (size_t i = 0; i < messages_.size(); ++i) {
      const auto& message = messages_[i];
      if (!message.is_object() || !message.contains("tool_calls") ||
          !message["tool_calls"].is_array()) {
        continue;
      }
      for (const auto& existing : message["tool_calls"]) {
        if (!existing.is_object() || !existing.contains("id") ||
            !existing["id"].is_string() ||
            existing["id"].get_ref<const std::string&>() != call_id) {
          continue;
        }
        if (existing == call) {
          for (size_t j = i + 1; j < messages_.size() &&
                                 messages_[j].is_object() &&
                                 messages_[j].contains("role") &&
                                 messages_[j]["role"].is_string() &&
                                 messages_[j]["role"].get_ref<const std::string&>() ==
                                     "tool";
               ++j) {
            if (messages_[j] == reply) return absl::OkStatus();
          }
        }
        return absl::AlreadyExistsError(
            absl::StrCat("tool call_id '", call_id,
                         "' already exists with a different call or result"));
      }
    }

    // Repair any unanswered dangling tool calls before appending so the history
    // remains a valid paired conversation prefix while preserving messages_[0]
    // (the static system prompt) byte-for-byte for Prefix KV Cache hits.
    auto history = messages_;
    RepairToolCallPairing(&history);
    history.push_back({{"role", "assistant"},
                       {"content", nullptr},
                       {"tool_calls", json::array({std::move(call)})}});
    history.push_back(std::move(reply));
    if (auto status = ValidateForkableHistory(history); !status.ok()) {
      return status;
    }
    messages_ = std::move(history);
    sent_ = true;
    return absl::OkStatus();
  }

  bool SupportsHistoryFork() const override { return true; }

  bool SupportsToolExchange() const override { return true; }

  absl::Status AppendToolExchange(std::string_view call_id, std::string_view name,
                                  std::string_view arguments_json,
                                  std::string_view result) override {
    if (call_id.empty() || name.empty() ||
        !json::parse(arguments_json, nullptr, false).is_object()) {
      return absl::InvalidArgumentError("invalid external tool call");
    }
    json call = {{"id", std::string(call_id)}, {"type", "function"},
                 {"function", {{"name", std::string(name)},
                               {"arguments", std::string(arguments_json)}}}};
    json reply = {{"role", "tool"}, {"tool_call_id", std::string(call_id)},
                  {"content", std::string(result)}};
    for (size_t i = 0; i < messages_.size(); ++i) {
      const auto& message = messages_[i];
      if (!message.contains("tool_calls") || !message["tool_calls"].is_array()) continue;
      for (const auto& existing : message["tool_calls"]) {
        if (!existing.is_object() || existing.value("id", "") != call_id) continue;
        if (existing == call && i + 1 < messages_.size() && messages_[i + 1] == reply)
          return absl::OkStatus();
        return absl::AlreadyExistsError("tool call id has a different result");
      }
    }
    auto history = messages_;
    DropDanglingToolCalls(&history);
    history.push_back({{"role", "assistant"}, {"content", nullptr},
                       {"tool_calls", json::array({std::move(call)})}});
    history.push_back(std::move(reply));
    if (auto status = ValidateForkableHistory(history); !status.ok()) return status;
    messages_ = std::move(history);
    sent_ = true;
    return absl::OkStatus();
  }

  absl::StatusOr<std::string> ExportHistory() const override {
    std::vector<json> out = messages_;
    // The child keeps its own system prompt; only the settled turns travel.
    if (has_system_ && !out.empty()) out.erase(out.begin());
    DropDanglingToolCalls(&out);
    if (auto status = ValidateForkableHistory(out); !status.ok()) {
      return status;
    }
    return DumpJsonLenient(json(out));
  }

  absl::Status ImportHistory(std::string_view messages_json) override {
    if (sent_) {
      return absl::FailedPreconditionError(
          "history must be imported before the first send");
    }
    auto parsed = json::parse(messages_json, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_array()) {
      return absl::InvalidArgumentError("history must be a message array");
    }
    std::vector<json> incoming;
    incoming.reserve(parsed.size());
    for (const auto& m : parsed) {
      if (!m.is_object() || !m.contains("role") || !m["role"].is_string()) {
        return absl::InvalidArgumentError(
            "history contains a message without a string role");
      }
      incoming.push_back(m);
    }
    if (incoming.empty()) return absl::OkStatus();
    const auto at = has_system_ ? messages_.begin() + 1 : messages_.begin();
    messages_.insert(at, incoming.begin(), incoming.end());
    // Idempotent: an already-paired history is left untouched.
    RepairToolCallPairing(&messages_);
    return absl::OkStatus();
  }

  absl::Status UpdateTools(std::string_view tools_json) override {
    const json parsed = json::parse(tools_json, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_array()) {
      return absl::InvalidArgumentError("tools must be a JSON array");
    }
    for (const auto& tool : parsed) {
      if (!tool.is_object()) {
        return absl::InvalidArgumentError(
            "each tool must be a JSON object");
      }
    }
    conv_opts_.tools_json = std::string(tools_json);
    return absl::OkStatus();
  }

  void Cancel() override {
    // Deliberate no-op, NOT an unimplemented stub: this class owns no
    // transport handle to close. Every SendAsync call threads its
    // CancelToken straight through to http_.PostSse(), and HttpsClient
    // registers its own OnCancel hook on that same token (see
    // HttpsClient::Impl::PostSse in https_client.cc) that actually tears
    // down the live connection. Cancellation for a remote conversation is
    // real — it just lives in the HTTP client, not here. Do not remove the
    // HttpsClient registration believing this method is what owns
    // cancellation; if it is ever swapped out for a client that doesn't
    // hook the token, cancellation for this backend goes silently dead.
  }

 private:
  OpenAiOptions opts_;
  net::IHttpClient& http_;
  ChatConversationOptions conv_opts_;
  std::vector<json> messages_;
  bool has_system_ = false;
  bool sent_ = false;
  long long last_prompt_tokens_ = 0;
};

}  // namespace

OpenAiChatBackend::OpenAiChatBackend(OpenAiOptions opts, net::IHttpClient& http)
    : opts_(std::move(opts)),
      http_(http),
      describe_(absl::StrCat("openai:", opts_.model)) {}

std::shared_ptr<OpenAiChatBackend> OpenAiChatBackend::Create(
    OpenAiOptions opts, net::IHttpClient& http) {
  return std::shared_ptr<OpenAiChatBackend>(
      new OpenAiChatBackend(std::move(opts), http));
}

std::shared_ptr<IConversation> OpenAiChatBackend::CreateConversation(
    ChatConversationOptions opts) {
  if (opts.constrained_tool_calls) {
    // Do not degrade silently: an OpenAI-compatible endpoint has no equivalent
    // of LLGuidance grammar constraints, so the caller must be able to see
    // that the guarantee was dropped (design spec §6).
    last_warning_ = absl::StrCat(
        "backend ", describe_,
        " does not support constrained tool calls; running unconstrained");
  }
  return std::make_shared<OpenAiConversation>(opts_, http_, std::move(opts));
}

}  // namespace agentflow::openai
