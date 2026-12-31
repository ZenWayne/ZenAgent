// agentflow/accelerator/pre_turn_accelerator.cc
#include "agentflow/accelerator/pre_turn_accelerator.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <unordered_map>
#include <utility>

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"

#include "agentflow/accelerator/model_route_evaluator.h"
#include "agentflow/accelerator/warmup_candidate_recall.h"
#include "agentflow/accelerator/warmup_candidates.h"
#include "agentflow/accelerator/warmup_executor.h"
#include "agentflow/accelerator/warmup_planner.h"
#include "agentflow/runtime/session_mailbox.h"

namespace agentflow::accelerator {
namespace {

// OpenAI /v1/chat/completions enforces a 40-char ceiling on tool_call_id.
constexpr std::size_t kMaxSyntheticCallIdLen = 40;

bool HasValidDecisionInput(const DecisionInput& input) {
  if (input.is_raw_json) return !input.raw_json.empty();
  if (input.parts.empty()) return false;
  if (input.parts.size() == 1 &&
      input.parts[0].kind == DecisionInputPart::Kind::kText) {
    return !input.parts[0].text.empty();
  }
  return true;
}

bool InputHasImage(const DecisionInput& input) {
  if (input.is_raw_json) return false;
  for (const auto& part : input.parts) {
    if (part.kind == DecisionInputPart::Kind::kInlineMedia ||
        part.kind == DecisionInputPart::Kind::kFileUri) {
      if (part.media_type == "image" ||
          absl::StartsWith(part.mime_type, "image/")) {
        return true;
      }
    }
  }
  return false;
}

std::string SanitizeTurnTag(std::string_view turn_id, std::size_t max_len) {
  std::string out;
  out.reserve(std::min(turn_id.size(), max_len));
  for (unsigned char c : turn_id) {
    if (out.size() >= max_len) break;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_') {
      out.push_back(static_cast<char>(c));
    }
  }
  return out;
}

struct AssembledDecisionRequest {
  DecisionRequest request;
  bool route_question_added = false;
  std::string route_question_id;
  PreparedWarmupBatch warmup_batch;
  bool should_eval = false;
};

struct DecisionBranchOutcome {
  AssembledDecisionRequest assembled;
  std::vector<CandidateRecallRecord> candidate_recalls;
  bool decision_invoked = false;
  DecisionResult decision_result;
};

AssembledDecisionRequest AssembleMergedDecisionRequest(
    const PreTurnAcceleratorConfig& config, const PreTurnRequest& request,
    const std::unordered_map<std::size_t, std::vector<WarmupCandidate>>*
        recalled_by_rule,
    DecisionResult* decision_result) {
  AssembledDecisionRequest assembled;
  assembled.request.input = request.decision_input;
  if (config.decision_timeout_override.has_value() &&
      *config.decision_timeout_override > std::chrono::milliseconds::zero()) {
    assembled.request.timeout_override = config.decision_timeout_override;
  }

  if (config.model_route_rule.has_value()) {
    const ModelRouteRule& rule = *config.model_route_rule;
    const bool locked_skip =
        rule.skip_when_user_locked && !request.user_locked_model.empty();
    if (!locked_skip && ValidateModelRouteRule(rule).ok()) {
      assembled.route_question_id = EffectiveModelRouteId(rule);
      assembled.request.questions.emplace(assembled.route_question_id,
                                          BuildModelRouteQuestion(rule));
      assembled.route_question_added = true;
    }
  }

  assembled.warmup_batch = PrepareWarmupRules(
      config.warmup_rules, request.state, &assembled.request, recalled_by_rule);

  const bool has_questions = !assembled.request.questions.empty();
  const bool valid_input = HasValidDecisionInput(request.decision_input);
  assembled.should_eval =
      config.decision_backend != nullptr && has_questions && valid_input;

  if (has_questions && !valid_input) {
    decision_result->degraded = true;
    decision_result->fallback_reason = DecisionFallbackReason::kInvalidRequest;
    decision_result->status =
        absl::InvalidArgumentError("pre-turn decision_input is empty");
  } else if (has_questions && !config.decision_backend) {
    decision_result->degraded = true;
    decision_result->fallback_reason = DecisionFallbackReason::kTransportError;
    decision_result->status =
        absl::UnavailableError("pre-turn decision backend not configured");
  }
  return assembled;
}

asio::awaitable<DecisionBranchOutcome> RunDecisionBranch(
    const PreTurnAcceleratorConfig& config, const PreTurnRequest& request,
    CancelToken branch_cancel) {
  DecisionBranchOutcome outcome;

  CandidateRecallBatchResult recall_batch;
  if (config.decision_backend != nullptr &&
      HasValidDecisionInput(request.decision_input)) {
    CandidateRecallToolContext tool_ctx;
    tool_ctx.extra_tools = &request.extra_tools;
    tool_ctx.tool_registry = request.tool_registry;
    tool_ctx.is_read_only_tool = config.is_read_only_tool;
    recall_batch = co_await RecallAsyncCandidates(
        config.warmup_rules, request.decision_input, request.state,
        request.turn_id, branch_cancel, tool_ctx);
    outcome.candidate_recalls = std::move(recall_batch.records);
  }

  if (branch_cancel.IsCancelled()) {
    outcome.decision_result.degraded = true;
    outcome.decision_result.fallback_reason =
        DecisionFallbackReason::kCancelled;
    outcome.decision_result.status =
        absl::CancelledError("pre-turn accelerator cancelled");
    co_return outcome;
  }

  outcome.assembled = AssembleMergedDecisionRequest(
      config, request, &recall_batch.recalled_by_rule,
      &outcome.decision_result);

  if (!outcome.assembled.should_eval) {
    co_return outcome;
  }

  outcome.decision_invoked = true;
  try {
    outcome.decision_result = co_await config.decision_backend->Evaluate(
        std::move(outcome.assembled.request), branch_cancel);
  } catch (const std::exception& e) {
    outcome.decision_result.degraded = true;
    outcome.decision_result.fallback_reason =
        DecisionFallbackReason::kTransportError;
    outcome.decision_result.status = absl::InternalError(
        absl::StrCat("decision backend threw exception: ", e.what()));
  } catch (...) {
    outcome.decision_result.degraded = true;
    outcome.decision_result.fallback_reason =
        DecisionFallbackReason::kTransportError;
    outcome.decision_result.status =
        absl::InternalError("decision backend threw unknown exception");
  }
  co_return outcome;
}

asio::awaitable<AssembledDecisionRequest> RunTurnStartFanOut(
    const PreTurnAcceleratorConfig& config, const PreTurnRequest& request,
    const CancelToken& cancel, PreTurnResult* result) {
  auto decision_task = [&config, &request](CancelToken task_cancel)
      -> asio::awaitable<DecisionBranchOutcome> {
    co_return co_await RunDecisionBranch(config, request,
                                         std::move(task_cancel));
  };

  auto attach_task = [resolver = request.attachment_resolver](
                         CancelToken task_cancel)
      -> asio::awaitable<absl::StatusOr<AttachmentResolveResult>> {
    try {
      co_return co_await resolver(task_cancel);
    } catch (const std::exception& e) {
      co_return absl::InternalError(
          absl::StrCat("attachment resolver threw exception: ", e.what()));
    } catch (...) {
      co_return absl::InternalError(
          "attachment resolver threw unknown exception");
    }
  };

  AssembledDecisionRequest assembled;
  if (static_cast<bool>(request.attachment_resolver)) {
    try {
      auto [branch_out, att_res] = co_await runtime::GatherTuple(
          cancel, std::move(decision_task), std::move(attach_task));
      assembled = std::move(branch_out.assembled);
      result->candidate_recalls = std::move(branch_out.candidate_recalls);
      result->decision_invoked = branch_out.decision_invoked;
      result->decision_result = std::move(branch_out.decision_result);
      result->attachment_result = std::move(att_res);
    } catch (const std::exception& e) {
      result->decision_result.degraded = true;
      result->decision_result.fallback_reason =
          DecisionFallbackReason::kCancelled;
      result->decision_result.status = absl::CancelledError(e.what());
      result->attachment_result = absl::CancelledError(e.what());
    } catch (...) {
      result->decision_result.degraded = true;
      result->decision_result.fallback_reason =
          DecisionFallbackReason::kCancelled;
      result->decision_result.status =
          absl::CancelledError("turn-start fan-out aborted");
      result->attachment_result =
          absl::CancelledError("turn-start fan-out aborted");
    }
  } else {
    DecisionBranchOutcome branch_out = co_await decision_task(cancel);
    assembled = std::move(branch_out.assembled);
    result->candidate_recalls = std::move(branch_out.candidate_recalls);
    result->decision_invoked = branch_out.decision_invoked;
    result->decision_result = std::move(branch_out.decision_result);
  }

  if (result->attachment_result.has_value() && result->attachment_result->ok() &&
      (*result->attachment_result)->has_image) {
    result->has_image = true;
  }
  co_return assembled;
}

}  // namespace

