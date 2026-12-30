// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/tools/mcp_client.cc
#include "agentflow/tools/mcp_client.h"

#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/strings/str_cat.h"
#include <asio/as_tuple.hpp>
#include <asio/cancellation_type.hpp>
#include <asio/experimental/channel.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <nlohmann/json.hpp>

#include "agentflow/core/json_text.h"
#include "agentflow/observability/json_log.h"
#include "agentflow/tools/mcp_http_transport.h"
#include "agentflow/tools/mcp_stdio_transport.h"
#include "agentflow/tools/mcp_transport.h"

namespace agentflow::mcp {

namespace {

using json = nlohmann::json;

constexpr const char* kProtocolVersion = "2025-03-26";
constexpr const char* kClientName = "agentflow";
constexpr const char* kClientVersion = "0.1.0";

ToolSchema ToolSchemaFromMcp(const json& tool) {
  ToolSchema s;
  s.name = std::string(JsonStringView(tool, "name"));
  s.description = std::string(JsonStringView(tool, "description"));
  // MCP returns `inputSchema` as a JSON object; serialize back to a string
  // for ToolSchema::params_json_schema. Coerce absent/non-object to "{}".
  if (const auto* schema = JsonObjectPtr(tool, "inputSchema")) {
    s.params_json_schema = schema->dump();
  } else {
    s.params_json_schema = "{}";
  }
  return s;
}

json BuildInitializeParams() {
  return {
      {"protocolVersion", kProtocolVersion},
      {"capabilities", json::object()},
      {"clientInfo", {{"name", kClientName}, {"version", kClientVersion}}},
  };
}

}  // namespace

class McpClient::Impl : public std::enable_shared_from_this<McpClient::Impl> {
 public:
  Impl(const proto::McpServerSpec& spec, asio::io_context& io,
       std::shared_ptr<net::IHttpClient> http = nullptr)
      // Copy rather than move: authenticated requests populate the protobuf
      // map field in `headers`. Some supported protobuf runtimes fault while
      // moving that map into a long-lived client.
      : spec_(spec), io_(io), injected_http_(std::move(http)) {}

  ~Impl() { ShutdownInternal(/*permanent=*/true); }

  void InitTransport() {
    auto on_broken = [weak = weak_from_this()]() {
      if (auto self = weak.lock()) {
        self->OnTransportBroken();
      }
    };
    switch (spec_.transport()) {
      case proto::McpServerSpec::STDIO:
        transport_ =
            std::make_shared<McpStdioTransport>(spec_, io_, std::move(on_broken));
        break;
      case proto::McpServerSpec::HTTP_SSE:
        transport_ = std::make_shared<McpHttpTransport>(
            spec_, io_, std::move(injected_http_), std::move(on_broken));
        break;
      default:
        transport_.reset();
        break;
    }
  }

  asio::awaitable<absl::Status> Connect() {
    if (shutdown_) co_return absl::CancelledError("client shut down");
    if (state_ == State::kReady) co_return absl::OkStatus();

    // Reconnect: drop a previously broken transport before retrying.
    if (state_ == State::kBroken) {
      ShutdownInternal(/*permanent=*/false);
    }

    // Single-flight: while a Connect is in progress, queue ourselves on a
    // waiter channel; the first connector wakes everyone with the result.
    if (state_ == State::kConnecting) {
      auto ch = MakeWaiter();
      connect_waiters_.push_back(ch);
      co_await ch->async_receive(asio::as_tuple(asio::use_awaitable));
      co_return state_ == State::kReady
          ? absl::OkStatus()
          : absl::UnavailableError("MCP server failed to start");
    }

    if (!transport_) {
      state_ = State::kBroken;
      NotifyConnectWaiters();
      co_return absl::UnimplementedError(
          "MCP transport not implemented (only STDIO and HTTP_SSE)");
    }

    state_ = State::kConnecting;
    absl::Status status = co_await PerformHandshake();
    if (shutdown_) {
      state_ = State::kBroken;
      NotifyConnectWaiters();
      co_return absl::CancelledError("client shut down");
    }
    state_ = status.ok() ? State::kReady : State::kBroken;
    if (status.ok()) {
      transport_->OnReady();
    }
    NotifyConnectWaiters();
    co_return status;
  }

  asio::awaitable<absl::StatusOr<std::vector<ToolSchema>>> ListTools() {
    if (auto s = co_await EnsureReady(); !s.ok()) co_return s;

    static const CancelToken kNoCancel;
    auto result =
        co_await transport_->SendRequest("tools/list", json::object(), kNoCancel);
    if (!result.ok()) co_return result.status();

    std::vector<ToolSchema> out;
    if (const auto* tools = JsonArrayPtr(*result, "tools")) {
      out.reserve(tools->size());
      for (const auto& t : *tools) {
        out.push_back(ToolSchemaFromMcp(t));
      }
    }
    co_return out;
  }

