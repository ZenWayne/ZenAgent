// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/tools/mcp_stdio_client_test.cc
#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "agentflow/core/cancel.h"
#include "agentflow/tools/mcp_client.h"
#include "mcp_spec.pb.h"

namespace agentflow::mcp {
namespace {

using json = nlohmann::json;

proto::McpServerSpec StdioShellSpec(std::string script) {
  proto::McpServerSpec spec;
  spec.set_transport(proto::McpServerSpec::STDIO);
  spec.set_command_or_url("/bin/sh");
  spec.add_args("-c");
  spec.add_args(std::move(script));
  return spec;
}

TEST(McpStdioClientTest, HandshakeListCallAndInboundNotification) {
  constexpr const char* kScript = R"(
while IFS= read -r line; do
  rest=${line#*'"id":'}
  id=${rest%%[!0-9]*}
  case "$line" in
    *'"method":"initialize"'*)
      printf '{"jsonrpc":"2.0","id":%s,"result":{"protocolVersion":"2025-03-26"}}\n' "$id"
      ;;
    *'"method":"tools/list"'*)
      printf '{"jsonrpc":"2.0","id":%s,"result":{"tools":[{"name":"echo","description":"Echo tool","inputSchema":{"type":"object"}}]}}\n' "$id"
      ;;
    *'"method":"tools/call"'*)
      printf '{"jsonrpc":"2.0","method":"notifications/message","params":{"level":"info","text":"hello"}}\n'
      printf '{"jsonrpc":"2.0","id":%s,"result":{"content":[{"type":"text","text":"pong"}]}}\n' "$id"
      ;;
  esac
done
)";

  asio::io_context io;
  auto client = McpClient::Create(StdioShellSpec(kScript), io);
  std::vector<std::pair<std::string, std::string>> notifications;
  client->SetInboundEventHandler(
      [&](std::string_view method, std::string_view params) {
        notifications.emplace_back(std::string(method), std::string(params));
      });

  absl::Status connect_status;
  absl::StatusOr<std::vector<ToolSchema>> tools;
  absl::StatusOr<std::string> call_result;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        connect_status = co_await client->Connect();
        if (connect_status.ok()) {
          tools = co_await client->ListTools();
          call_result = co_await client->CallTool("echo", R"({"k":"v"})",
                                                  CancelToken{});
        }
        client->Shutdown();
      },
      asio::detached);
  io.run();

  ASSERT_TRUE(connect_status.ok()) << connect_status.message();
  ASSERT_TRUE(tools.ok()) << tools.status().message();
  ASSERT_EQ(tools->size(), 1u);
  EXPECT_EQ((*tools)[0].name, "echo");
  EXPECT_EQ((*tools)[0].description, "Echo tool");
  EXPECT_EQ((*tools)[0].params_json_schema, R"({"type":"object"})");

  ASSERT_TRUE(call_result.ok()) << call_result.status().message();
  auto parsed = json::parse(*call_result);
  ASSERT_TRUE(parsed.contains("content"));
  EXPECT_EQ(parsed["content"][0]["text"], "pong");

  ASSERT_EQ(notifications.size(), 1u);
  EXPECT_EQ(notifications[0].first, "notifications/message");
  EXPECT_NE(notifications[0].second.find("hello"), std::string::npos);
}

TEST(McpStdioClientTest, CancelSendsNotificationWithoutBreakingClient) {
  constexpr const char* kScript = R"(
cancelled=0
while IFS= read -r line; do
  rest=${line#*'"id":'}
  id=${rest%%[!0-9]*}
  case "$line" in
    *'"method":"initialize"'*)
      printf '{"jsonrpc":"2.0","id":%s,"result":{"protocolVersion":"2025-03-26"}}\n' "$id"
      ;;
    *'"method":"notifications/cancelled"'*)
      cancelled=1
      ;;
    *'"name":"slow"'*)
      ;;
    *'"name":"fast"'*)
      printf '{"jsonrpc":"2.0","id":%s,"result":{"cancelled_seen":%s}}\n' "$id" "$cancelled"
      ;;
  esac