std::string_view ToString(WarmupStatus status) noexcept {
  switch (status) {
    case WarmupStatus::kExecutedAndInjected:
      return "executed_and_injected";
    case WarmupStatus::kExecutedWithoutConversation:
      return "executed_without_conversation";
    case WarmupStatus::kSkippedNotReadOnly:
      return "skipped_not_read_only";
    case WarmupStatus::kSkippedToolNotFound:
      return "skipped_tool_not_found";
    case WarmupStatus::kSkippedInvalidArgs:
      return "skipped_invalid_args";
    case WarmupStatus::kSkippedDuplicate:
      return "skipped_duplicate";
    case WarmupStatus::kSkippedInjectionUnsupported:
      return "skipped_injection_unsupported";
    case WarmupStatus::kExecutionFailed:
      return "execution_failed";
    case WarmupStatus::kExecutionTimedOut:
      return "execution_timed_out";
    case WarmupStatus::kExecutionCancelled:
      return "execution_cancelled";
    case WarmupStatus::kRejectedByValidator:
      return "rejected_by_validator";
    case WarmupStatus::kInjectionFailed:
      return "injection_failed";
  }
  return "unknown";
}

std::string PreTurnResult::FormatAmbiguousContextPrompt() const {
  return FormatAmbiguousResolutionsPrompt(ambiguous_resolutions);
}

