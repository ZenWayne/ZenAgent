// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/accelerator/warmup_candidate_recall.cc
#include "agentflow/accelerator/warmup_candidate_recall.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <iterator>
#include <memory>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include <asio/error_code.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <nlohmann/json.hpp>

#include "agentflow/accelerator/model_route_evaluator.h"
#include "agentflow/accelerator/warmup_candidates.h"
#include "agentflow/core/json_text.h"
#include "agentflow/observability/json_log.h"
#include "agentflow/runtime/structured_concurrency.h"

namespace agentflow::accelerator {
namespace {

using json = nlohmann::json;

struct RuleRecallOutcome {
  CandidateRecallRecord record;
  std::vector<WarmupCandidate> candidates;
};

struct EligibleRecallTask {
  std::size_t rule_index = 0;
  std::string rule_id;
  std::chrono::milliseconds timeout{0};
  AsyncCandidateResolver resolver;
};

bool HasMcpErrorFlag(const json& obj) {
  if (!obj.is_object()) return false;
  for (const char* key : {"isError", "is_error"}) {
    if (JsonBool(obj, key)) return true;
  }
  if (const json* err = JsonField(obj, "error")) {
    if ((err->is_string() && !err->get_ref<const std::string&>().empty()) ||
        (err->is_boolean() && err->get<bool>()) ||
        (err->is_object() && !err->empty())) {
      return true;
    }
  }
  return false;
}

// Unwraps standard MCP JSON envelopes (`structuredContent` / `content[].text`)
// up to a bounded depth. Returns an error status if an MCP error envelope is
// encountered or embedded text is invalid JSON.
absl::StatusOr<json> UnwrapMcpCandidatePayload(const json& node, int depth) {
  constexpr int kMaxDepth = 3;
  if (HasMcpErrorFlag(node)) {
    return absl::InternalError("tool candidate source returned MCP error");
  }
  if (depth >= kMaxDepth || !node.is_object()) {
    return node;
  }
  if (const json* sc = JsonField(node, "structuredContent")) {
    if (sc->is_object() || sc->is_array()) {
      return UnwrapMcpCandidatePayload(*sc, depth + 1);
    }
  }
  if (const json* content_arr = JsonArrayPtr(node, "content")) {
    for (const auto& item : *content_arr) {
      if (!item.is_object()) continue;
      const std::string_view type = JsonStringView(item, "type");
      if (!type.empty() && type != "text") continue;
      const std::string_view text = JsonStringView(item, "text");
      if (text.empty()) continue;
      json inner = json::parse(text, nullptr, false);
      if (inner.is_discarded()) {
        return absl::InvalidArgumentError(
            "tool candidate MCP content text is not valid JSON");
      }
      return UnwrapMcpCandidatePayload(inner, depth + 1);
    }
  }
  return node;
}

absl::StatusOr<std::string> BuildToolCandidateArgs(
    const ToolCandidateSource& src, std::string_view query_text) {
  json args = json::object();
  if (!src.extra_args_json.empty()) {
    args = json::parse(src.extra_args_json, nullptr, false);
    if (args.is_discarded() || !args.is_object()) {
      return absl::InvalidArgumentError(
          "tool_candidate_source extra_args_json must be a JSON object");
    }
  }
  if (!src.query_arg.empty()) {
    args[src.query_arg] = std::string(query_text);
  }
  if (!src.limit_arg.empty() && src.top_k > 0) {
    args[src.limit_arg] = src.top_k;
  }
  return DumpJsonLenient(args);
}

AsyncCandidateResolver MakeToolCandidateResolver(
    std::string rule_id, ToolCandidateSource src,
    const CandidateRecallToolContext& tool_ctx) {
  const std::vector<std::shared_ptr<Tool>> extra_tools =
      tool_ctx.extra_tools ? *tool_ctx.extra_tools
                           : std::vector<std::shared_ptr<Tool>>{};
  std::shared_ptr<ToolRegistry> registry = tool_ctx.tool_registry;
  auto is_read_only = tool_ctx.is_read_only_tool;

  return [rule_id = std::move(rule_id), src = std::move(src),
          extra_tools = std::move(extra_tools), registry = std::move(registry),
          is_read_only = std::move(is_read_only)](
             const AsyncCandidateResolverContext& ctx,
             const CancelToken& cancel)
             -> asio::awaitable<absl::StatusOr<std::vector<WarmupCandidate>>> {
    if (src.tool_name.empty()) {
      co_return absl::InvalidArgumentError(
          "tool_candidate_source tool_name must not be empty");
    }
    if (absl::Status ro_status;
        !ValidateWarmupReadOnlyPolicy(is_read_only, src.tool_name,
                                      &ro_status)) {
      co_return ro_status;
    }
    std::shared_ptr<Tool> tool =
        ResolveWarmupTool(nullptr, extra_tools, registry, src.tool_name);
    if (!tool) {
      co_return absl::NotFoundError(absl::StrCat(
          "tool_candidate_source tool '", src.tool_name, "' not found"));
    }
    auto args_or = BuildToolCandidateArgs(src, ctx.query_text);
    if (!args_or.ok()) {
      co_return args_or.status();
    }
    const std::string call_id = absl::StrCat("recall_", rule_id);
    std::string raw_output =
        co_await tool->Invoke(*args_or, call_id, cancel);
    if (cancel.IsCancelled()) {
      co_return absl::CancelledError("tool candidate recall cancelled");
    }
    co_return ParseToolCandidateResponse(raw_output, src);
  };
}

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

absl::StatusOr<std::vector<WarmupCandidate>> ParseToolCandidateResponse(
    std::string_view raw_json, const ToolCandidateSource& source) {
  const json parsed = json::parse(raw_json, nullptr, false);
  if (parsed.is_discarded()) {
    return absl::InvalidArgumentError(
        "tool candidate response is not valid JSON");
  }

  auto unwrapped_or = UnwrapMcpCandidatePayload(parsed, /*depth=*/0);
  if (!unwrapped_or.ok()) {
    return unwrapped_or.status();
  }
  const json& payload = *unwrapped_or;

  const json* arr = nullptr;
  if (payload.is_array()) {
    arr = &payload;
  } else if (payload.is_object()) {
    if (source.candidates_field.empty()) {
      return absl::InvalidArgumentError(
          "tool_candidate_source candidates_field is empty for object payload");
    }
    arr = JsonArrayPtr(payload, source.candidates_field);
  }
  if (arr == nullptr) {
    return absl::InvalidArgumentError(
        absl::StrCat("tool candidate payload missing array field '",
                     source.candidates_field, "'"));
  }

  std::vector<WarmupCandidate> out;
  const std::size_t cap =
      source.top_k > 0 ? std::min(arr->size(), source.top_k) : arr->size();
  out.reserve(cap);

  for (const auto& elem : *arr) {
    if (source.top_k > 0 && out.size() >= source.top_k) break;
    if (elem.is_string()) {
      const std::string& key = elem.get_ref<const std::string&>();
      if (key.empty()) continue;
      WarmupCandidate c;
      c.key = key;
      c.description = key;
      if (!source.args_key_param.empty()) {
        c.args_json = DumpJsonLenient(json{{source.args_key_param, key}});
      }
      out.push_back(std::move(c));
    } else if (elem.is_object()) {
      const std::string_view key = JsonStringView(elem, source.key_field);
      if (key.empty()) continue;
      WarmupCandidate c;
      c.key = std::string(key);
      const std::string_view desc =
          source.description_field.empty()
              ? std::string_view{}
              : JsonStringView(elem, source.description_field);
      c.description = desc.empty() ? c.key : std::string(desc);
      if (!source.metadata_field.empty()) {
        const std::string_view meta =
            JsonStringView(elem, source.metadata_field);
        if (!meta.empty()) c.metadata = std::string(meta);
      }
      if (!source.args_field.empty()) {
        if (const json* args_obj = JsonObjectPtr(elem, source.args_field)) {
          c.args_json = DumpJsonLenient(*args_obj);
        }
      }
      if (c.args_json.empty() && !source.args_key_param.empty()) {
        c.args_json = DumpJsonLenient(json{{source.args_key_param, c.key}});
      }
      out.push_back(std::move(c));
    }
  }
  return out;
}

asio::awaitable<CandidateRecallBatchResult> RecallAsyncCandidates(
    const std::vector<ToolWarmupRule>& warmup_rules,
    const DecisionInput& decision_input, const State* state,
    std::string_view turn_id, const CancelToken& cancel,
    const CandidateRecallToolContext& tool_ctx) {
  CandidateRecallBatchResult batch;
  std::string query_text = ExtractDecisionQueryText(decision_input);

  std::vector<EligibleRecallTask> eligible;
  eligible.reserve(warmup_rules.size());
  for (std::size_t i = 0; i < warmup_rules.size(); ++i) {
    const ToolWarmupRule& rule = warmup_rules[i];
    if (!rule.depends_on.empty()) continue;
    if (!ValidateWarmupRule(rule, i).ok()) continue;

    const std::string qid = EffectiveWarmupRuleId(rule, i);
    if (rule.tool_candidate_source.has_value() && !query_text.empty()) {
      eligible.push_back(EligibleRecallTask{
          .rule_index = i,
          .rule_id = qid,
          .timeout = rule.candidate_resolve_timeout,
          .resolver = MakeToolCandidateResolver(
              qid, *rule.tool_candidate_source, tool_ctx),
      });
    }
    if (rule.async_candidate_resolver) {
      eligible.push_back(EligibleRecallTask{
          .rule_index = i,
          .rule_id = qid,
          .timeout = rule.candidate_resolve_timeout,
          .resolver = rule.async_candidate_resolver,
      });
    }
  }
  if (eligible.empty()) {
    co_return batch;
  }

  auto ctx = std::make_shared<AsyncCandidateResolverContext>(
      AsyncCandidateResolverContext{
          .decision_input = decision_input,
          .query_text = std::move(query_text),
          .state = state,
          .turn_id = std::string(turn_id),
      });

  std::vector<runtime::FanOutTask<RuleRecallOutcome>> tasks;
  tasks.reserve(eligible.size());
  for (auto& item : eligible) {
    tasks.push_back([rule_id = item.rule_id, resolver = std::move(item.resolver),
                     timeout = item.timeout, ctx](CancelToken task_cancel)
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
      auto& dest = batch.recalled_by_rule[eligible[i].rule_index];
      dest.insert(dest.end(), std::make_move_iterator(item.candidates.begin()),
                  std::make_move_iterator(item.candidates.end()));
    }
    batch.records.push_back(std::move(item.record));
  }
  co_return batch;
}

}  // namespace agentflow::accelerator