done
)";

  asio::io_context io;
  auto client = McpClient::Create(StdioShellSpec(kScript), io);
  absl::StatusOr<std::string> slow_result;
  absl::StatusOr<std::string> fast_result;

  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        auto conn = co_await client->Connect();
        EXPECT_TRUE(conn.ok()) << conn.message();

        CancelSource cancel;
        asio::co_spawn(
            io,
            [&]() -> asio::awaitable<void> {
              asio::steady_timer timer(io, std::chrono::milliseconds(30));
              co_await timer.async_wait(asio::use_awaitable);
              cancel.Cancel();
            },
            asio::detached);

        slow_result = co_await client->CallTool("slow", "{}", cancel.Token());
        fast_result = co_await client->CallTool("fast", "{}", CancelToken{});
        client->Shutdown();
      },
      asio::detached);
  io.run();

  EXPECT_TRUE(absl::IsCancelled(slow_result.status()))
      << slow_result.status().message();
  ASSERT_TRUE(fast_result.ok()) << fast_result.status().message();
  EXPECT_EQ(json::parse(*fast_result)["cancelled_seen"], 1);
}

TEST(McpStdioClientTest, SubprocessExitMarksBrokenAndAllowsReconnect) {
  constexpr const char* kScript = R"(
while IFS= read -r line; do
  rest=${line#*'"id":'}
  id=${rest%%[!0-9]*}
  case "$line" in
    *'"method":"initialize"'*)
      printf '{"jsonrpc":"2.0","id":%s,"result":{"protocolVersion":"2025-03-26"}}\n' "$id"
      ;;
    *'"name":"crash"'*)
      exit 0
      ;;
    *'"name":"ping"'*)
      printf '{"jsonrpc":"2.0","id":%s,"result":{"ok":true}}\n' "$id"
      ;;
  esac
done
)";

  asio::io_context io;
  auto client = McpClient::Create(StdioShellSpec(kScript), io);
  absl::StatusOr<std::string> crash_result;
  absl::StatusOr<std::string> ping_result;

  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        EXPECT_TRUE((co_await client->Connect()).ok());
        crash_result = co_await client->CallTool("crash", "{}", CancelToken{});
        // Client should reconnect cleanly on the next call.
        ping_result = co_await client->CallTool("ping", "{}", CancelToken{});
        client->Shutdown();
      },
      asio::detached);
  io.run();

  EXPECT_FALSE(crash_result.ok());
  ASSERT_TRUE(ping_result.ok()) << ping_result.status().message();
  EXPECT_TRUE(json::parse(*ping_result)["ok"].get<bool>());
}

TEST(McpStdioClientTest, EmptyCommandReturnsInvalidArgument) {
  asio::io_context io;
  proto::McpServerSpec spec;
  spec.set_transport(proto::McpServerSpec::STDIO);
  auto client = McpClient::Create(spec, io);

  absl::Status status;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        status = co_await client->Connect();
        client->Shutdown();
      },
      asio::detached);
  io.run();

  EXPECT_TRUE(absl::IsInvalidArgument(status)) << status.message();
}

TEST(McpStdioClientTest, UnsupportedTransportReturnsUnimplemented) {
  asio::io_context io;
  proto::McpServerSpec spec;
  spec.set_transport(proto::McpServerSpec::WEBSOCKET);
  spec.set_command_or_url("ws://localhost:9000/mcp");
  auto client = McpClient::Create(spec, io);

  absl::Status status;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        status = co_await client->Connect();
        client->Shutdown();
      },
      asio::detached);
  io.run();

  EXPECT_TRUE(absl::IsUnimplemented(status)) << status.message();
}

}  // namespace
}  // namespace agentflow::mcp
