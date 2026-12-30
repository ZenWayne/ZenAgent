// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/tools/mcp_transport.h
//
// Internal transport abstraction separating MCP protocol orchestration
// (handshake, single-flight connect, tools/list, tools/call telemetry) from
// concrete wire transports (POSIX STDIO subprocess pipes, Streamable HTTP+SSE).
#ifndef AGENTFLOW_TOOLS_MCP_TRANSPORT_H_
#define AGENTFLOW_TOOLS_MCP_TRANSPORT_H_

#include <functional>
#include <string>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/awaitable.hpp>
#include <nlohmann/json.hpp>

#include "agentflow/core/cancel.h"
#include "agentflow/core/json_text.h"
#include "agentflow/tools/mcp_client.h"

namespace agentflow::mcp {

inline constexpr const char* kMcpJsonRpcVersion = "2.0";

// Dispatches a server-initiated JSON-RPC notification to `handler` after
// enforcing structural and size bounds. Non-notifications (messages carrying a
// non-null `id`) and malformed payloads are ignored.
inline void DispatchMcpNotification(const nlohmann::json& msg,
                                    const InboundEventHandler& handler) {
  if (!handler || !msg.is_object()) return;
  const auto* id_field = JsonField(msg, "id");
  if (id_field != nullptr && !id_field->is_null()) return;
  const auto method = JsonStringOpt(msg, "method");
  const auto* params = JsonObjectPtr(msg, "params");
  if (!method.has_value() || method->empty() || method->size() > 256 ||
      params == nullptr) {
    return;
  }
  const std::string params_json = params->dump();
  if (params_json.size() <= 8192) {
    handler(*method, params_json);
  }
}

class IMcpTransport {
 public:
  using BrokenCallback = std::function<void()>;

  virtual ~IMcpTransport() = default;

  // Brings up the underlying transport prior to the MCP `initialize` handshake
  // (spawns subprocess & pipes for STDIO; prepares HTTP client & clears stale
  // session state for HTTP+SSE).
  virtual asio::awaitable<absl::Status> Start() = 0;

  // Optional transport-specific validation right after `initialize` succeeds
  // (e.g., HTTP+SSE requires an assigned `Mcp-Session-Id`).
  virtual absl::Status ValidateInitialized() { return absl::OkStatus(); }

  // Invoked after the full MCP handshake (`initialize` +
  // `notifications/initialized`) succeeds and the client transitions to ready.
  virtual void OnReady() {}

  // Sends a JSON-RPC request and awaits its correlated `result` JSON value.
  virtual asio::awaitable<absl::StatusOr<nlohmann::json>> SendRequest(
      std::string method, nlohmann::json params, const CancelToken& cancel,
      const McpCallContext& context = {}) = 0;

  // Sends a JSON-RPC notification.
  virtual asio::awaitable<absl::Status> SendNotification(
      std::string method, nlohmann::json params,
      const CancelToken& cancel) = 0;

  // Installs or clears the server-initiated notification handler.
  virtual void SetInboundEventHandler(InboundEventHandler handler) = 0;

  // Tears down the transport. `permanent=false` resets a broken transport
  // before a reconnect attempt; `permanent=true` is a final shutdown.
  virtual void Shutdown(bool permanent) = 0;
};

}  // namespace agentflow::mcp

#endif  // AGENTFLOW_TOOLS_MCP_TRANSPORT_H_
