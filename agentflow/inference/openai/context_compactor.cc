// agentflow/inference/openai/context_compactor.cc
#include "agentflow/inference/openai/context_compactor.h"

#include <algorithm>
#include <cctype>
#include <charconv>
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
constexpr std::string_view kPreservedUsersMarker =
    "\nPreserved User Messages:\n";
constexpr std::string_view kUserBlockStartPrefix = "<<USER bytes=";
constexpr std::string_view kUserBlockStartSuffix = ">>\n";
constexpr std::string_view kUserBlockEnd = "\n<</USER>>";
constexpr std::string_view kDigestMarker = "\nHistory Digest:\n";
constexpr std::string_view kDigestMarkerBare = "History Digest:\n";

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
      if (parsed.contains("isError") && parsed["isError"].is_boolean() &&
          parsed["isError"].get<bool>()) {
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

bool IsSyntheticUserMessage(const json& message,
                            const ContextCompactionConfig& config) {
  if (RoleOf(message) != "user" || IsCompactionSummaryMessage(message)) {
    return false;
  }
  const std::string text = ExtractReadableContent(message);
  const std::string_view trimmed = TrimAsciiWhitespace(text);
  if (trimmed.empty()) return false;

  if (!config.synthetic_user_prefixes.empty()) {
    for (const auto& prefix : config.synthetic_user_prefixes) {
      if (!prefix.empty() && trimmed.rfind(prefix, 0) == 0) {
        return true;
      }
    }
    return false;
  }

  const std::string lower = AsciiLower(trimmed.substr(0, std::min<std::size_t>(trimmed.size(), 64)));
  static constexpr std::string_view kBuiltinPrefixes[] = {
      "[async_event",  "[async event",  "[system_event",
      "[system event", "<async_event",  "<system_event",
      "async_event:",
  };
  for (std::string_view prefix : kBuiltinPrefixes) {
    if (lower.rfind(prefix, 0) == 0) return true;
  }

  if (trimmed.front() == '{') {
    const json parsed = json::parse(trimmed, nullptr, false);
    if (parsed.is_object()) {
      for (const char* key : {"type", "event_type"}) {
        if (parsed.contains(key) && parsed[key].is_string()) {
          const std::string kind =
              AsciiLower(parsed[key].get_ref<const std::string&>());
          if (kind == "async_event" || kind == "system_event") {
            return true;
          }
        }
      }
    }
  }
  return false;
}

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
      if (rest.rfind(kUserBlockStartPrefix, 0) != 0) break;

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
      if (summary_text.substr(end_marker_pos).rfind(kUserBlockEnd, 0) != 0) {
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

  constexpr std::string_view kDigestHeaderNoNewline = "History Digest:";
  constexpr std::string_view kDigestHeaderWithLeadingNl = "\nHistory Digest:";
  const std::string_view tail = summary_text.substr(digest_search_start);
  if (tail.rfind(kDigestMarkerBare, 0) == 0) {
    parts.has_structured_sections = true;
    parts.digest_lines =
        std::string(tail.substr(kDigestMarkerBare.size()));
    return parts;
  }
  if (tail == kDigestHeaderNoNewline) {
    parts.has_structured_sections = true;
    return parts;
  }
  const std::size_t pos = summary_text.find(kDigestMarker, digest_search_start);
  if (pos != std::string_view::npos) {
    parts.has_structured_sections = true;
    parts.digest_lines =
        std::string(summary_text.substr(pos + kDigestMarker.size()));
    return parts;
  }
  const std::size_t end_pos =
      summary_text.find(kDigestHeaderWithLeadingNl, digest_search_start);
  if (end_pos != std::string_view::npos &&
      end_pos + kDigestHeaderWithLeadingNl.size() == summary_text.size()) {
    parts.has_structured_sections = true;
  }
  return parts;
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

std::string ScalarJsonToCompactString(const json& val,
                                      std::size_t max_chars = 48) {
  std::string raw;
  if (val.is_string()) {
    raw = val.get<std::string>();
  } else if (val.is_number_integer()) {
    raw = std::to_string(val.get<long long>());
  } else if (val.is_number_unsigned()) {
    raw = std::to_string(val.get<unsigned long long>());
  } else if (val.is_boolean()) {
    raw = val.get<bool>() ? "true" : "false";
  } else {
    return {};
  }
  return SanitizeSummaryQuote(Snippet(raw, max_chars));
}

std::string ExtractScalarObjectPreview(const json& obj,
                                       std::size_t max_fields = 3) {
  if (!obj.is_object()) return {};
  std::string preview;
  std::size_t count = 0;
  for (auto it = obj.begin(); it != obj.end() && count < max_fields; ++it) {
    const std::string val = ScalarJsonToCompactString(it.value(), 64);
    if (val.empty()) continue;
    if (!preview.empty()) preview.append(", ");
    absl::StrAppend(&preview, it.key(), "=", val);
    ++count;
  }
  return preview;
}

// Unwraps nested MCP JSON envelopes (content[].text, structuredContent, and
// common tool JSON wrappers) up to a bounded depth to extract the real inner
// first-line summary rather than JSON protocol boilerplate.
std::string ExtractToolOutputSummaryText(std::string_view orig_content,
                                         bool is_error, int depth = 0) {
  constexpr int kMaxUnwrapDepth = 3;
  const std::string_view trimmed = TrimAsciiWhitespace(orig_content);
  if (trimmed.empty()) return {};

  if (depth < kMaxUnwrapDepth && trimmed.front() == '{') {
    const json parsed = json::parse(trimmed, nullptr, false);
    if (parsed.is_object()) {
      auto unwrap_string_field = [&](const json& obj,
                                     const char* key) -> std::string {
        if (!obj.contains(key)) return {};
        const auto& v = obj[key];
        if (v.is_string() && !v.get_ref<const std::string&>().empty()) {
          return ExtractToolOutputSummaryText(
              v.get_ref<const std::string&>(), is_error, depth + 1);
        }
        return {};
      };

      if (is_error) {
        if (parsed.contains("error")) {
          const auto& err = parsed["error"];
          if (err.is_string() && !err.get_ref<const std::string&>().empty()) {
            if (std::string s = ExtractToolOutputSummaryText(
                    err.get_ref<const std::string&>(), true, depth + 1);
                !s.empty()) {
              return s;
            }
          }
          if (err.is_object()) {
            if (std::string msg = unwrap_string_field(err, "message");
                !msg.empty()) {
              return msg;
            }
            if (std::string preview = ExtractScalarObjectPreview(err);
                !preview.empty()) {
              return preview;
            }
          }
        }
        for (const char* err_key : {"stderr", "message"}) {
          if (std::string s = unwrap_string_field(parsed, err_key);
              !s.empty()) {
            return s;
          }
        }
      }

      if (parsed.contains("content") && parsed["content"].is_array()) {
        for (const auto& item : parsed["content"]) {
          if (!item.is_object()) continue;
          const bool is_text_item =
              !item.contains("type") ||
              (item["type"].is_string() && item["type"] == "text");
          if (is_text_item && item.contains("text") &&
              item["text"].is_string() &&
              !item["text"].get_ref<const std::string&>().empty()) {
            if (std::string s = ExtractToolOutputSummaryText(
                    item["text"].get_ref<const std::string&>(), is_error,
                    depth + 1);
                !s.empty()) {
              return s;
            }
          }
        }
      }

      if (parsed.contains("structuredContent")) {
        const auto& sc = parsed["structuredContent"];
        if (sc.is_string() && !sc.get_ref<const std::string&>().empty()) {
          if (std::string s = ExtractToolOutputSummaryText(
                  sc.get_ref<const std::string&>(), is_error, depth + 1);
              !s.empty()) {
            return s;
          }
        }
        if (sc.is_object()) {
          for (const char* key :
               {"summary", "message", "text", "output", "result", "stdout",
                "stderr", "error", "status", "title"}) {
            if (std::string s = unwrap_string_field(sc, key); !s.empty()) {
              return s;
            }
          }
          if (std::string preview = ExtractScalarObjectPreview(sc);
              !preview.empty()) {
            return preview;
          }
        }
      }

      for (const char* key :
           {"summary", "message", "error", "text", "stdout", "stderr", "output",
            "result", "content"}) {
        if (std::string s = unwrap_string_field(parsed, key); !s.empty()) {
          return s;
        }
      }

      if (parsed.contains("data")) {
        const auto& data = parsed["data"];
        if (data.is_string() && !data.get_ref<const std::string&>().empty()) {
          if (std::string s = ExtractToolOutputSummaryText(
                  data.get_ref<const std::string&>(), is_error, depth + 1);
              !s.empty()) {
            return s;
          }
        }
        if (data.is_object()) {
          for (const char* key :
               {"summary", "message", "text", "output", "result", "status",
                "title"}) {
            if (std::string s = unwrap_string_field(data, key); !s.empty()) {
              return s;
            }
          }
          if (std::string preview = ExtractScalarObjectPreview(data);
              !preview.empty()) {
            return preview;
          }
        }
      }

      if (std::string preview = ExtractScalarObjectPreview(parsed);
          !preview.empty()) {
        return preview;
      }
    }
  }

  return std::string(FirstNonEmptyLine(trimmed));
}

// Extracts lightweight recoverable locator pointers (e.g. path, uri, id) from
// paired assistant.tool_calls JSON arguments.
std::string ExtractToolArgPointers(std::string_view canonical_args,
                                   std::size_t max_chars = 96) {
  const json parsed = json::parse(canonical_args, nullptr, false);
  if (!parsed.is_object()) return {};

  static constexpr const char* kLocatorKeys[] = {
      "path",      "file_path",  "filepath", "file",      "target_file",
      "dir",       "directory",  "cwd",      "uri",       "url",
      "endpoint",  "resource",   "id",       "task_id",   "job_id",
      "shot_id",   "scene_id",   "asset_id", "session_id", "issue_id",
      "name",      "key",        "target",   "query",     "pattern",
      "command",   "cmd",
  };

  std::string out;
  std::size_t count = 0;
  for (const char* key : kLocatorKeys) {
    if (count >= 3) break;
    if (!parsed.contains(key)) continue;
    const std::string val = ScalarJsonToCompactString(parsed[key], 48);
    if (val.empty()) continue;
    const std::string entry = absl::StrCat(key, "=", val);
    if (!out.empty() && out.size() + 1 + entry.size() > max_chars) break;
    if (!out.empty()) out.push_back(',');
    out.append(entry);
    ++count;
  }
  return observability::TruncateUtf8(out, max_chars);
}

std::string FormatMaskedToolPlaceholder(std::string_view tool_name,
                                        std::string_view call_id,
                                        std::string_view arg_pointers,
                                        std::size_t orig_chars, bool is_error,
                                        std::string_view orig_content,
                                        std::size_t max_summary_chars) {
  const std::size_t summary_limit =
      max_summary_chars == 0 ? 240 : max_summary_chars;
  const std::string unwrapped =
      ExtractToolOutputSummaryText(orig_content, is_error);
  const std::string summary =
      SanitizeSummaryQuote(Snippet(unwrapped, summary_limit));
  std::string out = absl::StrCat(
      kMaskedToolPrefix, " | tool=", tool_name.empty() ? "unknown" : tool_name,
      " | call_id=", call_id.empty() ? "unknown" : call_id);
  if (!arg_pointers.empty()) {
    absl::StrAppend(&out, " | ref=", arg_pointers);
  }
  absl::StrAppend(&out, " | orig_chars=", orig_chars,
                  " | status=", is_error ? "error" : "ok", " | summary=\"",
                  summary, "\"]");
  return out;
}

std::string FormatSupersededToolPlaceholder(std::string_view tool_name,
                                            std::string_view call_id,
                                            std::string_view arg_pointers,
                                            std::string_view superseded_by,
                                            std::size_t orig_chars) {
  std::string out = absl::StrCat(
      kSupersededToolPrefix,
      " | tool=", tool_name.empty() ? "unknown" : tool_name,
      " | call_id=", call_id.empty() ? "unknown" : call_id);
  if (!arg_pointers.empty()) {
    absl::StrAppend(&out, " | ref=", arg_pointers);
  }
  absl::StrAppend(&out, " | superseded_by=",
                  superseded_by.empty() ? "newer" : superseded_by,
                  " | orig_chars=", orig_chars, "]");
  return out;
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
    const std::string arg_pointers =
        ExtractToolArgPointers(info.canonical_args);
    const std::size_t masked_summary_limit =
        config.max_masked_tool_summary_chars > 0
            ? config.max_masked_tool_summary_chars
            : (config.max_snippet_chars > 0 ? config.max_snippet_chars : 240);
    std::string placeholder;
    if (auto it = superseded_by_for_info.find(idx);
        it != superseded_by_for_info.end()) {
      placeholder = FormatSupersededToolPlaceholder(
          info.tool_name, info.call_id, arg_pointers, it->second,
          info.orig_chars);
    } else if (!info.is_protected) {
      placeholder = FormatMaskedToolPlaceholder(
          info.tool_name, info.call_id, arg_pointers, info.orig_chars,
          info.is_error, orig_content, masked_summary_limit);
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

namespace {

struct StructuredSummaryOutput {
  std::string summary;
  std::size_t preserved_user_messages = 0;
  long long preserved_user_tokens = 0;
};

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
    const std::string role = RoleOf(m);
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
      if (m.contains("tool_calls") && m["tool_calls"].is_array()) {
        tool_call_count += m["tool_calls"].size();
      }
    } else if (role == "tool") {
      ++tool_result_count;
    }
  }

  // Cap verbatim preservation budget at half of SoftCompactionThreshold when a
  // context window is configured so preserved user messages cannot crowd out
  // the entire active window on small-window configs.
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
  absl::StrAppend(&out, "\nOmitted Range: messages [", omitted_start_index,
                  "..", effective_end, ") omitted (human_user=",
                  human_user_count, ", synthetic_events=",
                  synthetic_event_count, ", assistant=", assistant_count,
                  ", tool_calls=", tool_call_count,
                  ", tool_results=", tool_result_count, "); ");
  if (!archive_ref.empty()) {
    absl::StrAppend(&out, "use Archive Ref to retrieve full raw history.");
    absl::StrAppend(&out, "\nArchive Ref: ", archive_ref);
  } else {
    absl::StrAppend(&out, "earlier details omitted from active context.");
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
      const std::string s = Snippet(cand.text, config.max_snippet_chars);
      if (!s.empty()) {
        absl::StrAppend(&out, "\n- User: ", s);
      }
    }
  }

  for (std::size_t i = 0; i < compacted_messages.size(); ++i) {
    const auto& m = compacted_messages[i];
    const std::string role = RoleOf(m);
    const std::string text = ExtractReadableContent(m);

    if (role == "user") {
      if (IsCompactionSummaryMessage(m)) {
        const auto it = prior_parts_by_index.find(i);
        const bool has_structured =
            it != prior_parts_by_index.end() &&
            it->second.has_structured_sections;
        const std::string& prior =
            (it != prior_parts_by_index.end()) ? it->second.digest_lines
                                               : std::string();
        if (!prior.empty()) {
          absl::StrAppend(&out, "\n", prior);
        } else if (!has_structured && text.size() > kSummaryHeader.size()) {
          const std::string fallback = Snippet(
              std::string_view(text).substr(kSummaryHeader.size()),
              config.max_snippet_chars);
          if (!fallback.empty()) {
            absl::StrAppend(&out, "\n- PriorSummary: ", fallback);
          }
        }
        continue;
      }
      if (IsSyntheticUserMessage(m, config)) {
        const std::string s = Snippet(text, config.max_snippet_chars);
        if (!s.empty()) {
          absl::StrAppend(&out, "\n- Event: ", s);
        }
        continue;
      }
      if (preserved_msg_indices.contains(i)) {
        continue;
      }
      const std::string s = Snippet(text, config.max_snippet_chars);
      if (!s.empty()) {
        absl::StrAppend(&out, "\n- User: ", s);
      }
      continue;
    }

    if (role == "assistant") {
      const std::string s = Snippet(text, config.max_snippet_chars);
      if (!s.empty()) {
        absl::StrAppend(&out, "\n- Assistant: ", s);
      }
      if (m.contains("tool_calls") && m["tool_calls"].is_array()) {
        const std::size_t args_limit =
            config.max_snippet_chars == 0
                ? 0
                : std::max<std::size_t>(1, config.max_snippet_chars / 2);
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
      const std::string s = Snippet(text, config.max_snippet_chars);
      absl::StrAppend(&out, "\n- ToolResult");
      if (!call_id.empty()) absl::StrAppend(&out, "[", call_id, "]");
      absl::StrAppend(&out, ": ", s);
    }
  }
  res.summary = std::move(out);
  return res;
}

}  // namespace

std::string BuildStructuredCompactionSummaryWithConfig(
    const std::vector<json>& compacted_messages,
    const ContextCompactionConfig& config, std::string_view archive_ref,
    std::size_t omitted_start_index, std::size_t omitted_end_index) {
  return BuildStructuredCompactionSummaryWithStats(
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

  // Identify safe turn boundaries: a `user` message where no tool_call is open,
  // classifying each boundary as human vs synthetic machine event.
  struct TurnBoundary {
    std::size_t msg_index = 0;
    bool is_human = true;
  };
  std::vector<TurnBoundary> turn_boundaries;
  std::unordered_set<std::string> open_calls;
  for (std::size_t i = scan_start; i < body.size(); ++i) {
    const std::string role = RoleOf(body[i]);
    if (role == "user" && open_calls.empty()) {
      turn_boundaries.push_back(
          {i, !IsSyntheticUserMessage(body[i], config)});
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
  if (turn_boundaries.empty() || turn_boundaries[0].msg_index != scan_start) {
    const bool first_is_human =
        RoleOf(body[scan_start]) != "user" ||
        !IsSyntheticUserMessage(body[scan_start], config);
    turn_boundaries.insert(turn_boundaries.begin(),
                           {scan_start, first_is_human});
  }

  std::vector<std::size_t> human_turn_starts;
  std::size_t isolated_synthetic_turns = 0;
  for (const auto& tb : turn_boundaries) {
    if (tb.is_human) {
      human_turn_starts.push_back(tb.msg_index);
    } else {
      ++isolated_synthetic_turns;
    }
  }
  result.isolated_synthetic_turns = isolated_synthetic_turns;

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
    result.preserved_recent_turns =
        human_turn_starts.empty() ? turn_boundaries.size()
                                  : human_turn_starts.size();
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

  if (!ShouldTriggerSoftCompaction(effective_after_stage1, config)) {
    return finalize_stage1_only();
  }

  std::size_t split_index = scan_start;
  std::size_t preserved_turns = 0;
  const std::size_t k = config.keep_recent_turns;
  if (k == 0) {
    split_index = body.size();
    preserved_turns = 0;
  } else if (human_turn_starts.size() > k) {
    split_index = human_turn_starts[human_turn_starts.size() - k];
    preserved_turns = k;
  } else if (!human_turn_starts.empty() && human_turn_starts[0] > scan_start) {
    // Compact leading synthetic events that precede the oldest human turn while
    // keeping all human turns verbatim in the recent window.
    split_index = human_turn_starts[0];
    preserved_turns = human_turn_starts.size();
  } else if (human_turn_starts.empty() && turn_boundaries.size() > k) {
    // Pure synthetic-event session fallback.
    split_index = turn_boundaries[turn_boundaries.size() - k].msg_index;
    preserved_turns = k;
  } else if (effective_after_stage1 >= config.max_context_tokens &&
             turn_boundaries.size() > k) {
    // Hard-cap overflow safety valve: prevent context deadlock on runaway
    // synthetic event streams; archived human instructions are still retained
    // verbatim via preserve_user_message_tokens.
    split_index = turn_boundaries[turn_boundaries.size() - k].msg_index;
    preserved_turns = k;
  } else {
    return finalize_stage1_only();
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
  std::size_t preserved_user_messages = 0;
  long long preserved_user_tokens = 0;
  if (summary_gen) {
    summary = summary_gen(archived, config.key_constraints, archive_ref);
    if (!summary.empty() && summary.rfind(kSummaryHeader, 0) != 0) {
      summary = absl::StrCat(kSummaryHeader, "\n", summary);
    }
  }
  if (summary.empty()) {
    StructuredSummaryOutput summary_out =
        BuildStructuredCompactionSummaryWithStats(
            archived, config, archive_ref, body_start,
            body_start + split_index);
    summary = std::move(summary_out.summary);
    preserved_user_messages = summary_out.preserved_user_messages;
    preserved_user_tokens = summary_out.preserved_user_tokens;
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
  result.preserved_user_messages = preserved_user_messages;
  result.preserved_user_tokens = preserved_user_tokens;
  result.archive_ref = std::move(archive_ref);
  result.archived_messages = std::move(archived);
  result.messages = std::move(out_messages);
  result.estimated_tokens_after = EstimateHistoryTokens(result.messages);
  return result;
}

}  // namespace agentflow::openai
