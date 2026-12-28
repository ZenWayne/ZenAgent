// agentflow/inference/openai/context_compactor.h
//
// Soft-threshold context compaction primitive (MiniMax Code 0.6 L_max strategy).
// Preserves the leading system prompt verbatim for Prefix KV Cache stability,
// summarizes earlier turns with key constraints and optional raw-history
// archiving, and preserves the most recent k turns while guaranteeing
// ValidateForkableHistory invariants (no dangling tool_calls or orphan tools).
#ifndef AGENTFLOW_INFERENCE_OPENAI_CONTEXT_COMPACTOR_H_
#define AGENTFLOW_INFERENCE_OPENAI_CONTEXT_COMPACTOR_H_

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/statusor.h"
#include <nlohmann/json.hpp>

namespace agentflow::openai {

struct ContextCompactionConfig {
  // Maximum context window of the target model in tokens (L_max).
  // 0 disables soft-threshold compaction.
  long long max_context_tokens = 0;

  // Soft threshold ratio relative to max_context_tokens (default 0.6 L_max).
  double soft_threshold_ratio = 0.6;

  // Number of most recent conversation turns (each turn starting at a safe
  // `user` message boundary with no open tool_calls) to keep verbatim.
  std::size_t keep_recent_turns = 4;

  // Maximum UTF-8 byte length for a single archived message snippet in the
  // default deterministic structured summary.
  std::size_t max_snippet_chars = 240;

  // Key constraints/invariants that must always be retained in the compacted
  // summary block (e.g. user preferences, workspace rules, safety invariants).
  std::vector<std::string> key_constraints;

  // Enable KV-Cache-friendly stepwise Observation Masking (Stage 1) when
  // max_context_tokens > 0. Set to false to restore legacy turn-only behavior.
  bool enable_observation_masking = true;

  // Reverse-order token budget protecting the most recent tool outputs verbatim.
  long long protect_recent_tool_tokens = 32000;

  // Minimum number of most recent tool batches (an assistant message carrying
  // tool_calls plus its paired tool results) unconditionally protected verbatim.
  std::size_t protect_recent_tool_batches = 2;

  // Minimum cumulative reclaimable tokens from stale/superseded tool outputs
  // required before triggering a batch mask, preventing frequent small prefix
  // mutations that would invalidate Prompt / Prefix KV Cache.
  long long min_tool_prune_tokens = 16000;

  // Minimum UTF-8 byte length for a single tool message's string content to be
  // eligible for masking or duplicate-read folding. Shorter outputs stay raw.
  std::size_t min_maskable_tool_chars = 512;

  // Optional allowlist of read-only tool names eligible for duplicate-read
  // superseding. When empty, a built-in read-only tool matcher is used.
  std::vector<std::string> deduplicatable_read_tools;
};

// Called with the original messages being replaced by the summary so the host
// can persist raw history for on-demand retrieval. May return an optional
// archive reference ID/URI embedded into the structured summary.
using HistoryArchiveCallback = std::function<std::string(
    const std::vector<nlohmann::json>& archived_messages)>;

// Optional custom summarizer (e.g. LLM-backed). When unset or returning an
// empty string, BuildStructuredCompactionSummary() is used.
using SummaryGenerator = std::function<std::string(
    const std::vector<nlohmann::json>& compacted_messages,
    const std::vector<std::string>& key_constraints,
    std::string_view archive_ref)>;

struct CompactionResult {
  bool compacted = false;
  long long estimated_tokens_before = 0;
  long long estimated_tokens_after = 0;
  std::size_t compacted_message_count = 0;
  std::size_t preserved_recent_turns = 0;
  std::size_t masked_tool_messages = 0;
  long long masked_tokens_saved = 0;
  std::string archive_ref;
  std::vector<nlohmann::json> archived_messages;
  std::vector<nlohmann::json> messages;
};

// Fast, dependency-free token estimator for OpenAI wire messages.
long long EstimateMessageTokens(const nlohmann::json& message);
long long EstimateHistoryTokens(const std::vector<nlohmann::json>& messages);

// Computes the soft-threshold token count (0 when compaction is disabled).
long long SoftCompactionThreshold(const ContextCompactionConfig& config);

// Returns true when `current_tokens` meets or exceeds the configured soft
// threshold.
bool ShouldTriggerSoftCompaction(long long current_tokens,
                                 const ContextCompactionConfig& config);

// Builds a deterministic structured summary of `compacted_messages`, retaining
// `key_constraints` and optional `archive_ref`.
std::string BuildStructuredCompactionSummary(
    const std::vector<nlohmann::json>& compacted_messages,
    const std::vector<std::string>& key_constraints,
    std::string_view archive_ref = {}, std::size_t max_snippet_chars = 240);

// Performs soft-threshold context compaction on `messages`.
//
// - If compaction is disabled or neither `observed_prompt_tokens` nor the
//   estimated token count reaches the soft threshold, returns `compacted=false`
//   with `messages` unchanged.
// - Always keeps a leading `role=="system"` message untouched at index 0.
// - Never splits an assistant `tool_calls` batch from its `tool` results.
// - Guarantees the compacted non-system message sequence satisfies
//   ValidateForkableHistory().
absl::StatusOr<CompactionResult> CompactContext(
    const std::vector<nlohmann::json>& messages,
    const ContextCompactionConfig& config,
    const HistoryArchiveCallback& archive_cb = nullptr,
    const SummaryGenerator& summary_gen = nullptr,
    std::optional<long long> observed_prompt_tokens = std::nullopt);

}  // namespace agentflow::openai
#endif  // AGENTFLOW_INFERENCE_OPENAI_CONTEXT_COMPACTOR_H_
