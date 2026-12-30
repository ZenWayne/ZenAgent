// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/warmup_candidate_recall.cc
#include "agentflow/accelerator/warmup_candidate_recall.h"

#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include <asio/error_code.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>

#include "agentflow/accelerator/model_route_evaluator.h"
#include "agentflow/observability/json_log.h"
#include "agentflow/runtime/structured_concurrency.h"

namespace agentflow::accelerator {
namespace {

struct RuleRecallOutcome {
  CandidateRecallRecord record;
  std::vector<WarmupCandidate> candidates;
};

struct EligibleRecallRule {
  std::size_t rule_index = 0;
  std::string rule_id;
};

asio::awaitable<absl::StatusOr<RuleRecallOutcome>> ExecuteSingleRuleRecall(
    std::string rule_id, AsyncCandidateResolver resolver,
    std::chrono::milliseconds timeout,
    std::shared_ptr<const AsyncCandidateResolverContext> ctx,
    CancelToken parent_cancel) {
  const auto started = std::chrono::steady_clock::now();
  RuleRecallOutcome out;
  out.record.rule_id = std::move(rule_id);

  if (parent_cancel.IsCancelled()) {
    out.record.degraded = true;
    out.record.status = absl::CancelledError("candidate recall cancelled");
    out.record.latency_ms = observability::ElapsedMs(started);
    co_return out;
  }

  std::shared_ptr<CancelSource> rule_cancel;
  CancelRegistration parent_reg;
  std::shared_ptr<std::atomic<bool>> timed_out;
  std::shared_ptr<asio::steady_timer> deadline_timer;
  CancelToken effective_cancel = parent_cancel;

  if (timeout > std::chrono::milliseconds::zero()) {
    rule_cancel = std::make_shared<CancelSource>();
    timed_out = std::make_shared<std::atomic<bool>>(false);
    parent_reg = parent_cancel.OnCancelScoped(
        [rule_cancel]() { rule_cancel->Cancel(); });
    if (parent_cancel.IsCancelled()) {
      rule_cancel->Cancel();
    } else {
      auto exec = co_await asio::this_coro::executor;
      deadline_timer = std::make_shared<asio::steady_timer>(exec, timeout);
      deadline_timer->async_wait(
          [timed_out, rule_cancel](const asio::error_code& ec) {
            if (!ec) {
              timed_out->store(true, std::memory_order_release);
              rule_cancel->Cancel();
            }
          });
    }
    effective_cancel = rule_cancel->Token();
  }

  absl::StatusOr<std::vector<WarmupCandidate>> recall_res =
      absl::InternalError("uninitialized");
  try {
    recall_res = co_await resolver(*ctx, effective_cancel);
  } catch (const std::exception& e) {
    recall_res = absl::InternalError(
        absl::StrCat("candidate resolver threw exception: ", e.what()));
  } catch (...) {
    recall_res =
        absl::InternalError("candidate resolver threw unknown exception");
  }

  if (deadline_timer) {
    deadline_timer->cancel();
  }
  parent_reg.Reset();

  out.record.latency_ms = observability::ElapsedMs(started);
  const bool was_timed_out =
      timed_out != nullptr && timed_out->load(std::memory_order_acquire);

  if (parent_cancel.IsCancelled()) {
    out.record.degraded = true;
    out.record.status = absl::CancelledError("candidate recall cancelled");
  } else if (was_timed_out) {
    out.record.degraded = true;
    out.record.status = absl::DeadlineExceededError(absl::StrCat(
        "candidate resolver for rule '", out.record.rule_id, "' timed out"));
  } else if (!recall_res.ok()) {
    out.record.degraded = true;
    out.record.status = std::move(recall_res.status());
  } else {
    out.candidates = std::move(*recall_res);
    out.record.recalled_count = out.candidates.size();
    out.record.degraded = false;
    out.record.status = absl::OkStatus();
  }
  co_return out;
}

}  // namespace

std::string ExtractDecisionQueryText(const DecisionInput& input) {
  if (input.is_raw_json) return {};
  std::vector<std::string_view> segments;
  segments.reserve(input.parts.size());
  for (const auto& part : input.parts) {
    if (part.kind == DecisionInputPart::Kind::kText && !part.text.empty()) {
      segments.push_back(part.text);
    }
  }
  if (segments.empty()) return {};
  return absl::StrJoin(segments, "\n");
}

asio::awaitable<CandidateRecallBatchResult> RecallAsyncCandidates(
    const std::vector<ToolWarmupRule>& warmup_rules,
    const DecisionInput& decision_input, const State* state,
    std::string_view turn_id, const CancelToken& cancel) {
  CandidateRecallBatchResult batch;

  std::vector<EligibleRecallRule> eligible;
  eligible.reserve(warmup_rules.size());
  for (std::size_t i = 0; i < warmup_rules.size(); ++i) {
    const ToolWarmupRule& rule = warmup_rules[i];
    if (!rule.depends_on.empty() || !rule.async_candidate_resolver) continue;
    if (!ValidateWarmupRule(rule, i).ok()) continue;
    eligible.push_back(EligibleRecallRule{
        .rule_index = i,
        .rule_id = EffectiveWarmupRuleId(rule, i),
    });
  }
  if (eligible.empty()) {
    co_return batch;
  }

  auto ctx = std::make_shared<AsyncCandidateResolverContext>(
      AsyncCandidateResolverContext{
          .decision_input = decision_input,
          .query_text = ExtractDecisionQueryText(decision_input),
          .state = state,
          .turn_id = std::string(turn_id),
      });

  std::vector<runtime::FanOutTask<RuleRecallOutcome>> tasks;
  tasks.reserve(eligible.size());
  for (const auto& item : eligible) {
    const ToolWarmupRule& rule = warmup_rules[item.rule_index];
    tasks.push_back([rule_id = item.rule_id,
                     resolver = rule.async_candidate_resolver,
                     timeout = rule.candidate_resolve_timeout,
                     ctx](CancelToken task_cancel)
                        -> asio::awaitable<absl::StatusOr<RuleRecallOutcome>> {
      co_return co_await ExecuteSingleRuleRecall(
          rule_id, std::move(resolver), timeout, ctx, std::move(task_cancel));
    });
  }

  runtime::FanOutOptions fan_opts;
  fan_opts.max_concurrency = 0;
  fan_opts.timeout = std::chrono::milliseconds::zero();
  fan_opts.fail_fast = false;

  auto outcomes = co_await runtime::FanOutGather<RuleRecallOutcome>(
      std::move(tasks), fan_opts, cancel);

  batch.records.reserve(eligible.size());
  for (std::size_t i = 0; i < eligible.size(); ++i) {
    if (!outcomes[i].ok()) {
      batch.records.push_back(CandidateRecallRecord{
          .rule_id = eligible[i].rule_id,
          .recalled_count = 0,
          .degraded = true,
          .latency_ms = 0.0,
          .status = std::move(outcomes[i].status()),
      });
      continue;
    }
    RuleRecallOutcome& item = *outcomes[i];
    if (!item.record.degraded && !item.candidates.empty()) {
      batch.recalled_by_rule.emplace(eligible[i].rule_index,
                                     std::move(item.candidates));
    }
    batch.records.push_back(std::move(item.record));
  }
  co_return batch;
}

}  // namespace agentflow::accelerator