SendOptions PreTurnResult::BuildSendOptions(std::string_view sticky_model,
                                            bool allow_tools) const {
  SendOptions opts;
  opts.allow_tools = allow_tools;
  if (!model_resolution.effective_model.empty() &&
      model_resolution.effective_model != sticky_model) {
    opts.model_override = model_resolution.effective_model;
  }
  return opts;
}

PreTurnAccelerator::PreTurnAccelerator(PreTurnAcceleratorConfig config)
    : config_(std::move(config)) {}

absl::Status PreTurnAccelerator::ValidateConfig(
    const PreTurnAcceleratorConfig& config) {
  if (config.decision_timeout_override.has_value() &&
      *config.decision_timeout_override <= std::chrono::milliseconds::zero()) {
    return absl::InvalidArgumentError(
        "decision_timeout_override must be positive when set");
  }
  if (config.warmup_timeout < std::chrono::milliseconds::zero()) {
    return absl::InvalidArgumentError("warmup_timeout must be non-negative");
  }
  return ValidatePreTurnRuleSet(config.model_route_rule, config.warmup_rules);
}

std::string PreTurnAccelerator::NextCallId(std::string_view turn_id,
                                           std::size_t index) {
  static std::atomic<std::uint64_t> global_seq{0};
  const std::uint64_t seq =
      global_seq.fetch_add(1, std::memory_order_relaxed) + 1;
  constexpr std::string_view kPrefix = "warmup_";
  const std::string suffix = absl::StrCat("_", seq, "_", index);

  if (kPrefix.size() + suffix.size() < kMaxSyntheticCallIdLen) {
    const std::size_t max_tag =
        kMaxSyntheticCallIdLen - kPrefix.size() - suffix.size();
    const std::string tag = SanitizeTurnTag(turn_id, max_tag);
    if (!tag.empty()) {
      return absl::StrCat(kPrefix, tag, suffix);
    }
  }

  std::string id = absl::StrCat("w", suffix);
  if (id.size() > kMaxSyntheticCallIdLen) {
    id.resize(kMaxSyntheticCallIdLen);
  }
  return id;
}

