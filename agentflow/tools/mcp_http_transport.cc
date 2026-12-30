// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/tools/mcp_http_transport.cc
#include "agentflow/tools/mcp_http_transport.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include <asio/as_tuple.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>

#include "agentflow/core/json_text.h"
#include "agentflow/net/http_parse.h"
#include "agentflow/net/https_client.h"
#include "agentflow/observability/trace_context.h"
#include "agentflow/tools/mcp_http_codec.h"

namespace agentflow::mcp {

namespace {

using json = nlohmann::json;

// Desktop default CA bundle, used when neither an injected http client nor
// MCP_CA_PATH supplies one. Same fallback as examples/remote-llm/main.cc.
constexpr const char* kDefaultCaPath = "/etc/ssl/certs/ca-certificates.crt";

void AttachToolCallHeaders(net::HttpRequest& req,
                           const McpCallContext& context) {
  if (!context.session_id.empty()) {
    observability::RequestTraceContext::UpsertHeader(
        req.headers, "X-Zen-Chat-Session-Id", context.session_id);
    // This credential authenticates the otherwise opaque session id as gateway
    // metadata. It is intentionally an environment-only value: MCP tool schemas
    // and model-visible arguments must never contain it.
    if (const char* token = std::getenv("ZEN_MCP_METADATA_TOKEN");
        token != nullptr && *token != '\0') {
      observability::RequestTraceContext::UpsertHeader(
          req.headers, "X-Zen-Metadata-Token", token);
    }
  }
  const auto trace = context.EffectiveTraceContext();
  // Per-call tracing headers override any case-insensitive match from
  // spec_.headers() without duplicating headers; X-Request-Id is only added
  // when non-empty and not explicitly provided by spec_.headers().
  observability::RequestTraceContext::UpsertHeader(
      req.headers, "traceparent", trace.EffectiveTraceparent());
  observability::RequestTraceContext::UpsertHeader(
      req.headers, "X-Turn-Id", trace.turn_id);
  observability::RequestTraceContext::UpsertHeader(
      req.headers, "X-Tool-Call-Id", trace.tool_call_id);
  observability::RequestTraceContext::AppendHeaderIfAbsent(
      req.headers, "X-Request-Id", trace.req_id);
  req.trace_context = trace;
}

absl::StatusOr<json> ValidateRpcResponse(const json& payload,
                                         int64_t request_id) {
  if (!payload.is_object()) {
    return absl::InvalidArgumentError(
        absl::StrCat("MCP HTTP: JSON-RPC payload is not an object: ",
                     payload.dump()));
  }
  const auto* id_field = JsonField(payload, "id");
  if (id_field == nullptr || *id_field != request_id) {
    return absl::InternalError(absl::StrCat(
        "MCP HTTP: response id ",
        id_field != nullptr ? id_field->dump() : json().dump(),
        " does not match request id ", request_id));
  }
  if (const auto* err = JsonField(payload, "error")) {
    if (!err->is_object()) {
      return absl::InternalError(absl::StrCat(
          "MCP HTTP: error field is not an object: ", err->dump()));
    }
    return absl::InternalError(
        absl::StrCat("MCP error ", JsonInt64Opt(*err, "code").value_or(-1),
                     ": ", JsonStringView(*err, "message")));
  }
  const auto* result = JsonField(payload, "result");
  if (result == nullptr) {
    return absl::InternalError(absl::StrCat(
        "MCP HTTP: response has neither result nor error: ", payload.dump()));
  }
  return *result;
}

}  // namespace

McpHttpTransport::McpHttpTransport(const proto::McpServerSpec& spec,
                                   asio::io_context& io,
                                   std::shared_ptr<net::IHttpClient> http,
                                   BrokenCallback on_broken)
    : spec_(spec),
      io_(io),
      http_(std::move(http)),
      on_broken_(std::move(on_broken)) {}

McpHttpTransport::~McpHttpTransport() { Shutdown(/*permanent=*/true); }

asio::awaitable<absl::Status> McpHttpTransport::Start() {
  if (spec_.command_or_url().empty()) {
    co_return absl::InvalidArgumentError(
        "HTTP McpServerSpec.command_or_url is empty");
  }
  if (http_ == nullptr) {
    net::HttpsClientOptions opts;
    if (const char* ca = std::getenv("MCP_CA_PATH")) {
      opts.ca_path = ca;
    } else {
      opts.ca_path = kDefaultCaPath;
    }
    http_ = std::make_shared<net::HttpsClient>(io_, std::move(opts));
  }
  http_session_id_.clear();
  co_return absl::OkStatus();
}

absl::Status McpHttpTransport::ValidateInitialized() {
  // The server assigns the session on initialize; every later POST must echo
  // it back or the server answers 404.
  if (http_session_id_.empty()) {
    return absl::InternalError(
        "MCP HTTP: server did not assign an Mcp-Session-Id on initialize");
  }
  return absl::OkStatus();
}

void McpHttpTransport::OnReady() {
  ready_ = true;
  MaybeStartHttpReader();
}

asio::awaitable<absl::StatusOr<json>> McpHttpTransport::SendRequest(
    std::string method, json params, const CancelToken& cancel,
    const McpCallContext& context) {
  co_return co_await PostRpc(std::move(method), std::move(params),
                             /*is_notification=*/false, cancel, context);
}

asio::awaitable<absl::Status> McpHttpTransport::SendNotification(
    std::string method, json params, const CancelToken& cancel) {
  auto ack = co_await PostRpc(std::move(method), std::move(params),
                              /*is_notification=*/true, cancel);
  co_return ack.status();
}

void McpHttpTransport::SetInboundEventHandler(InboundEventHandler handler) {
  inbound_event_handler_ = std::move(handler);
  if (!inbound_event_handler_) {
    StopHttpReader();
  } else {
    MaybeStartHttpReader();
  }
}

void McpHttpTransport::Shutdown(bool permanent) {
  if (permanent) shutdown_ = true;
  ready_ = false;
  StopHttpReader();
  http_last_event_id_.clear();
  // No long-lived socket to tear down for HTTP — drop the session so the next
  // Connect() re-handshakes.
  http_session_id_.clear();
}

McpHttpTransport::HeaderList McpHttpTransport::BuildBaseHeaders() const {
  auto headers = BuildMcpHttpHeaders(http_session_id_);
  for (const auto& [k, v] : spec_.headers()) {
    // Header names are compared case-insensitively everywhere in this feature
    // so e.g. a spec-provided "content-type" overrides "Content-Type" in place.
    auto it = std::find_if(
        headers.begin(), headers.end(),
        [&k](const auto& kv) { return absl::EqualsIgnoreCase(kv.first, k); });
    if (it != headers.end()) {
      it->second = v;
    } else {
      headers.emplace_back(k, v);
    }
  }
  return headers;
}

net::HttpRequest McpHttpTransport::BuildGetSseRequest() const {
  net::HttpRequest req;
  req.url = spec_.command_or_url();
  req.headers = BuildBaseHeaders();
  for (auto& [name, value] : req.headers) {
    if (absl::EqualsIgnoreCase(name, "accept")) {
      value = "text/event-stream";
    }
    if (absl::EqualsIgnoreCase(name, "mcp-session-id")) {
      value = http_session_id_;
    }
  }
  if (!http_last_event_id_.empty()) {
    observability::RequestTraceContext::UpsertHeader(
        req.headers, "Last-Event-ID", http_last_event_id_);
  }
  return req;
}

asio::awaitable<absl::StatusOr<json>> McpHttpTransport::PostRpc(
    std::string method, json params, bool is_notification,
    const CancelToken& cancel, const McpCallContext& context) {
  const bool is_tool_call = (method == "tools/call");
  json msg = {{"jsonrpc", kMcpJsonRpcVersion}, {"method", std::move(method)}};
  if (!params.is_null()) msg["params"] = std::move(params);
  int64_t request_id = 0;
  if (!is_notification) {
    request_id = next_id_++;
    msg["id"] = request_id;
  }

  net::HttpRequest req;
  req.url = spec_.command_or_url();
  req.body = msg.dump();
  req.headers = BuildBaseHeaders();
  if (is_tool_call) {
    AttachToolCallHeaders(req, context);
  }

  net::HttpResponseHead head;
  auto body = co_await http_->Post(std::move(req), cancel, &head);
  // Publish a newly assigned session id even on failure: https_client.cc
  // populates head before its non-2xx bail-out.
  if (auto sid = SessionIdFromHeaders(head.headers); !sid.empty()) {
    http_session_id_ = std::move(sid);
  }
  if (!body.ok()) {
    // Cancellation is not a transport failure — leave state intact so an
    // in-flight cancel doesn't spuriously break an otherwise-healthy client.
    // Deliberately do NOT clear http_session_id_ here to protect concurrent
    // CallTool/ListTools coroutines already past the readiness gate; Start()
    // clears http_session_id_ at the beginning of the next handshake.
    if (!absl::IsCancelled(body.status())) {
      MarkBroken();
    }
    co_return body.status();
  }

  auto decoded = DecodeMcpHttpMessages(head.status_code, head.headers, *body);
  if (!decoded.ok()) co_return decoded.status();

  std::optional<json> response;
  for (const auto& message : *decoded) {
    const auto* id_field = JsonField(message, "id");
    if (id_field == nullptr || id_field->is_null()) {
      DispatchMcpNotification(message, inbound_event_handler_);
    } else if (!is_notification && *id_field == request_id) {
      response = message;
    }
  }
  if (is_notification) co_return json::object();
  if (!response.has_value()) {
    co_return absl::InternalError(absl::StrCat(
        decoded->empty() ? "MCP HTTP: empty body for request id "
                         : "MCP HTTP: response does not match request id ",
        request_id));
  }
  co_return ValidateRpcResponse(*response, request_id);
}

void McpHttpTransport::StopHttpReader() {
  ++http_reader_generation_;
  if (http_reader_cancel_) http_reader_cancel_->Cancel();
  http_reader_cancel_.reset();
  http_reader_active_ = false;
}

void McpHttpTransport::MaybeStartHttpReader() {
  if (!ready_ || shutdown_ || !inbound_event_handler_ || http_reader_active_) {
    return;
  }
  http_reader_active_ = true;
  const uint64_t generation = ++http_reader_generation_;
  auto cancel = std::make_shared<CancelSource>();
  http_reader_cancel_ = cancel;
  auto self = shared_from_this();
  asio::co_spawn(
      io_,
      [self, cancel, generation]() -> asio::awaitable<void> {
        co_await self->ReadHttpNotifications(cancel->Token(), generation);
        if (self->http_reader_generation_ == generation) {
          self->http_reader_active_ = false;
        }
      },
      asio::detached);
}

asio::awaitable<void> McpHttpTransport::ReadHttpNotifications(
    const CancelToken& cancel, uint64_t generation) {
  auto timer = std::make_shared<asio::steady_timer>(io_);
  cancel.OnCancel([weak = std::weak_ptr<asio::steady_timer>(timer)] {
    if (auto t = weak.lock()) t->cancel();
  });
  unsigned delay = 250;
  while (!cancel.IsCancelled() && !shutdown_ &&
         generation == http_reader_generation_ && ready_ &&
         inbound_event_handler_) {
    net::HttpRequest req = BuildGetSseRequest();
    net::HttpResponseHead head;
    net::SseEventHandler receive =
        [self = shared_from_this(), generation,
         &delay](const net::SseEvent& event) -> asio::awaitable<void> {
      if (generation != self->http_reader_generation_ || self->shutdown_) {
        co_return;
      }
      if (event.retry_ms) delay = std::clamp(*event.retry_ms, 250u, 30000u);
      if (event.id && !event.id->empty() &&
          *event.id == self->http_last_event_id_) {
        co_return;
      }
      if (!event.data.empty()) {
        auto message = json::parse(event.data, nullptr, false);
        if (message.is_object()) {
          DispatchMcpNotification(message, self->inbound_event_handler_);
        }
      }
      if (event.id && event.id->size() <= 1024 &&
          event.id->find_first_of("\r\n") == std::string::npos) {
        self->http_last_event_id_ = *event.id;
      }
    };

    absl::Status status;
    try {
      status = co_await http_->GetSse(std::move(req), receive, cancel, &head);
    } catch (const std::exception&) {
      status = absl::UnavailableError("MCP notification stream failed");
    }
    if (cancel.IsCancelled() || generation != http_reader_generation_) {
      co_return;
    }
    // Unsupported, unauthenticated, and expired sessions need explicit
    // configuration/handshake repair; never spin or retry a tool RPC.
    if (head.status_code == 404) {
      MarkBroken();
      co_return;
    }
    if (head.status_code == 405 || head.status_code == 501 ||
        absl::IsUnimplemented(status) || absl::IsPermissionDenied(status)) {
      co_return;
    }
    timer->expires_after(std::chrono::milliseconds(delay));
    co_await timer->async_wait(asio::as_tuple(asio::use_awaitable));
    delay = std::min(delay * 2, 30000u);
  }
}

void McpHttpTransport::MarkBroken() {
  ready_ = false;
  if (on_broken_) on_broken_();
}

}  // namespace agentflow::mcp
