// agentflow/inference/openai/context_compactor.cc
#include "agentflow/inference/openai/context_compactor.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

#include "agentflow/inference/openai/message_map.h"
#include "agentflow/observability/json_log.h"

namespace agentflow::openai {
namespace {

using json = nlohmann::json;

constexpr std::string_view kSummaryHeader = "[Compacted Conversation Summary]";

long long EstimateTextTokens(std::string_view text) {
  if (text.empty()) return 0;
  std::size_t ascii_bytes = 0;
  std::size_t non_ascii_bytes = 0;
  for (unsigned char c : text) {
    if (c < 0x80) {
      ++ascii_bytes;
    } else {
      ++non_ascii_bytes;
    }
  }
  // Approximate ~4 ASCII chars/token and ~2 UTF-8 bytes/token for CJK/multibyte
  // scripts so soft-threshold triggers work well across English and Chinese.
  const long long est = static_cast<long long>((ascii_bytes + 3) / 4 +
                                               (non_ascii_bytes + 1) / 2);
  return std::max<long long>(1, est);
}

std::string ExtractReadableContent(const json& message) {
  if (!message.is_object() || !message.contains("content")) return {};
  const auto& content = message["content"];
  if (content.is_string()) return content.get<std::string>();
  if (!content.is_array()) return {};

  std::string out;
  for (const auto& part : content) {
    if (!part.is_object()) continue;
    const std::string type =
        (part.contains("type") && part["type"].is_string())
            ? part["type"].get<std::string>()
            : std::string();
    if (type == "text" && part.contains("text") && part["text"].is_string()) {
      if (!out.empty()) out.push_back(' ');
      out.append(part["text"].get<std::string>());
    } else if (type == "image_ref" || type == "image_url") {
      if (!out.empty()) out.push_back(' ');
      out.append("[image]");
    }
  }
  return out;
}

std::string CollapseWhitespace(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  bool prev_space = false;
  for (unsigned char c : text) {
    if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
      if (!prev_space && !out.empty()) {
        out.push_back(' ');
      }
      prev_space = true;
    } else {
      out.push_back(static_cast<char>(c));
      prev_space = false;
    }
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

std::string Snippet(std::string_view text, std::size_t max_chars) {
  const std::string compact = CollapseWhitespace(text);
  if (compact.empty()) return {};
  if (max_chars == 0) return compact;
  return observability::TruncateUtf8(compact, max_chars);
}

std::string RoleOf(const json& message) {
  if (!message.is_object() || !message.contains("role") ||
      !message["role"].is_string()) {
    return {};
  }
  return message["role"].get<std::string>();
}

bool IsCompactionSummaryMessage(const json& message) {
  if (RoleOf(message) != "user") return false;
  const std::string text = ExtractReadableContent(message);
  return text.rfind(kSummaryHeader, 0) == 0;
}

// Extracts prior digest entries from an existing compaction summary so repeated
// compactions carry forward facts without nesting summary headers.
std::string ExtractPriorDigestLines(std::string_view summary_text) {
  constexpr std::string_view kDigestMarker = "\nHistory Digest:\n";
  const std::size_t pos = summary_text.find(kDigestMarker);
  if (pos == std::string_view::npos) return {};
  return std::string(summary_text.substr(pos + kDigestMarker.size()));
}

}  // namespace

long long EstimateMessageTokens(const json& message) {
  if (!message.is_object()) return 0;
  // Base per-message framing overhead (role + structural tokens).
  long long total = 4;

  if (message.contains("content")) {
    const auto& content = message["content"];
    if (content.is_string()) {
      total += EstimateTextTokens(content.get_ref<const std::string&>());
    } else if (content.is_array()) {
      for (const auto& part : content) {
        if (!part.is_object()) continue;
        if (part.contains("text") && part["text"].is_string()) {
          total += EstimateTextTokens(part["text"].get_ref<const std::string&>());
        } else if (part.contains("type") && part["type"].is_string()) {
          const auto& type = part["type"].get_ref<const std::string&>();
          if (type == "image_ref" || type == "image_url") {
            // Conservative placeholder budget for an inline image reference.
            total += 85;
          }
        }
      }
    }
  }

  if (message.contains("reasoning_content") &&
      message["reasoning_content"].is_string()) {
    total +=
        EstimateTextTokens(message["reasoning_content"].get_ref<const std::string&>());
  }

  if (message.contains("tool_call_id") && message["tool_call_id"].is_string()) {
    total +=
        EstimateTextTokens(message["tool_call_id"].get_ref<const std::string&>());
  }

  if (message.contains("tool_calls") && message["tool_calls"].is_array()) {
    for (const auto& call : message["tool_calls"]) {
      if (!call.is_object()) continue;
      total += 4;
      if (call.contains("id") && call["id"].is_string()) {
        total += EstimateTextTokens(call["id"].get_ref<const std::string&>());
      }
      if (call.contains("function") && call["function"].is_object()) {
        const auto& fn = call["function"];
        if (fn.contains("name") && fn["name"].is_string()) {
          total += EstimateTextTokens(fn["name"].get_ref<const std::string&>());
        }
        if (fn.contains("arguments") && fn["arguments"].is_string()) {
          total +=
              EstimateTextTokens(fn["arguments"].get_ref<const std::string&>());
        }
      }
    }
  }
  return total;
}

long long EstimateHistoryTokens(const std::vector<json>& messages) {
  long long total = 0;
  for (const auto& m : messages) {
    total += EstimateMessageTokens(m);
  }
  return total;
}

long long SoftCompactionThreshold(const ContextCompactionConfig& config) {
  if (config.max_context_tokens <= 0) return 0;
  if (!std::isfinite(config.soft_threshold_ratio) ||
      config.soft_threshold_ratio <= 0.0) {
    return 0;
  }
  const double raw =
      std::floor(static_cast<double>(config.max_context_tokens) *
                 config.soft_threshold_ratio);
  if (raw < 1.0) return 1;
  if (raw > static_cast<double>(config.max_context_tokens)) {
    return config.max_context_tokens;
  }
  return static_cast<long long>(raw);
}

bool ShouldTriggerSoftCompaction(long long current_tokens,
                                 const ContextCompactionConfig& config) {
  const long long threshold = SoftCompactionThreshold(config);
  return threshold > 0 && current_tokens >= threshold;
}

std::string BuildStructuredCompactionSummary(
    const std::vector<json>& compacted_messages,
    const std::vector<std::string>& key_constraints,
    std::string_view archive_ref, std::size_t max_snippet_chars) {
  std::string out(kSummaryHeader);
  absl::StrAppend(&out, "\nCompacted Messages: ", compacted_messages.size());
  if (!archive_ref.empty()) {
    absl::StrAppend(&out, "\nArchive Ref: ", archive_ref);
  }
  if (!key_constraints.empty()) {
    absl::StrAppend(&out, "\nKey Constraints:");
    for (const auto& constraint : key_constraints) {
      if (constraint.empty()) continue;
      absl::StrAppend(&out, "\n- ", constraint);
    }
  }

  absl::StrAppend(&out, "\nHistory Digest:");
  for (const auto& m : compacted_messages) {
    const std::string role = RoleOf(m);
    const std::string text = ExtractReadableContent(m);

    if (role == "user") {
      if (IsCompactionSummaryMessage(m)) {
        const std::string prior = ExtractPriorDigestLines(text);
        if (!prior.empty()) {
          absl::StrAppend(&out, "\n", prior);
        } else if (text.size() > kSummaryHeader.size()) {
          const std::string fallback = Snippet(
              std::string_view(text).substr(kSummaryHeader.size()),
              max_snippet_chars);
          if (!fallback.empty()) {
            absl::StrAppend(&out, "\n- PriorSummary: ", fallback);
          }
        }
        continue;
      }
      const std::string s = Snippet(text, max_snippet_chars);
      if (!s.empty()) {
        absl::StrAppend(&out, "\n- User: ", s);
      }
      continue;
    }

    if (role == "assistant") {
      const std::string s = Snippet(text, max_snippet_chars);
      if (!s.empty()) {
        absl::StrAppend(&out, "\n- Assistant: ", s);
      }
      if (m.contains("tool_calls") && m["tool_calls"].is_array()) {
        const std::size_t args_limit =
            max_snippet_chars == 0
                ? 0
                : std::max<std::size_t>(1, max_snippet_chars / 2);
        for (const auto& call : m["tool_calls"]) {
          if (!call.is_object()) continue;
          std::string fn_name = "unknown";
          std::string fn_args;
          if (call.contains("function") && call["function"].is_object()) {
            const auto& fn = call["function"];
            if (fn.contains("name") && fn["name"].is_string()) {
              fn_name = fn["name"].get<std::string>();
            }
            if (fn.contains("arguments") && fn["arguments"].is_string()) {
              fn_args = Snippet(fn["arguments"].get<std::string>(), args_limit);
            }
          }
          absl::StrAppend(&out, "\n- ToolCall(", fn_name, "): ", fn_args);
        }
      }
      continue;
    }

    if (role == "tool") {
      const std::string call_id =
          (m.contains("tool_call_id") && m["tool_call_id"].is_string())
              ? m["tool_call_id"].get<std::string>()
              : std::string();
      const std::string s = Snippet(text, max_snippet_chars);
      absl::StrAppend(&out, "\n- ToolResult");
      if (!call_id.empty()) absl::StrAppend(&out, "[", call_id, "]");
      absl::StrAppend(&out, ": ", s);
    }
  }
  return out;
}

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
  if (!ShouldTriggerSoftCompaction(effective_tokens, config)) {
    return result;
  }