  asio::awaitable<absl::StatusOr<std::string>> CallTool(
      std::string_view name, std::string_view args_json,
      const CancelToken& cancel, const McpCallContext& context) {
    const auto start_tp = std::chrono::steady_clock::now();
    const auto trace = context.EffectiveTraceContext();
    auto log_call_failed = [&](const absl::Status& s) {
      const auto level = absl::IsCancelled(s) ? observability::LogLevel::kWarn
                                              : observability::LogLevel::kError;
      observability::LogJson(
          level, "mcp.call_failed", "MCP tool call failed", trace,
          {{"tool", std::string(name)},
           {"server", spec_.command_or_url()},
           {"duration_ms", observability::ElapsedMs(start_tp)},
           {"timed_out", false},
           {"status_code", absl::StatusCodeToString(s.code())},
           {"error", observability::TruncateUtf8(s.message(), 512)}});
    };

    if (auto s = co_await EnsureReady(); !s.ok()) {
      const bool coro_cancelled =
          (co_await asio::this_coro::cancellation_state).cancelled() !=
          asio::cancellation_type::none;
      if (!coro_cancelled || cancel.IsCancelled()) {
        log_call_failed(s);
      }
      co_return s;
    }

    json arguments = json::object();
    if (!args_json.empty()) {
      try {
        arguments = json::parse(args_json);
      } catch (const json::parse_error& e) {
        auto s = absl::InvalidArgumentError(
            absl::StrCat("args_json parse error: ", e.what()));
        log_call_failed(s);
        co_return s;
      }
    }
    json params = {{"name", std::string(name)}, {"arguments", arguments}};

    auto result = co_await transport_->SendRequest(
        "tools/call", std::move(params), cancel, context);
    if (!result.ok()) {
      const bool coro_cancelled =
          (co_await asio::this_coro::cancellation_state).cancelled() !=
          asio::cancellation_type::none;
      if (!coro_cancelled || cancel.IsCancelled()) {
        log_call_failed(result.status());
      }
      co_return result.status();
    }
    co_return result->dump();
  }

  void Shutdown() { ShutdownInternal(/*permanent=*/true); }

  void SetInboundEventHandler(InboundEventHandler handler) {
    if (transport_) {
      transport_->SetInboundEventHandler(std::move(handler));
    }
  }

 private:
  enum class State { kIdle, kConnecting, kReady, kBroken };

  using WaiterChannel =
      asio::experimental::channel<void(asio::error_code, int)>;

  std::shared_ptr<WaiterChannel> MakeWaiter() {
    return std::make_shared<WaiterChannel>(io_, 1);
  }

  void NotifyConnectWaiters() {
    for (auto& ch : connect_waiters_) {
      asio::error_code ec;
      ch->try_send(ec, 0);
    }
    connect_waiters_.clear();
  }

  void OnTransportBroken() {
    if (state_ == State::kReady) {
      state_ = State::kBroken;
    }
  }

  asio::awaitable<absl::Status> EnsureReady() {
    if (state_ == State::kReady) co_return absl::OkStatus();
    co_return co_await Connect();
  }

  asio::awaitable<absl::Status> PerformHandshake() {
    if (auto s = co_await transport_->Start(); !s.ok()) co_return s;

    static const CancelToken kNoCancel;
    auto init = co_await transport_->SendRequest(
        "initialize", BuildInitializeParams(), kNoCancel);
    if (!init.ok()) co_return init.status();

    if (auto s = transport_->ValidateInitialized(); !s.ok()) co_return s;

    co_return co_await transport_->SendNotification(
        "notifications/initialized", json::object(), kNoCancel);
  }

  void ShutdownInternal(bool permanent) {
    if (permanent) shutdown_ = true;
    if (transport_) {
      transport_->Shutdown(permanent);
    }
    NotifyConnectWaiters();
    state_ = permanent ? State::kBroken : State::kIdle;
  }

  proto::McpServerSpec spec_;
  asio::io_context& io_;
  std::shared_ptr<net::IHttpClient> injected_http_;
  std::shared_ptr<IMcpTransport> transport_;

  State state_ = State::kIdle;
  std::vector<std::shared_ptr<WaiterChannel>> connect_waiters_;
  bool shutdown_ = false;
};

// ── McpClient facade ─────────────────────────────────────────────────────────

std::shared_ptr<McpClient> McpClient::Create(const proto::McpServerSpec& spec,
                                             asio::io_context& io) {
  auto impl = std::make_shared<Impl>(spec, io);
  impl->InitTransport();
  return std::shared_ptr<McpClient>(new McpClient(std::move(impl)));
}

std::shared_ptr<McpClient> McpClient::Create(
    const proto::McpServerSpec& spec, asio::io_context& io,
    std::shared_ptr<net::IHttpClient> http) {
  auto impl = std::make_shared<Impl>(spec, io, std::move(http));
  impl->InitTransport();
  return std::shared_ptr<McpClient>(new McpClient(std::move(impl)));
}

McpClient::McpClient(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
McpClient::~McpClient() { impl_->Shutdown(); }

asio::awaitable<absl::Status> McpClient::Connect() { return impl_->Connect(); }
asio::awaitable<absl::StatusOr<std::vector<ToolSchema>>>
McpClient::ListTools() {
  return impl_->ListTools();
}
asio::awaitable<absl::StatusOr<std::string>> McpClient::CallTool(
    std::string_view name, std::string_view args_json,
    const CancelToken& cancel, const McpCallContext& context) {
  return impl_->CallTool(name, args_json, cancel, context);
}
void McpClient::Shutdown() { impl_->Shutdown(); }
void McpClient::SetInboundEventHandler(InboundEventHandler handler) {
  impl_->SetInboundEventHandler(std::move(handler));
}

}  // namespace agentflow::mcp
