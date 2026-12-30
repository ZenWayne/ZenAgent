// agentflow/inference/openai/context_compactor.cc
#include "agentflow/inference/openai/context_compactor.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"

#include "agentflow/inference/openai/compaction_common.h"
#include "agentflow/inference/openai/compaction_summary.h"
#include "agentflow/inference/openai/message_map.h"
#include "agentflow/inference/openai/observation_masker.h"

namespace agentflow::openai {
namespace {

using json = nlohmann::json;
namespace ci = compaction_internal;

struct TurnBoundary {
  std::size_t msg_index = 0;
  bool is_human = true;
};

struct TurnScanResult {
  std::vector<TurnBoundary> boundaries;
  std::vector<std::size_t> human_turn_starts;
  std::size_t isolated_synthetic_turns = 0;
};

// Identifies safe turn boundaries (user message with no open tool_calls) and
// classifies each as human vs synthetic machine event.
TurnScanResult ScanTurnBoundaries(const std::vector<json>& body,
                                  std::size_t scan_start,
                                  const ContextCompactionConfig& config) {
  TurnScanResult scan;
  std::unordered_set<std::string_view> open_calls;
  for (std::size_t i = scan_start; i < body.size(); ++i) {
    const std::string_view role = ci::RoleOf(body[i]);
    if (role == "user" && open_calls.empty()) {
      scan.boundaries.push_back({i, !ci::IsSyntheticUserMessage(body[i], config)});
    } else if (role == "assistant") {
      if (const json* calls = ci::JsonArrayPtr(body[i], "tool_calls")) {
        for (const auto& c : *calls) {
          if (auto id = ci::JsonStringView(c, "id"); id && !id->empty()) {
            open_calls.insert(*id);
          }
        }
      }
    } else if (role == "tool") {
      if (auto id = ci::JsonStringView(body[i], "tool_call_id")) {
        open_calls.erase(*id);
      }
    }
  }
  if (scan.boundaries.empty() || scan.boundaries[0].msg_index != scan_start) {
    const bool first_is_human =
        ci::RoleOf(body[scan_start]) != "user" ||
        !ci::IsSyntheticUserMessage(body[scan_start], config);
    scan.boundaries.insert(scan.boundaries.begin(), {scan_start, first_is_human});
  }
  for (const auto& tb : scan.boundaries) {
    if (tb.is_human) scan.human_turn_starts.push_back(tb.msg_index);
    else ++scan.isolated_synthetic_turns;
  }
  return scan;
}

struct SplitDecision {
  std::size_t split_index = 0;
  std::size_t preserved_turns = 0;
  bool should_compact = false;
};

SplitDecision ComputeStage2Split(const TurnScanResult& turns,
                                 std::size_t body_size, std::size_t scan_start,
                                 long long effective_after_stage1,
                                 const ContextCompactionConfig& config) {
  const std::size_t k = config.keep_recent_turns;
  SplitDecision decision;
  if (k == 0) {
    decision = {body_size, 0, true};
  } else if (turns.human_turn_starts.size() > k) {
    decision = {turns.human_turn_starts[turns.human_turn_starts.size() - k], k,
                true};
  } else if (!turns.human_turn_starts.empty() &&
             turns.human_turn_starts[0] > scan_start) {
    // Compact leading synthetic events preceding the oldest human turn.
    decision = {turns.human_turn_starts[0], turns.human_turn_starts.size(), true};
  } else if ((turns.human_turn_starts.empty() ||
              effective_after_stage1 >= config.max_context_tokens) &&
             turns.boundaries.size() > k) {
    // Pure synthetic session fallback or hard-cap overflow safety valve.
    decision = {turns.boundaries[turns.boundaries.size() - k].msg_index, k, true};
  }
  if (decision.split_index <= scan_start) decision.should_compact = false;
  return decision;
}

std::vector<json> PrependOptionalSystem(bool has_system, const json* system_msg,
                                        std::vector<json>&& non_system) {
  std::vector<json> out;
  out.reserve((has_system ? 1 : 0) + non_system.size());
  if (has_system) out.push_back(*system_msg);
  for (auto& m : non_system) out.push_back(std::move(m));
  return out;
}

}  // namespace

absl::StatusOr<CompactionResult> CompactContext(
    const std::vector<json>& messages, const ContextCompactionConfig& config,
    const HistoryArchiveCallback& archive_cb,
    const SummaryGenerator& summary_gen,
    std::optional<long long> observed_prompt_tokens) {
  CompactionResult result;
  result.estimated_tokens_before = EstimateHistoryTokens(messages);
  result.estimated_tokens_after = result.estimated_tokens_before;
  result.messages = messages;

  const long long effective_tokens =
      observed_prompt_tokens.has_value()
          ? std::max(result.estimated_tokens_before, *observed_prompt_tokens)
          : result.estimated_tokens_before;
  if (!ShouldTriggerSoftCompaction(effective_tokens, config)) return result;

  const bool has_system = !messages.empty() && ci::RoleOf(messages[0]) == "system";
  const std::size_t body_start = has_system ? 1 : 0;
  if (body_start >= messages.size()) return result;

  std::vector<json> body(
      messages.begin() + static_cast<std::ptrdiff_t>(body_start),
      messages.end());
  RepairToolCallPairing(&body);

  const std::size_t scan_start =
      (!body.empty() && ci::IsCompactionSummaryMessage(body[0])) ? 1 : 0;
  if (scan_start >= body.size()) return result;

  // Stage 1: Observation Masking & duplicate read folding (moves replaced raw
  // payloads into mask_outcome.original_contents for on-demand Stage 2 restore).
  ci::MaskingOutcome mask_outcome =
      ci::ApplyObservationMasking(&body, scan_start, config);

  const TurnScanResult turns = ScanTurnBoundaries(body, scan_start, config);
  result.isolated_synthetic_turns = turns.isolated_synthetic_turns;

  auto finalize_stage1_only = [&]() -> absl::StatusOr<CompactionResult> {
    if (mask_outcome.masked_count == 0) return result;
    if (auto status = ValidateForkableHistory(body); !status.ok()) return status;
    result.compacted = true;
    result.compacted_message_count = 0;
    result.preserved_recent_turns = turns.human_turn_starts.empty()
                                        ? turns.boundaries.size()
                                        : turns.human_turn_starts.size();
    result.masked_tool_messages = mask_outcome.masked_count;
    result.masked_tokens_saved = mask_outcome.tokens_saved;
    result.messages = PrependOptionalSystem(
        has_system, has_system ? &messages[0] : nullptr, std::move(body));
    result.estimated_tokens_after = EstimateHistoryTokens(result.messages);
    return result;
  };

  long long effective_after_stage1 = effective_tokens;
  if (mask_outcome.masked_count > 0) {
    const long long estimated_after_s1 =
        (has_system ? EstimateMessageTokens(messages[0]) : 0) +
        EstimateHistoryTokens(body);
    effective_after_stage1 =
        observed_prompt_tokens.has_value()
            ? std::max(estimated_after_s1,
                       std::max<long long>(0, *observed_prompt_tokens -
                                                  mask_outcome.tokens_saved))
            : estimated_after_s1;
  }
  if (!ShouldTriggerSoftCompaction(effective_after_stage1, config)) {
    return finalize_stage1_only();
  }

  const SplitDecision split = ComputeStage2Split(
      turns, body.size(), scan_start, effective_after_stage1, config);
  if (!split.should_compact) return finalize_stage1_only();

  std::vector<json> recent(
      body.begin() + static_cast<std::ptrdiff_t>(split.split_index), body.end());
  // Validate recent slice BEFORE invoking caller side-effect archive callback.
  if (auto status = ValidateForkableHistory(recent); !status.ok()) return status;

  std::vector<json> archived(
      body.begin(),
      body.begin() + static_cast<std::ptrdiff_t>(split.split_index));
  for (ci::MaskedOriginalContent& orig : mask_outcome.original_contents) {
    if (orig.msg_index < split.split_index) {
      archived[orig.msg_index]["content"] = std::move(orig.original_content);
    }
  }

  std::string archive_ref = archive_cb ? archive_cb(archived) : std::string();

  std::string summary;
  std::size_t preserved_user_messages = 0;
  long long preserved_user_tokens = 0;
  if (summary_gen) {
    summary = summary_gen(archived, config.key_constraints, archive_ref);
    if (!summary.empty() && !absl::StartsWith(summary, ci::kSummaryHeader)) {
      summary = absl::StrCat(ci::kSummaryHeader, "\n", summary);
    }
  }
  if (summary.empty()) {
    ci::StructuredSummaryOutput summary_out =
        ci::BuildStructuredCompactionSummaryWithStats(
            archived, config, archive_ref, body_start,
            body_start + split.split_index);
    summary = std::move(summary_out.summary);
    preserved_user_messages = summary_out.preserved_user_messages;
    preserved_user_tokens = summary_out.preserved_user_tokens;
  }

  std::vector<json> new_non_system;
  new_non_system.reserve(1 + recent.size());
  new_non_system.push_back(json{{"role", "user"}, {"content", std::move(summary)}});
  for (auto& m : recent) new_non_system.push_back(std::move(m));
  if (auto status = ValidateForkableHistory(new_non_system); !status.ok()) {
    return status;
  }

  result.compacted = true;
  result.compacted_message_count = archived.size();
  result.preserved_recent_turns = split.preserved_turns;
  result.masked_tool_messages = mask_outcome.masked_count;
  result.masked_tokens_saved = mask_outcome.tokens_saved;
  result.preserved_user_messages = preserved_user_messages;
  result.preserved_user_tokens = preserved_user_tokens;
  result.archive_ref = std::move(archive_ref);
  result.archived_messages = std::move(archived);
  result.messages = PrependOptionalSystem(
      has_system, has_system ? &messages[0] : nullptr, std::move(new_non_system));
  result.estimated_tokens_after = EstimateHistoryTokens(result.messages);
  return result;
}

}  // namespace agentflow::openai