  const bool has_system =
      !messages.empty() && RoleOf(messages[0]) == "system";
  const std::size_t body_start = has_system ? 1 : 0;
  if (body_start >= messages.size()) {
    return result;
  }

  // Work on a repaired copy of the non-system history so any unanswered tool
  // calls from an interrupted turn are closed before identifying turn split
  // boundaries. RepairToolCallPairing is idempotent on already-valid history.
  std::vector<json> body(messages.begin() + static_cast<std::ptrdiff_t>(body_start),
                         messages.end());
  RepairToolCallPairing(&body);

  // Do not count a leading prior compaction summary as a real user turn, so
  // repeated compaction only runs when at least one real turn outside the
  // keep_recent_turns window can be folded into the summary.
  const bool has_prior_summary =
      !body.empty() && IsCompactionSummaryMessage(body[0]);
  const std::size_t scan_start = has_prior_summary ? 1 : 0;
  if (scan_start >= body.size()) {
    return result;
  }

  // Identify safe turn boundaries: a `user` message where no tool_call is open.
  std::vector<std::size_t> turn_starts;
  std::unordered_set<std::string> open_calls;
  for (std::size_t i = scan_start; i < body.size(); ++i) {
    const std::string role = RoleOf(body[i]);
    if (role == "user" && open_calls.empty()) {
      turn_starts.push_back(i);
    } else if (role == "assistant") {
      if (body[i].contains("tool_calls") && body[i]["tool_calls"].is_array()) {
        for (const auto& c : body[i]["tool_calls"]) {
          if (c.is_object() && c.contains("id") && c["id"].is_string()) {
            const auto& id = c["id"].get_ref<const std::string&>();
            if (!id.empty()) open_calls.insert(id);
          }
        }
      }
    } else if (role == "tool") {
      if (body[i].contains("tool_call_id") &&
          body[i]["tool_call_id"].is_string()) {
        open_calls.erase(body[i]["tool_call_id"].get_ref<const std::string&>());
      }
    }
  }
  if (turn_starts.empty() || turn_starts[0] != scan_start) {
    turn_starts.insert(turn_starts.begin(), scan_start);
  }

