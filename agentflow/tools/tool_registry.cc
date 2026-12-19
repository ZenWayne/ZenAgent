// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/tools/tool_registry.cc
#include "agentflow/tools/tool_registry.h"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>

#include "agentflow/core/errors.h"
#include "agentflow/observability/json_log.h"
#include "agentflow/tools/mcp_client.h"
#include "agentflow/tools/mcp_client_pool.h"
#include "agentflow/tools/mcp_tool_adapter.h"

namespace agentflow {
void ToolRegistry::SetMcpInboundEventHandler(
    std::function<void(std::string_view, std::string_view)> handler) {
  if (pool_) pool_->SetInboundEventHandler(std::move(handler));
}
namespace {

nlohmann::json SchemaToJson(const ToolSchema& schema) {
  return {
      {"type", "function"},
      {"function",
       {
           {"name", schema.name},
           {"description", schema.description},
           {"parameters", nlohmann::json::parse(schema.params_json_schema)},
       }},
  };
}

}  // namespace

ToolRegistry::ToolRegistry() = default;

ToolRegistry::ToolRegistry(asio::io_context& io)
    : io_(&io), pool_(std::make_unique<mcp::McpClientPool>(io)) {}

ToolRegistry::ToolRegistry(
    asio::io_context& io,
    std::function<std::shared_ptr<mcp::IMcpClient>(
        const proto::McpServerSpec&, asio::io_context&)>
        client_factory)
    : io_(&io),
      pool_(std::make_unique<mcp::McpClientPool>(io,
                                                 std::move(client_factory))) {}

ToolRegistry::~ToolRegistry() = default;

void ToolRegistry::ShutdownMcp() {
  if (pool_) pool_->Clear();
}

void ToolRegistry::Register(std::shared_ptr<Tool> tool) {
  std::lock_guard<std::mutex> lk(mu_);
  tools_[tool->Schema().name] = std::move(tool);
}

bool ToolRegistry::Has(std::string_view name) const {
  std::lock_guard<std::mutex> lk(mu_);
  return tools_.find(std::string(name)) != tools_.end();
}

std::shared_ptr<Tool> ToolRegistry::Find(std::string_view name) const {
  std::lock_guard<std::mutex> lk(mu_);
  auto it = tools_.find(std::string(name));
  return it == tools_.end() ? nullptr : it->second;
}

bool ToolRegistry::TryRegisterIfAbsent(std::shared_ptr<Tool> tool) {
  std::lock_guard<std::mutex> lk(mu_);
  const auto& name = tool->Schema().name;
  if (tools_.find(name) != tools_.end()) return false;
  tools_.emplace(name, std::move(tool));
  return true;
}

asio::awaitable<absl::Status> ToolRegistry::AttachMcpServer(
    const proto::McpServerSpec& spec,
    std::span<const std::string> include_tools,
    std::span<const std::string> exclude_tools) {
  if (pool_ == nullptr) {
    co_return absl::FailedPreconditionError(
        "AttachMcpServer requires the io_context-aware ToolRegistry ctor");
  }

  // Snapshot policy fields before the asynchronous client uses `spec`.
  const std::unordered_set<std::string> include_set = include_tools.empty()
      ? std::unordered_set<std::string>(spec.include_tools().begin(),
                                        spec.include_tools().end())
      : std::unordered_set<std::string>(include_tools.begin(),
                                        include_tools.end());
  const std::unordered_set<std::string> exclude_set = exclude_tools.empty()
      ? std::unordered_set<std::string>(spec.exclude_tools().begin(),
                                        spec.exclude_tools().end())
      : std::unordered_set<std::string>(exclude_tools.begin(),
                                        exclude_tools.end());
  const auto timeout = std::chrono::milliseconds(spec.call_timeout_ms());
  const bool lazy = spec.lazy_start();

  auto client = pool_->GetOrCreate(spec);

  if (!lazy) {
    auto s = co_await client->Connect();
    if (!s.ok()) {
      observability::LogError(
          "mcp.attach", "MCP eager connect failed", {},
          {{"phase", "connect"},
           {"server", spec.command_or_url()},
           {"ok", false},
           {"error", observability::TruncateUtf8(s.message(), 512)}});
      co_return s;
    }
  }

  auto list = co_await client->ListTools();
  if (!list.ok()) {
    observability::LogJson(
        lazy ? observability::LogLevel::kWarn
             : observability::LogLevel::kError,
        "mcp.attach",
        lazy ? "MCP tools/list failed (lazy_start=true, continuing without tools)"
             : "MCP tools/list failed",
        {},
        {{"phase", "list_tools"},
         {"server", spec.command_or_url()},
         {"lazy_start", lazy},
         {"ok", false},
         {"error", observability::TruncateUtf8(list.status().message(), 512)}});
    if (lazy) co_return absl::OkStatus();
    co_return list.status();
  }

  int registered = 0;
  int skipped_collision = 0;
  int skipped_filtered = 0;
  for (auto& schema : *list) {
    if (!include_set.empty() && include_set.find(schema.name) ==
                                    include_set.end()) {
      ++skipped_filtered;
      continue;
    }
    if (exclude_set.find(schema.name) != exclude_set.end()) {
      ++skipped_filtered;
      continue;
    }
    auto adapter = std::make_shared<mcp::McpToolAdapter>(
        client, schema.name, schema, timeout);
    if (TryRegisterIfAbsent(adapter)) {
      ++registered;
    } else {
      ++skipped_collision;
      observability::LogWarn(
          "mcp.attach",
          "Skipping MCP tool due to name collision (local/earlier wins)", {},
          {{"phase", "register_tool"},
           {"server", spec.command_or_url()},
           {"tool", schema.name},
           {"reason", "name_collision"}});
    }
  }
  observability::LogInfo(
      "mcp.attach", "Attached MCP server", {},
      {{"phase", "complete"},
       {"server", spec.command_or_url()},
       {"ok", true},
       {"registered", registered},
       {"skipped_collision", skipped_collision},
       {"skipped_filtered", skipped_filtered}});
  co_return absl::OkStatus();
}

asio::awaitable<std::string> ToolRegistry::Invoke(std::string_view name,
                                                  std::string_view args_json,
                                                  std::string_view tool_call_id,
                                                  const CancelToken& cancel) {
  std::shared_ptr<Tool> tool;
  {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = tools_.find(std::string(name));
    if (it == tools_.end()) {
      throw AgentflowError("Tool not found: " + std::string(name));
    }
    tool = it->second;
  }
  co_return co_await tool->Invoke(args_json, tool_call_id, cancel);
}

std::string ToolRegistry::ExportToolsJson(
    std::span<const std::string> tool_names) const {
  nlohmann::json arr = nlohmann::json::array();
  std::lock_guard<std::mutex> lk(mu_);

  if (tool_names.empty()) {
    for (const auto& [name, tool] : tools_) {
      arr.push_back(SchemaToJson(tool->Schema()));
    }
  } else {
    for (const auto& name : tool_names) {
      auto it = tools_.find(name);
      if (it != tools_.end()) {
        arr.push_back(SchemaToJson(it->second->Schema()));
      }
    }
  }
  return arr.dump();
}

}  // namespace agentflow