asio::awaitable<PreTurnResult> PreTurnAccelerator::Run(
    const PreTurnRequest& request, const CancelToken& cancel) const {
  const auto started = std::chrono::steady_clock::now();
  PreTurnResult result;

  const ModelCatalog kEmptyCatalog;
  const ModelCatalog& catalog =
      config_.model_catalog ? *config_.model_catalog : kEmptyCatalog;

  auto finalize_elapsed = [&]() {
    result.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
  };

  result.has_image = request.has_image || InputHasImage(request.decision_input);

  if (cancel.IsCancelled()) {
    result.decision_result.degraded = true;
    result.decision_result.fallback_reason = DecisionFallbackReason::kCancelled;
    result.decision_result.status =
        absl::CancelledError("pre-turn accelerator cancelled");
    result.model_resolution = ResolveEffectiveModel(
        catalog, request.user_locked_model, /*turn_model_override=*/"",
        request.default_model, result.has_image);
    finalize_elapsed();
    co_return result;
  }

  // Phase 0 + Phase 1: Concurrent Turn-Start Fan-Out (async candidate recall ->
  // merged DecisionBackend::Evaluate running concurrently with attachment
  // resolution).
  AssembledDecisionRequest assembled =
      co_await RunTurnStartFanOut(config_, request, cancel, &result);

  // Phase 2: ModelRouteRule + ModelCatalog Arbitration.
  if (assembled.route_question_added && result.decision_invoked &&
      !result.decision_result.degraded) {
    result.turn_model_override = EvaluateModelRouteRule(
        *config_.model_route_rule, assembled.route_question_id,
        result.decision_result, &result.route_applied);
  }
  result.model_resolution = ResolveEffectiveModel(
      catalog, request.user_locked_model, result.turn_model_override,
      request.default_model, result.has_image);

  // Phase 3: ToolWarmupRule Selection, Concurrent Execution & Injection.
  if (cancel.IsCancelled() || !result.decision_invoked ||
      result.decision_result.degraded ||
      assembled.warmup_batch.prepared_rules.empty()) {
    finalize_elapsed();
    co_return result;
  }

  std::vector<SelectedWarmup> selected;
  std::map<std::string, UniqueUpstreamHit> unique_hits;
  for (const auto& prepared : assembled.warmup_batch.prepared_rules) {
    SelectWarmupsForRule(config_.warmup_rules[prepared.rule_index], prepared,
                         result.decision_result, &selected, &unique_hits,
                         &result.ambiguous_resolutions);
  }
  for (const auto& [qid, hit] : unique_hits) {
    result.resolved_choices.emplace(qid, hit.candidate.key);
  }
  for (const auto& sel : selected) {
    if (config_.warmup_rules[sel.rule_index].action ==
        WarmupAction::kSelectOnly) {
      result.selected_candidates.push_back(SelectedCandidateRecord{
          .rule_id = sel.rule_id,
          .candidate = sel.candidate,
          .confidence = sel.confidence,
          .probability = sel.probability,
      });
    }
  }
  if (!result.ambiguous_resolutions.empty()) {
    result.ambiguous_context_prompt = result.FormatAmbiguousContextPrompt();
  }

  std::vector<PendingWarmup> pending = PlanPendingWarmups(
      config_.warmup_rules, assembled.warmup_batch.prepared_rules,
      assembled.warmup_batch.rules_with_dependents, selected, unique_hits);
  if (pending.empty()) {
    finalize_elapsed();
    co_return result;
  }

  std::vector<RunnableWarmup> runnable = FilterAndPrepareRunnableWarmups(
      config_, request, std::move(pending), &PreTurnAccelerator::NextCallId,
      &result.warmups);
  if (runnable.empty()) {
    finalize_elapsed();
    co_return result;
  }

  auto outcomes =
      co_await ExecuteWarmupTasks(config_, result.warmups, runnable, cancel);
  InjectAndNotifyWarmups(config_, request, runnable, &outcomes, cancel,
                         &result);

  finalize_elapsed();
  co_return result;
}

}  // namespace agentflow::accelerator
