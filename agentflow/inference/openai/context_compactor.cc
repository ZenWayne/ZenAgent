// agentflow/inference/openai/context_compactor.cc
#include "agentflow/inference/openai/context_compactor.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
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
constexpr std::string_view kMaskedToolPrefix = "[Tool Output Masked";
constexpr std::string_view kSupersededToolPrefix =
    "[Superseded by newer identical tool read";

std::string AsciiLower(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (unsigned char c : text) {
    out.push_back(static_cast<char>(std::tolower(c)));
  }
  return out;
}

bool IsAlreadyMaskedToolContent(std::string_view text) {
  return text.rfind(kMaskedToolPrefix, 0) == 0 ||
         text.rfind(kSupersededToolPrefix, 0) == 0;
}

std::string_view TrimAsciiWhitespace(std::string_view text) {
  while (!text.empty() &&
         std::isspace(static_cast<unsigned char>(text.front()))) {
    text.remove_prefix(1);
  }
  while (!text.empty() &&
         std::isspace(static_cast<unsigned char>(text.back()))) {
    text.remove_suffix(1);
  }
  return text;
}

std::string_view FirstNonEmptyLine(std::string_view text) {
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    const std::string_view line =
        nl == std::string_view::npos ? text.substr(pos)
                                     : text.substr(pos, nl - pos);
    const std::string_view trimmed = TrimAsciiWhitespace(line);
    if (!trimmed.empty()) return trimmed;
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  return {};
}

bool IsToolErrorContent(std::string_view text) {
  const std::string_view trimmed = TrimAsciiWhitespace(text);
  if (trimmed.empty()) return false;
  if (trimmed.front() == '{') {
    const json parsed = json::parse(trimmed, nullptr, false);
    if (parsed.is_object()) {
      if (parsed.contains("error")) {
        const auto& err = parsed["error"];
        if ((err.is_string() && !err.get_ref<const std::string&>().empty()) ||
            (err.is_boolean() && err.get<bool>()) ||
            (err.is_object() && !err.empty())) {
          return true;
        }
      }
      if (parsed.contains("is_error") && parsed["is_error"].is_boolean() &&
          parsed["is_error"].get<bool>()) {
        return true;
      }
      if (parsed.contains("ok") && parsed["ok"].is_boolean() &&
          !parsed["ok"].get<bool>()) {
        return true;
      }
      if (parsed.contains("success") && parsed["success"].is_boolean() &&
          !parsed["success"].get<bool>()) {
        return true;
      }
      for (const char* key : {"exit_code", "returncode"}) {
        if (parsed.contains(key) && parsed[key].is_number_integer() &&
            parsed[key].get<long long>() != 0) {
          return true;
        }
      }
      return false;
    }
  }

  const std::string first_lower = AsciiLower(FirstNonEmptyLine(trimmed));
  return first_lower.rfind("error:", 0) == 0 ||
         first_lower.rfind("fatal:", 0) == 0 ||
         first_lower.rfind("exception:", 0) == 0 ||
         first_lower.rfind("traceback", 0) == 0;
}

bool IsDeduplicatableReadTool(std::string_view tool_name,
                              const ContextCompactionConfig& config) {
  if (tool_name.empty()) return false;
  if (!config.deduplicatable_read_tools.empty()) {
    return std::any_of(
        config.deduplicatable_read_tools.begin(),
        config.deduplicatable_read_tools.end(),
        [&](const std::string& allowed) { return allowed == tool_name; });
  }
  const std::string lower = AsciiLower(tool_name);
  static const std::unordered_set<std::string_view> kExactReadTools = {
      "read",       "read_file",    "view_file",    "open_file",
      "load_file",  "read_skill",   "load_skill",   "list_dir",
      "list_files", "glob",         "grep",         "grep_search",
      "find_by_name", "search_files",
  };
  if (kExactReadTools.contains(lower)) return true;
  return lower.rfind("read_", 0) == 0 || lower.rfind("view_", 0) == 0 ||
         lower.rfind("list_", 0) == 0 || lower.rfind("get_", 0) == 0;
}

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