  if (turn_starts.size() <= config.keep_recent_turns) {
    return result;
  }

  std::size_t split_index = body.size();
  std::size_t preserved_turns = 0;
  if (config.keep_recent_turns > 0) {
    const std::size_t split_turn =
        turn_starts.size() - config.keep_recent_turns;
    split_index = turn_starts[split_turn];
    preserved_turns = config.keep_recent_turns;
  }
  if (split_index <= scan_start) {
    return result;
  }

  std::vector<json> archived(
      body.begin(), body.begin() + static_cast<std::ptrdiff_t>(split_index));
  std::vector<json> recent(
      body.begin() + static_cast<std::ptrdiff_t>(split_index), body.end());

  // Validate recent slice BEFORE invoking caller side-effect archive callback.
  if (auto status = ValidateForkableHistory(recent); !status.ok()) {
    return status;
  }

  std::string archive_ref;
  if (archive_cb) {
    archive_ref = archive_cb(archived);
  }

  std::string summary;
  if (summary_gen) {
    summary = summary_gen(archived, config.key_constraints, archive_ref);
    if (!summary.empty() && summary.rfind(kSummaryHeader, 0) != 0) {
      summary = absl::StrCat(kSummaryHeader, "\n", summary);
    }
  }
  if (summary.empty()) {
    summary = BuildStructuredCompactionSummary(
        archived, config.key_constraints, archive_ref,
        config.max_snippet_chars);
  }

  std::vector<json> new_non_system;
  new_non_system.reserve(1 + recent.size());
  new_non_system.push_back(json{{"role", "user"}, {"content", std::move(summary)}});
  for (auto& m : recent) {
    new_non_system.push_back(std::move(m));
  }

  if (auto status = ValidateForkableHistory(new_non_system); !status.ok()) {
    return status;
  }

  std::vector<json> out_messages;
  out_messages.reserve((has_system ? 1 : 0) + new_non_system.size());
  if (has_system) {
    // Preserve leading system prompt byte-for-byte for Prefix KV Cache hits.
    out_messages.push_back(messages[0]);
  }
  for (auto& m : new_non_system) {
    out_messages.push_back(std::move(m));
  }

  result.compacted = true;
  result.compacted_message_count = archived.size();
  result.preserved_recent_turns = preserved_turns;
  result.archive_ref = std::move(archive_ref);
  result.archived_messages = std::move(archived);
  result.messages = std::move(out_messages);
  result.estimated_tokens_after = EstimateHistoryTokens(result.messages);
  return result;
}

}  // namespace agentflow::openai
