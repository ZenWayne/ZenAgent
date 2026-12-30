// agentflow/inference/openai/compaction_summary.cc
#include "agentflow/inference/openai/compaction_summary.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"

#include "agentflow/inference/openai/compaction_common.h"

namespace agentflow::openai {

using json = nlohmann::json;

namespace compaction_internal {
namespace {

constexpr std::string_view kPreservedUsersMarker =
    "\nPreserved User Messages:\n";
constexpr std::string_view kUserBlockStartPrefix = "<<USER bytes=";
constexpr std::string_view kUserBlockStartSuffix = ">>\n";
constexpr std::string_view kUserBlockEnd = "\n<</USER>>";
constexpr std::string_view kDigestMarker = "\nHistory Digest:\n";
constexpr std::string_view kDigestMarkerBare = "History Digest:\n";

struct PriorSummaryParts {
  std::vector<std::string> preserved_users;
  std::string digest_lines;
  bool has_structured_sections = false;
};

// Parses preserved verbatim user messages and prior digest lines from an
// existing compaction summary without being confused by user text that happens
// to contain section headers or delimiter strings.
PriorSummaryParts ParsePriorSummary(std::string_view summary_text) {
  PriorSummaryParts parts;
  std::size_t digest_search_start = 0;

  const std::size_t preserved_pos = summary_text.find(kPreservedUsersMarker);
  if (preserved_pos != std::string_view::npos) {
    parts.has_structured_sections = true;
    std::size_t cursor = preserved_pos + kPreservedUsersMarker.size();
    while (cursor < summary_text.size()) {
      const std::string_view rest = summary_text.substr(cursor);
      if (!absl::StartsWith(rest, kUserBlockStartPrefix)) break;

      const std::size_t len_start = cursor + kUserBlockStartPrefix.size();
      const std::size_t suffix_pos =
          summary_text.find(kUserBlockStartSuffix, len_start);
      if (suffix_pos == std::string_view::npos) break;

      std::size_t byte_len = 0;
      const char* first = summary_text.data() + len_start;
      const char* last = summary_text.data() + suffix_pos;
      const auto [ptr, ec] = std::from_chars(first, last, byte_len);
      if (ec != std::errc() || ptr != last) break;

      const std::size_t payload_start =
          suffix_pos + kUserBlockStartSuffix.size();
      if (byte_len > summary_text.size() - payload_start) break;

      const std::size_t end_marker_pos = payload_start + byte_len;
      if (!absl::StartsWith(summary_text.substr(end_marker_pos),
                            kUserBlockEnd)) {
        break;
      }

      parts.preserved_users.emplace_back(
          summary_text.substr(payload_start, byte_len));
      cursor = end_marker_pos + kUserBlockEnd.size();
      if (cursor < summary_text.size() && summary_text[cursor] == '\n') {
        ++cursor;
      }
    }
    digest_search_start = cursor;
  }

  const std::string_view tail = summary_text.substr(digest_search_start);
  if (absl::StartsWith(tail, kDigestMarkerBare)) {
    parts.has_structured_sections = true;
    parts.digest_lines = std::string(tail.substr(kDigestMarkerBare.size()));
    return parts;
  }
  if (tail == "History Digest:") {
    parts.has_structured_sections = true;
    return parts;
  }
  if (const std::size_t pos = summary_text.find(kDigestMarker, digest_search_start);
      pos != std::string_view::npos) {
    parts.has_structured_sections = true;
    parts.digest_lines =
        std::string(summary_text.substr(pos + kDigestMarker.size()));
    return parts;
  }
  constexpr std::string_view kDigestHeaderWithLeadingNl = "\nHistory Digest:";
  const std::size_t end_pos =
      summary_text.find(kDigestHeaderWithLeadingNl, digest_search_start);
  if (end_pos != std::string_view::npos &&
      end_pos + kDigestHeaderWithLeadingNl.size() == summary_text.size()) {
    parts.has_structured_sections = true;
  }
  return parts;
}

}  // namespace

StructuredSummaryOutput BuildStructuredCompactionSummaryWithStats(
    const std::vector<json>& compacted_messages,
    const ContextCompactionConfig& config, std::string_view archive_ref,
    std::size_t omitted_start_index, std::size_t omitted_end_index) {
  StructuredSummaryOutput res;

  struct UserCandidate {
    std::string text;
    bool is_from_prior = false;
    std::size_t source_msg_index = 0;
    bool preserved = false;
  };

  std::vector<UserCandidate> user_candidates;
  std::unordered_map<std::size_t, PriorSummaryParts> prior_parts_by_index;
  std::size_t human_user_count = 0;
  std::size_t synthetic_event_count = 0;
  std::size_t assistant_count = 0;
  std::size_t tool_call_count = 0;
  std::size_t tool_result_count = 0;

  for (std::size_t i = 0; i < compacted_messages.size(); ++i) {
    const auto& m = compacted_messages[i];
    const std::string_view role = RoleOf(m);
    if (role == "user") {
      if (IsCompactionSummaryMessage(m)) {
        PriorSummaryParts parts = ParsePriorSummary(ExtractReadableContent(m));
        for (const auto& prev_u : parts.preserved_users) {
          if (!prev_u.empty()) {
            user_candidates.push_back(
                UserCandidate{prev_u, /*is_from_prior=*/true, i, false});
          }
        }
        prior_parts_by_index.emplace(i, std::move(parts));
      } else if (IsSyntheticUserMessage(m, config)) {
        ++synthetic_event_count;
      } else {
        ++human_user_count;
        const std::string text = ExtractReadableContent(m);
        if (!text.empty()) {
          user_candidates.push_back(
              UserCandidate{text, /*is_from_prior=*/false, i, false});
        }
      }
    } else if (role == "assistant") {
      ++assistant_count;
      if (const json* calls = JsonArrayPtr(m, "tool_calls")) {
        tool_call_count += calls->size();
      }
    } else if (role == "tool") {
      ++tool_result_count;
    }
  }

  // Cap verbatim preservation budget at half of SoftCompactionThreshold.
  long long effective_preserve_budget = config.preserve_user_message_tokens;
  const long long soft_threshold = SoftCompactionThreshold(config);
  if (effective_preserve_budget > 0 && soft_threshold > 0) {
    effective_preserve_budget =
        std::min(effective_preserve_budget, soft_threshold / 2);
  }

  std::unordered_set<std::size_t> preserved_msg_indices;
  if (effective_preserve_budget > 0) {
    long long used_tokens = 0;
    for (std::size_t idx = user_candidates.size(); idx > 0; --idx) {
      auto& cand = user_candidates[idx - 1];
      const long long tok = EstimateTextTokens(cand.text);
      if (used_tokens + tok <= effective_preserve_budget) {
        cand.preserved = true;
        used_tokens += tok;
        ++res.preserved_user_messages;
        if (!cand.is_from_prior) {
          preserved_msg_indices.insert(cand.source_msg_index);
        }
      }
    }
    res.preserved_user_tokens = used_tokens;
  }

  const std::size_t effective_end =
      (omitted_end_index > omitted_start_index)
          ? omitted_end_index
          : (omitted_start_index + compacted_messages.size());

  std::string out(kSummaryHeader);
  absl::StrAppend(&out, "\nCompacted Messages: ", compacted_messages.size());
  absl::StrAppend(&out, "\nOmitted Range: [", omitted_start_index, "..",
                  effective_end, ") (user=", human_user_count,
                  ", events=", synthetic_event_count,
                  ", asst=", assistant_count, ", calls=", tool_call_count,
                  ", results=", tool_result_count, "); ");
  if (!archive_ref.empty()) {
    absl::StrAppend(&out, "retrieve via Archive Ref.");
    absl::StrAppend(&out, "\nArchive Ref: ", archive_ref);
  } else {
    absl::StrAppend(&out, "omitted from active context.");
  }

  if (!config.key_constraints.empty()) {
    absl::StrAppend(&out, "\nKey Constraints:");
    for (const auto& constraint : config.key_constraints) {
      if (constraint.empty()) continue;
      absl::StrAppend(&out, "\n- ", constraint);
    }
  }

  if (res.preserved_user_messages > 0) {
    absl::StrAppend(&out, kPreservedUsersMarker);
    for (const auto& cand : user_candidates) {
      if (!cand.preserved) continue;
      absl::StrAppend(&out, kUserBlockStartPrefix, cand.text.size(),
                      kUserBlockStartSuffix, cand.text, kUserBlockEnd, "\n");
    }
    absl::StrAppend(&out, "History Digest:");
  } else {
    absl::StrAppend(&out, "\nHistory Digest:");
  }

  // Any prior preserved user messages that aged out of the token budget are
  // gracefully downgraded to snippets rather than silently dropped.
  for (const auto& cand : user_candidates) {
    if (cand.is_from_prior && !cand.preserved) {
      if (const std::string s = Snippet(cand.text, config.max_snippet_chars);
          !s.empty()) {
        absl::StrAppend(&out, "\n- User: ", s);
      }
    }
  }

  for (std::size_t i = 0; i < compacted_messages.size(); ++i) {
    const auto& m = compacted_messages[i];
    const std::string_view role = RoleOf(m);
    const std::string text = ExtractReadableContent(m);

    if (role == "user") {
      if (IsCompactionSummaryMessage(m)) {
        const auto it = prior_parts_by_index.find(i);
        const bool has_structured =
            it != prior_parts_by_index.end() &&
            it->second.has_structured_sections;
        const std::string_view prior =
            (it != prior_parts_by_index.end())
                ? std::string_view(it->second.digest_lines)
                : std::string_view{};
        if (!prior.empty()) {
          absl::StrAppend(&out, "\n", prior);
        } else if (!has_structured && text.size() > kSummaryHeader.size()) {
          if (const std::string fallback = Snippet(
                  std::string_view(text).substr(kSummaryHeader.size()),
                  config.max_snippet_chars);
              !fallback.empty()) {
            absl::StrAppend(&out, "\n- PriorSummary: ", fallback);
          }
        }
        continue;
      }
      if (IsSyntheticUserMessage(m, config)) {
        if (const std::string s = Snippet(text, config.max_snippet_chars);
            !s.empty()) {
          absl::StrAppend(&out, "\n- Event: ", s);
        }
        continue;
      }
      if (preserved_msg_indices.contains(i)) continue;
      if (const std::string s = Snippet(text, config.max_snippet_chars);
          !s.empty()) {
        absl::StrAppend(&out, "\n- User: ", s);
      }
      continue;
    }

    if (role == "assistant") {
      if (const std::string s = Snippet(text, config.max_snippet_chars);
          !s.empty()) {
        absl::StrAppend(&out, "\n- Assistant: ", s);
      }
      if (const json* calls = JsonArrayPtr(m, "tool_calls")) {
        const std::size_t args_limit =
            config.max_snippet_chars == 0
                ? 0
                : std::max<std::size_t>(1, config.max_snippet_chars / 2);
        for (const auto& call : *calls) {
          if (!call.is_object()) continue;
          std::string_view fn_name = "unknown";
          std::string fn_args;
          if (const json* fn = JsonObjectPtr(call, "function")) {
            if (auto name = JsonStringView(*fn, "name")) fn_name = *name;
            if (auto args = JsonStringView(*fn, "arguments")) {
              fn_args = Snippet(*args, args_limit);
            }
          }
          absl::StrAppend(&out, "\n- ToolCall(", fn_name, "): ", fn_args);
        }
      }
      continue;
    }

    if (role == "tool") {
      const std::string_view call_id =
          JsonStringView(m, "tool_call_id").value_or(std::string_view{});
      const std::string s = Snippet(text, config.max_snippet_chars);
      absl::StrAppend(&out, "\n- ToolResult");
      if (!call_id.empty()) absl::StrAppend(&out, "[", call_id, "]");
      absl::StrAppend(&out, ": ", s);
    }
  }
  res.summary = std::move(out);
  return res;
}

}  // namespace compaction_internal

std::string BuildStructuredCompactionSummaryWithConfig(
    const std::vector<json>& compacted_messages,
    const ContextCompactionConfig& config, std::string_view archive_ref,
    std::size_t omitted_start_index, std::size_t omitted_end_index) {
  return compaction_internal::BuildStructuredCompactionSummaryWithStats(
             compacted_messages, config, archive_ref, omitted_start_index,
             omitted_end_index)
      .summary;
}

std::string BuildStructuredCompactionSummary(
    const std::vector<json>& compacted_messages,
    const std::vector<std::string>& key_constraints,
    std::string_view archive_ref, std::size_t max_snippet_chars) {
  ContextCompactionConfig cfg;
  cfg.key_constraints = key_constraints;
  cfg.max_snippet_chars = max_snippet_chars;
  return BuildStructuredCompactionSummaryWithConfig(compacted_messages, cfg,
                                                    archive_ref);
}

}  // namespace agentflow::openai