std::string CanonicalizeArguments(std::string_view args_raw) {
  const json parsed = json::parse(args_raw, nullptr, false);
  if (!parsed.is_discarded()) {
    return parsed.dump();
  }
  return CollapseWhitespace(args_raw);
}

std::string SanitizeSummaryQuote(std::string text) {
  std::replace(text.begin(), text.end(), '"', '\'');
  return text;
}

std::string FormatMaskedToolPlaceholder(std::string_view tool_name,
                                        std::string_view call_id,
                                        std::size_t orig_chars, bool is_error,
                                        std::string_view orig_content,
                                        std::size_t max_snippet_chars) {
  const std::size_t summary_limit = std::min<std::size_t>(
      max_snippet_chars == 0 ? 160 : max_snippet_chars, 160);
  const std::string summary =
      SanitizeSummaryQuote(Snippet(FirstNonEmptyLine(orig_content),
                                   summary_limit));
  return absl::StrCat(
      kMaskedToolPrefix, " | tool=", tool_name.empty() ? "unknown" : tool_name,
      " | call_id=", call_id.empty() ? "unknown" : call_id,
      " | orig_chars=", orig_chars, " | status=", is_error ? "error" : "ok",
      " | summary=\"", summary, "\"]");
}

std::string FormatSupersededToolPlaceholder(std::string_view tool_name,
                                            std::string_view call_id,
                                            std::string_view superseded_by,
                                            std::size_t orig_chars) {
  return absl::StrCat(
      kSupersededToolPrefix,
      " | tool=", tool_name.empty() ? "unknown" : tool_name,
      " | call_id=", call_id.empty() ? "unknown" : call_id,
      " | superseded_by=", superseded_by.empty() ? "newer" : superseded_by,
      " | orig_chars=", orig_chars, "]");
}

struct MaskingOutcome {
  std::size_t masked_count = 0;
  long long tokens_saved = 0;
};

