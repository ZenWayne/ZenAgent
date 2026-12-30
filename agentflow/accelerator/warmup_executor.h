// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/warmup_executor.h
//
// Phase 3 warmup execution helpers: pre-execution filtering/deduplication,
// concurrent FanOutGather dispatch, deterministic synthetic tool exchange
// injection, and observability hook dispatch.
#ifndef AGENTFLOW_ACCELERATOR_WARMUP_EXECUTOR_H_
#define AGENTFLOW_ACCELERATOR_WARMUP_EXECUTOR_H_

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include <asio/awaitable.hpp>

#include "agentflow/accelerator/pre_turn_accelerator.h"
#include "agentflow/accelerator/warmup_planner.h"
#include "agentflow/core/cancel.h"
#include "agentflow/tools/tool.h"

namespace agentflow::accelerator {

struct RunnableWarmup {
  std::size_t record_index = 0;
  std::shared_ptr<Tool> tool;
  std::function<bool(std::string_view)> result_validator;
};

using WarmupCallIdGenerator =
    std::function<std::string(std::string_view turn_id, std::size_t index)>;

// Filters `pending` warmups (args validation, tool name validation,
// conversation support, read-only policy, tool resolution, deduplication),
// appends audit records to `out_warmups`, and returns the runnable subset.
std::vector<RunnableWarmup> FilterAndPrepareRunnableWarmups(
    const PreTurnAcceleratorConfig& config, const PreTurnRequest& request,
    std::vector<PendingWarmup> pending,
    const WarmupCallIdGenerator& next_call_id,
    std::vector<WarmupExecutionRecord>* out_warmups);

// Executes all runnable warmup tools concurrently via FanOutGather with
// strict Fail-Open isolation.
asio::awaitable<std::vector<absl::StatusOr<std::string>>> ExecuteWarmupTasks(
    const PreTurnAcceleratorConfig& config,
    const std::vector<WarmupExecutionRecord>& warmups,
    const std::vector<RunnableWarmup>& runnable, const CancelToken& cancel);

// Injects successful warmup results into `request.conversation` in
// deterministic order and fires EventEmitter / ToolEventHooks.
void InjectAndNotifyWarmups(
    const PreTurnAcceleratorConfig& config, const PreTurnRequest& request,
    const std::vector<RunnableWarmup>& runnable,
    std::vector<absl::StatusOr<std::string>>* outcomes,
    const CancelToken& cancel, PreTurnResult* result);

}  // namespace agentflow::accelerator

#endif  // AGENTFLOW_ACCELERATOR_WARMUP_EXECUTOR_H_
