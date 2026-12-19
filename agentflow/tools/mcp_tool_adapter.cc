// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/tools/mcp_tool_adapter.cc
#include "agentflow/tools/mcp_tool_adapter.h"

#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <utility>

#include <asio/as_tuple.hpp>
#include <asio/co_spawn.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <nlohmann/json.hpp>

#include "agentflow/core/json_text.h"
#include "agentflow/observability/json_log.h"

namespace agentflow::mcp {

namespace {

using json = nlohmann::json;

double ElapsedMs(std::chrono::steady_clock::time_point start) {
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count();
  return std::round(static_cast<double>(us) / 100.0) / 10.0;
}

std::string McpErrorJson(std::string_view message) {
  json err = {
      {"isError", true},
      {"transportError", true},
      {"content", json::array({json::object({
                       {"type", "text"},
                       {"text", std::string(message)},
                   })})},
  };
  return DumpJsonLenient(err);
}

}  // namespace

McpToolAdapter::McpToolAdapter(std::shared_ptr<IMcpClient> client,
                               std::string remote_tool_name,
                               ToolSchema cached_schema,
                               std::chrono::milliseconds call_timeout)
    : client_(std::move(client)),
      remote_name_(std::move(remote_tool_name)),
      schema_(std::move(cached_schema)),
      timeout_(call_timeout) {}

std::shared_ptr<McpToolAdapter> McpToolAdapter::WithCallContext(
    McpCallContext context) const {
  auto out = std::make_shared<McpToolAdapter>(client_, remote_name_, schema_, timeout_);
  out->context_ = std::move(context);
  return out;
}

asio::awaitable<std::string> McpToolAdapter::Invoke(
    std::string_view args_json, std::string_view tool_call_id,
    const CancelToken& cancel) {
  using namespace asio::experimental::awaitable_operators;

  if (cancel.IsCancelled()) {
    co_return McpErrorJson("tool error: cancelled before invoke");
  }

  McpCallContext call_ctx = context_;
  if (!tool_call_id.empty()) {
    call_ctx.tool_call_id = std::string(tool_call_id);
  }
  const auto start_tp = std::chrono::steady_clock::now();

  // No timeout: just delegate.
  if (timeout_ == std::chrono::milliseconds{0}) {
    auto result = co_await client_->CallTool(remote_name_, args_json, cancel,
                                             call_ctx);
    if (!result.ok()) {
      co_return McpErrorJson("tool error: " +
                             std::string(result.status().message()));
    }
    co_return *std::move(result);
  }

  // Race the call against a steady_timer.
  auto exec = co_await asio::this_coro::executor;
  asio::steady_timer timer(exec, timeout_);
  auto outcome = co_await (
      client_->CallTool(remote_name_, args_json, cancel, call_ctx) ||
      timer.async_wait(asio::use_awaitable));
  if (outcome.index() == 1) {
    // Timer won — best-effort: the in-flight call will be cleaned up when
    // its CancelToken is flipped by the caller or on Shutdown. The std::variant
    // outcome holds Status* from the CallTool branch only when index == 0.
    observability::RequestTraceContext trace = call_ctx.trace_context;
    if (trace.session_id.empty() && !call_ctx.session_id.empty()) {
      trace.session_id = call_ctx.session_id;
    }
    if (!call_ctx.tool_call_id.empty()) {
      trace.tool_call_id = call_ctx.tool_call_id;
    }
    const std::string err_msg =
        "timeout after " + std::to_string(timeout_.count()) + "ms";
    observability::LogError(
        "mcp.call_failed", "MCP tool call timed out", trace,
        {{"tool", remote_name_},
         {"duration_ms", ElapsedMs(start_tp)},
         {"timed_out", true},
         {"timeout_ms", timeout_.count()},
         {"status_code", "DEADLINE_EXCEEDED"},
         {"error", err_msg}});
    co_return McpErrorJson("tool error: " + err_msg);
  }
  auto result = std::move(std::get<0>(outcome));
  if (!result.ok()) {
    co_return McpErrorJson("tool error: " +
                           std::string(result.status().message()));
  }
  co_return *std::move(result);
}

}  // namespace agentflow::mcp