MaskingOutcome ApplyObservationMasking(std::vector<json>* body,
                                       std::size_t scan_start,
                                       const ContextCompactionConfig& config) {
  if (body == nullptr || !config.enable_observation_masking ||
      scan_start >= body->size()) {
    return {};
  }

  struct ToolCallMeta {
    std::string tool_name;
    std::string canonical_args;
    std::size_t batch_index = 0;
  };
  struct ToolMsgInfo {
    std::size_t msg_index = 0;
    std::size_t batch_index = 0;
    std::string call_id;
    std::string tool_name;
    std::string canonical_args;
    bool has_batch = false;
    bool is_string_content = false;
    bool already_masked = false;
    bool is_error = false;
    bool is_protected = false;
    long long orig_tokens = 0;
    std::size_t orig_chars = 0;
  };

  std::unordered_map<std::string, ToolCallMeta> call_meta_by_id;
  std::vector<ToolMsgInfo> tool_infos;
  std::size_t batch_count = 0;

  for (std::size_t i = scan_start; i < body->size(); ++i) {
    const auto& msg = (*body)[i];
    const std::string role = RoleOf(msg);
    if (role == "assistant") {
      if (msg.contains("tool_calls") && msg["tool_calls"].is_array() &&
          !msg["tool_calls"].empty()) {
        const std::size_t current_batch = batch_count++;
        for (const auto& call : msg["tool_calls"]) {
          if (!call.is_object() || !call.contains("id") ||
              !call["id"].is_string()) {
            continue;
          }
          const std::string id = call["id"].get<std::string>();
          if (id.empty()) continue;
          ToolCallMeta meta;
          meta.batch_index = current_batch;
          if (call.contains("function") && call["function"].is_object()) {
            const auto& fn = call["function"];
            if (fn.contains("name") && fn["name"].is_string()) {
              meta.tool_name = fn["name"].get<std::string>();
            }
            if (fn.contains("arguments") && fn["arguments"].is_string()) {
              meta.canonical_args =
                  CanonicalizeArguments(fn["arguments"].get_ref<const std::string&>());
            }
          }
          call_meta_by_id[id] = std::move(meta);
        }
      }
      continue;
    }

    if (role != "tool") continue;

    ToolMsgInfo info;
    info.msg_index = i;
    if (msg.contains("tool_call_id") && msg["tool_call_id"].is_string()) {
      info.call_id = msg["tool_call_id"].get<std::string>();
    }
    if (!info.call_id.empty()) {
      if (auto it = call_meta_by_id.find(info.call_id);
          it != call_meta_by_id.end()) {
        info.tool_name = it->second.tool_name;
        info.canonical_args = it->second.canonical_args;
        info.batch_index = it->second.batch_index;
        info.has_batch = true;
      }
    }
    if (msg.contains("content") && msg["content"].is_string()) {
      const auto& content = msg["content"].get_ref<const std::string&>();
      info.is_string_content = true;
      info.orig_chars = content.size();
      info.already_masked = IsAlreadyMaskedToolContent(content);
      if (!info.already_masked) {
        info.is_error = IsToolErrorContent(content);
      }
    }
    info.orig_tokens = EstimateMessageTokens(msg);
    tool_infos.push_back(std::move(info));
  }

  if (tool_infos.empty()) return {};

  // Step 1: Reverse-order protection window.
  // Unconditionally protect the latest `protect_recent_tool_batches` batches,
  // then protect earlier tool messages monotonically while cumulative protected
  // tokens fit within `protect_recent_tool_tokens`.
  const std::size_t protected_batch_floor =
      (config.protect_recent_tool_batches >= batch_count)
          ? 0
          : (batch_count - config.protect_recent_tool_batches);
  long long protected_tokens = 0;
  for (std::size_t idx = tool_infos.size(); idx > 0; --idx) {
    auto& info = tool_infos[idx - 1];
    if (info.has_batch && info.batch_index >= protected_batch_floor) {
      info.is_protected = true;
      protected_tokens += info.orig_tokens;
    }
  }

  bool budget_exhausted = false;
  for (std::size_t idx = tool_infos.size(); idx > 0; --idx) {
    auto& info = tool_infos[idx - 1];
    if (info.is_protected) continue;
    if (!budget_exhausted && config.protect_recent_tool_tokens > 0 &&
        protected_tokens + info.orig_tokens <=
            config.protect_recent_tool_tokens) {
      info.is_protected = true;
      protected_tokens += info.orig_tokens;
    } else {
      budget_exhausted = true;
    }
  }

  // Step 2: Identify superseded older successful read-only tool calls.
  std::unordered_map<std::string, std::string> latest_read_call_id;
  std::unordered_map<std::size_t, std::string> superseded_by_for_info;
  for (std::size_t idx = tool_infos.size(); idx > 0; --idx) {
    const auto& info = tool_infos[idx - 1];
    if (!info.is_string_content || info.already_masked || info.is_error ||
        !IsDeduplicatableReadTool(info.tool_name, config)) {
      continue;
    }
    std::string key;
    key.reserve(info.tool_name.size() + 1 + info.canonical_args.size());
    key.append(info.tool_name);
    key.push_back('\0');
    key.append(info.canonical_args);

    if (auto it = latest_read_call_id.find(key);
        it != latest_read_call_id.end()) {
      if (info.orig_chars >= config.min_maskable_tool_chars) {
        superseded_by_for_info.emplace(idx - 1, it->second);
      }
    } else {
      latest_read_call_id.emplace(std::move(key), info.call_id);
    }
  }

  // Step 3: Build candidate replacements and compute net reclaimable tokens.
  struct Replacement {
    std::size_t msg_index = 0;
    std::string new_content;
    long long tokens_saved = 0;
  };
  std::vector<Replacement> replacements;
  long long total_saved = 0;

  for (std::size_t idx = 0; idx < tool_infos.size(); ++idx) {
    const auto& info = tool_infos[idx];
    if (!info.is_string_content || info.already_masked) continue;
    if (info.orig_chars < config.min_maskable_tool_chars) continue;

    const auto& orig_content =
        (*body)[info.msg_index]["content"].get_ref<const std::string&>();
    std::string placeholder;
    if (auto it = superseded_by_for_info.find(idx);
        it != superseded_by_for_info.end()) {
      placeholder = FormatSupersededToolPlaceholder(
          info.tool_name, info.call_id, it->second, info.orig_chars);
    } else if (!info.is_protected) {
      placeholder = FormatMaskedToolPlaceholder(
          info.tool_name, info.call_id, info.orig_chars, info.is_error,
          orig_content, config.max_snippet_chars);
    } else {
      continue;
    }

    const long long orig_content_tokens = EstimateTextTokens(orig_content);
    const long long new_content_tokens = EstimateTextTokens(placeholder);
    const long long delta = orig_content_tokens - new_content_tokens;
    if (delta <= 0) continue;

    replacements.push_back({info.msg_index, std::move(placeholder), delta});
    total_saved += delta;
  }

  const long long min_prune =
      std::max<long long>(1, config.min_tool_prune_tokens);
  if (replacements.empty() || total_saved < min_prune) {
    return {};
  }

  for (auto& r : replacements) {
    (*body)[r.msg_index]["content"] = std::move(r.new_content);
  }
  return {replacements.size(), total_saved};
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

  // Keep a pre-masking snapshot of the repaired body so Stage 2 archiving
  // retains full raw tool payloads for on-demand retrieval when both stages
  // run in the same compaction pass.
  std::vector<json> raw_body;
  if (config.enable_observation_masking) {
    raw_body = body;
  }

  // Stage 1: KV-Cache-friendly stepwise Observation Masking & duplicate read
  // folding. Operates even when turn_starts.size() <= keep_recent_turns.
  const MaskingOutcome mask_outcome =
      ApplyObservationMasking(&body, scan_start, config);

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

  auto finalize_stage1_only = [&]() -> absl::StatusOr<CompactionResult> {
    if (mask_outcome.masked_count == 0) {
      return result;
    }
    if (auto status = ValidateForkableHistory(body); !status.ok()) {
      return status;
    }
    std::vector<json> out_messages;
    out_messages.reserve((has_system ? 1 : 0) + body.size());
    if (has_system) {
      // Preserve leading system prompt byte-for-byte for Prefix KV Cache hits.
      out_messages.push_back(messages[0]);
    }
    for (auto& m : body) {
      out_messages.push_back(std::move(m));
    }
    result.compacted = true;
    result.compacted_message_count = 0;
    result.preserved_recent_turns = turn_starts.size();
    result.masked_tool_messages = mask_outcome.masked_count;
    result.masked_tokens_saved = mask_outcome.tokens_saved;
    result.messages = std::move(out_messages);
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
                       std::max<long long>(
                           0, *observed_prompt_tokens - mask_outcome.tokens_saved))
            : estimated_after_s1;
  }

  if (!ShouldTriggerSoftCompaction(effective_after_stage1, config) ||
      turn_starts.size() <= config.keep_recent_turns) {
    return finalize_stage1_only();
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
    return finalize_stage1_only();
  }

  const std::vector<json>& archive_source =
      (mask_outcome.masked_count > 0) ? raw_body : body;
  std::vector<json> archived(
      archive_source.begin(),
      archive_source.begin() + static_cast<std::ptrdiff_t>(split_index));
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
  result.masked_tool_messages = mask_outcome.masked_count;
  result.masked_tokens_saved = mask_outcome.tokens_saved;
  result.archive_ref = std::move(archive_ref);
  result.archived_messages = std::move(archived);
  result.messages = std::move(out_messages);
  result.estimated_tokens_after = EstimateHistoryTokens(result.messages);
  return result;
}

}  // namespace agentflow::openai
