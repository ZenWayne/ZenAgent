// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/tools/mcp_stdio_transport.h
#ifndef AGENTFLOW_TOOLS_MCP_STDIO_TRANSPORT_H_
#define AGENTFLOW_TOOLS_MCP_STDIO_TRANSPORT_H_

#include <sys/types.h>

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/awaitable.hpp>
#include <asio/experimental/channel.hpp>
#include <asio/io_context.hpp>
#include <asio/posix/stream_descriptor.hpp>
#include <asio/streambuf.hpp>
#include <nlohmann/json.hpp>

#include "agentflow/tools/mcp_transport.h"
#include "mcp_spec.pb.h"

namespace agentflow::mcp {

// POSIX STDIO subprocess transport for MCP. Owns the child process lifecycle
// (fork/pipe/execvp, SIGTERM/SIGKILL reaping), newline-delimited JSON-RPC
// stream descriptors, write queue, and per-request response correlation map.
class McpStdioTransport
    : public IMcpTransport,
      public std::enable_shared_from_this<McpStdioTransport> {
 public:
  McpStdioTransport(const proto::McpServerSpec& spec, asio::io_context& io,
                    BrokenCallback on_broken);
  ~McpStdioTransport() override;

  McpStdioTransport(const McpStdioTransport&) = delete;
  McpStdioTransport& operator=(const McpStdioTransport&) = delete;

  asio::awaitable<absl::Status> Start() override;
  asio::awaitable<absl::StatusOr<nlohmann::json>> SendRequest(
      std::string method, nlohmann::json params, const CancelToken& cancel,
      const McpCallContext& context = {}) override;
  asio::awaitable<absl::Status> SendNotification(
      std::string method, nlohmann::json params,
      const CancelToken& cancel) override;
  void SetInboundEventHandler(InboundEventHandler handler) override;
  void Shutdown(bool permanent) override;

 private:
  using RespChannel =
      asio::experimental::channel<void(asio::error_code, nlohmann::json)>;

  void SendNotificationNow(std::string method, nlohmann::json params);
  void WriteLine(std::string line);
  void PumpWriter(uint64_t generation);
  asio::awaitable<void> ReadLoop(uint64_t generation);
  void DispatchInbound(const nlohmann::json& msg);
  void FailPending();
  void ReapChild();

  proto::McpServerSpec spec_;
  asio::io_context& io_;
  BrokenCallback on_broken_;

  pid_t child_pid_ = -1;
  std::unique_ptr<asio::posix::stream_descriptor> child_in_;
  std::unique_ptr<asio::posix::stream_descriptor> child_out_;
  asio::streambuf read_buf_;

  int64_t next_id_ = 1;
  uint64_t generation_ = 0;
  std::unordered_map<int64_t, std::shared_ptr<RespChannel>> pending_;

  std::deque<std::string> write_queue_;
  bool write_active_ = false;
  bool shutdown_ = false;
  InboundEventHandler inbound_event_handler_;
};

}  // namespace agentflow::mcp

#endif  // AGENTFLOW_TOOLS_MCP_STDIO_TRANSPORT_H_
