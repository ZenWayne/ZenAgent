// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/tools/mcp_http_transport.h
#ifndef AGENTFLOW_TOOLS_MCP_HTTP_TRANSPORT_H_
#define AGENTFLOW_TOOLS_MCP_HTTP_TRANSPORT_H_

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/awaitable.hpp>
#include <asio/io_context.hpp>
#include <nlohmann/json.hpp>

#include "agentflow/net/http_client.h"
#include "agentflow/tools/mcp_transport.h"
#include "mcp_spec.pb.h"

namespace agentflow::mcp {

// Streamable HTTP + SSE transport for MCP. Manages the server-assigned
// `Mcp-Session-Id`, per-call tracing/session headers, JSON-RPC response
// correlation over POST (JSON or SSE), and the background GET SSE notification
// subscription loop.
class McpHttpTransport
    : public IMcpTransport,
      public std::enable_shared_from_this<McpHttpTransport> {
 public:
  McpHttpTransport(const proto::McpServerSpec& spec, asio::io_context& io,
                   std::shared_ptr<net::IHttpClient> http,
                   BrokenCallback on_broken);
  ~McpHttpTransport() override;

  McpHttpTransport(const McpHttpTransport&) = delete;
  McpHttpTransport& operator=(const McpHttpTransport&) = delete;

  asio::awaitable<absl::Status> Start() override;
  absl::Status ValidateInitialized() override;
  void OnReady() override;
  asio::awaitable<absl::StatusOr<nlohmann::json>> SendRequest(
      std::string method, nlohmann::json params, const CancelToken& cancel,
      const McpCallContext& context = {}) override;
  asio::awaitable<absl::Status> SendNotification(
      std::string method, nlohmann::json params,
      const CancelToken& cancel) override;
  void SetInboundEventHandler(InboundEventHandler handler) override;
  void Shutdown(bool permanent) override;

 private:
  using HeaderList = std::vector<std::pair<std::string, std::string>>;

  HeaderList BuildBaseHeaders() const;
  net::HttpRequest BuildGetSseRequest() const;
  asio::awaitable<absl::StatusOr<nlohmann::json>> PostRpc(
      std::string method, nlohmann::json params, bool is_notification,
      const CancelToken& cancel, const McpCallContext& context = {});
  void StopHttpReader();
  void MaybeStartHttpReader();
  asio::awaitable<void> ReadHttpNotifications(const CancelToken& cancel,
                                              uint64_t generation);
  void MarkBroken();

  proto::McpServerSpec spec_;
  asio::io_context& io_;
  std::shared_ptr<net::IHttpClient> http_;
  BrokenCallback on_broken_;

  std::string http_session_id_;
  std::string http_last_event_id_;
  std::shared_ptr<CancelSource> http_reader_cancel_;
  uint64_t http_reader_generation_ = 0;
  bool http_reader_active_ = false;
  bool ready_ = false;
  bool shutdown_ = false;
  int64_t next_id_ = 1;
  InboundEventHandler inbound_event_handler_;
};

}  // namespace agentflow::mcp

#endif  // AGENTFLOW_TOOLS_MCP_HTTP_TRANSPORT_H_
