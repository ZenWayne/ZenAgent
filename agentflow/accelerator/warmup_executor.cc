// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/warmup_executor.cc
#include "agentflow/accelerator/warmup_executor.h"

#include <exception>
#include <set>
#include <utility>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include <nlohmann/json.hpp>

#include "agentflow/core/json_text.h"
#include "agentflow/inference/model_name.h"
#include "agentflow/runtime/session_mailbox.h"

namespace agentflow::accelerator {
namespace {

using json = nlohmann::json;

std::shared_ptr<Tool> ResolveTool(const std::shared_ptr<Tool>& direct_tool,
                                  const PreTurnRequest& request,
                                  std::string_view tool_name) {
  if (direct_tool &&
      (tool_name.empty() || direct_tool->Schema().name == tool_name)) {
    return direct_tool;
  }
  for (const auto& extra : request.extra_tools) {
    if (extra && extra->Schema().name == tool_name) {
      return extra;
    }
  }
  if (request.tool_registry) {
    return request.tool_registry->Find(tool_name);
  }
  return nullptr;
}

bool ValidateReadOnlyPolicy(
    const std::function<bool(std::string_view)>& is_read_only_tool,
    std::string_view tool_name, absl::Status* out_status) {
  if (!is_read_only_tool) return true;
  bool allowed = false;
  std::string err_msg;
  try {
    allowed = is_read_only_tool(tool_name);
  } catch (const std::exception& e) {
    allowed = false;
    err_msg = absl::StrCat("is_read_only_tool predicate threw: ", e.what());
  } catch (...) {
    allowed = false;
    err_msg = "is_read_only_tool predicate threw unknown exception";
  }
  if (!allowed) {
    *out_status = absl::PermissionDeniedError(
        err_msg.empty()
            ? absl::StrCat("tool '", tool_name, "' is not authorized read-only")
            : err_msg);
    return false;
  }
  return true;
}

absl::Status ResolveAndValidateArgs(PendingWarmup* pw,
                                    std::string* out_args_json,
                                    std::string* out_canonical_args) {
  if (!pw->pre_args_error.ok()) {
    *out_args_json = std::move(pw->args_json);
    return std::move(pw->pre_args_error);
  }

  std::string args_str = std::move(pw->args_json);
  if (args_str.empty()) {
    if (pw->args_builder) {
      try {
        args_str = pw->args_builder(pw->candidate_for_builder);
      } catch (const std::exception& e) {
        return absl::InvalidArgumentError(
            absl::StrCat("args_builder threw: ", e.what()));
      } catch (...) {
        return absl::InvalidArgumentError(
            "args_builder threw unknown exception");
      }
    } else {
      args_str = "{}";
    }
  }

  const json parsed_args = json::parse(args_str, nullptr, false);
  if (parsed_args.is_discarded() || !parsed_args.is_object()) {
    *out_args_json = std::move(args_str);
    return absl::InvalidArgumentError(
        "warmup args_json must be a valid JSON object string");
  }
  *out_canonical_args = DumpJsonLenient(parsed_args);
  *out_args_json = std::move(args_str);
  return absl::OkStatus();
}

void EmitWarmupHooks(const PreTurnRequest& request,
                     std::string_view event_node_id,
                     const WarmupExecutionRecord& rec) {
  if (request.event_emitter != nullptr) {
    try {
      request.event_emitter->EmitToolCall(event_node_id, rec.tool_name,
                                          rec.args_json, rec.call_id);
      request.event_emitter->EmitToolReturn(event_node_id, rec.tool_name,
                                            rec.result_json, rec.call_id);
    } catch (...) {
      // Fail-Open: observer errors never abort the turn.
    }
  }
  if (request.tool_hooks.on_tool_call) {
    try {
      request.tool_hooks.on_tool_call(WarmupToolCallEvent{
          .rule_id = rec.rule_id,
          .candidate_key = rec.candidate_key,
          .call_id = rec.call_id,
          .tool_name = rec.tool_name,
          .args_json = rec.args_json,
      });
    } catch (...) {
    }
  }
  if (request.tool_hooks.on_tool_return) {
    try {
      request.tool_hooks.on_tool_return(WarmupToolReturnEvent{
          .rule_id = rec.rule_id,
          .candidate_key = rec.candidate_key,
          .call_id = rec.call_id,
          .tool_name = rec.tool_name,
          .args_json = rec.args_json,
          .result_json = rec.result_json,
          .injected = rec.injected,
      });
    } catch (...) {
    }
  }
}

}  // namespace

std::vector<RunnableWarmup> FilterAndPrepareRunnableWarmups(
    const PreTurnAcceleratorConfig& config, const PreTurnRequest& request,
    std::vector<PendingWarmup> pending,
    const WarmupCallIdGenerator& next_call_id,
    std::vector<WarmupExecutionRecord>* out_warmups) {
  const bool injection_unsupported =
      request.conversation != nullptr &&
      !request.conversation->SupportsSyntheticToolExchange();

  out_warmups->reserve(pending.size());
  std::vector<RunnableWarmup> runnable;
  runnable.reserve(pending.size());
  std::set<std::pair<std::string, std::string>> seen_exec_keys;

  for (std::size_t i = 0; i < pending.size(); ++i) {
    auto& pw = pending[i];
    WarmupExecutionRecord rec;
    rec.rule_id = pw.rule_id;
    rec.upstream_rule_id = pw.upstream_rule_id;
    rec.candidate_key = pw.candidate_key;
    rec.tool_name = pw.tool_name;
    rec.confidence = pw.confidence;
    rec.probability = pw.probability;

    std::string canonical_args;
    if (absl::Status args_status =
            ResolveAndValidateArgs(&pw, &rec.args_json, &canonical_args);
        !args_status.ok()) {
      rec.outcome = WarmupStatus::kSkippedInvalidArgs;
      rec.status = std::move(args_status);
      out_warmups->push_back(std::move(rec));
      continue;
    }
    if (auto name_status = ValidatePrintableToken(rec.tool_name, "tool_name");
        !name_status.ok()) {
      rec.outcome = WarmupStatus::kSkippedInvalidArgs;
      rec.status = std::move(name_status);
      out_warmups->push_back(std::move(rec));
      continue;
    }
    if (injection_unsupported) {
      rec.outcome = WarmupStatus::kSkippedInjectionUnsupported;
      rec.status = absl::UnimplementedError(
          "target conversation does not support synthetic tool exchange");
      out_warmups->push_back(std::move(rec));
      continue;
    }
    if (absl::Status ro_status; !ValidateReadOnlyPolicy(
            config.is_read_only_tool, rec.tool_name, &ro_status)) {
      rec.outcome = WarmupStatus::kSkippedNotReadOnly;
      rec.status = std::move(ro_status);
      out_warmups->push_back(std::move(rec));
      continue;
    }

    std::shared_ptr<Tool> tool =
        ResolveTool(pw.direct_tool, request, rec.tool_name);
    if (!tool) {
      rec.outcome = WarmupStatus::kSkippedToolNotFound;
      rec.status = absl::NotFoundError(
          absl::StrCat("warmup tool '", rec.tool_name, "' not found"));
      out_warmups->push_back(std::move(rec));
      continue;
    }
    if (!seen_exec_keys.emplace(rec.tool_name, canonical_args).second) {
      rec.outcome = WarmupStatus::kSkippedDuplicate;
      rec.status = absl::AlreadyExistsError("duplicate warmup tool invocation");
      out_warmups->push_back(std::move(rec));
      continue;
    }

    rec.call_id = next_call_id(request.turn_id, i);
    const std::size_t rec_idx = out_warmups->size();
    out_warmups->push_back(std::move(rec));
    runnable.push_back(RunnableWarmup{
        .record_index = rec_idx,
        .tool = std::move(tool),
        .result_validator = std::move(pw.result_validator),
    });
  }
  return runnable;
}

asio::awaitable<std::vector<absl::StatusOr<std::string>>> ExecuteWarmupTasks(
    const PreTurnAcceleratorConfig& config,
    const std::vector<WarmupExecutionRecord>& warmups,
    const std::vector<RunnableWarmup>& runnable, const CancelToken& cancel) {
  std::vector<runtime::FanOutTask<std::string>> tasks;
  tasks.reserve(runnable.size());
  for (const auto& item : runnable) {
    const auto& rec = warmups[item.record_index];
    tasks.push_back(
        [tool = item.tool, args_json = rec.args_json, call_id = rec.call_id](
            CancelToken task_cancel)
            -> asio::awaitable<absl::StatusOr<std::string>> {
          try {
            std::string output =
                co_await tool->Invoke(args_json, call_id, task_cancel);
            if (task_cancel.IsCancelled()) {
              co_return absl::CancelledError("warmup tool cancelled");
            }
            co_return output;
          } catch (const std::exception& e) {
            if (task_cancel.IsCancelled()) {
              co_return absl::CancelledError("warmup tool cancelled");
            }
            co_return absl::InternalError(e.what());
          } catch (...) {
            if (task_cancel.IsCancelled()) {
              co_return absl::CancelledError("warmup tool cancelled");
            }
            co_return absl::InternalError(
                "unknown exception in warmup tool execution");
          }
        });
  }

  runtime::FanOutOptions fan_opts;
  fan_opts.max_concurrency = config.warmup_max_concurrency;
  fan_opts.timeout = config.warmup_timeout;
  fan_opts.fail_fast = false;  // Strict Fail-Open across sibling warmups.

  co_return co_await runtime::FanOutGather<std::string>(std::move(tasks),
                                                        fan_opts, cancel);
}

void InjectAndNotifyWarmups(
    const PreTurnAcceleratorConfig& config, const PreTurnRequest& request,
    const std::vector<RunnableWarmup>& runnable,
    std::vector<absl::StatusOr<std::string>>* outcomes,
    const CancelToken& cancel, PreTurnResult* result) {
  const std::string_view event_node_id =
      config.event_node_id.empty() ? std::string_view("pre_turn_accelerator")
                                   : std::string_view(config.event_node_id);

  for (std::size_t i = 0; i < runnable.size(); ++i) {
    auto& rec = result->warmups[runnable[i].record_index];
    const auto& validator = runnable[i].result_validator;
    auto& outcome = (*outcomes)[i];

    if (!outcome.ok()) {
      rec.status = outcome.status();
      if (absl::IsDeadlineExceeded(outcome.status())) {
        rec.outcome = WarmupStatus::kExecutionTimedOut;
      } else if (absl::IsCancelled(outcome.status())) {
        rec.outcome = WarmupStatus::kExecutionCancelled;
      } else {
        rec.outcome = WarmupStatus::kExecutionFailed;
      }
      continue;
    }

    if (cancel.IsCancelled()) {
      rec.outcome = WarmupStatus::kExecutionCancelled;
      rec.status =
          absl::CancelledError("turn cancelled before warmup injection");
      continue;
    }

    rec.result_json = std::move(*outcome);

    if (validator) {
      bool accepted = false;
      try {
        accepted = validator(rec.result_json);
      } catch (...) {
        accepted = false;
      }
      if (!accepted) {
        rec.outcome = WarmupStatus::kRejectedByValidator;
        rec.status =
            absl::FailedPreconditionError("warmup result rejected by validator");
        continue;
      }
    }

    if (request.conversation) {
      absl::Status inject_status =
          request.conversation->InjectSyntheticToolExchange(
              rec.call_id, rec.tool_name, rec.args_json, rec.result_json);
      if (!inject_status.ok()) {
        rec.outcome = WarmupStatus::kInjectionFailed;
        rec.status = std::move(inject_status);
        rec.injected = false;
        continue;
      }
      rec.outcome = WarmupStatus::kExecutedAndInjected;
      rec.status = absl::OkStatus();
      rec.injected = true;
      ++result->injected_warmup_count;
    } else {
      rec.outcome = WarmupStatus::kExecutedWithoutConversation;
      rec.status = absl::OkStatus();
      rec.injected = false;
    }

    EmitWarmupHooks(request, event_node_id, rec);
  }
}

}  // namespace agentflow::accelerator
