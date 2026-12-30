// agentflow/inference/openai/tool_output_summary.cc
#include "agentflow/inference/openai/tool_output_summary.h"

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>
#include <unordered_set>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include <nlohmann/json.hpp>

#include "agentflow/inference/openai/compaction_common.h"
#include "agentflow/observability/json_log.h"

namespace agentflow::openai::compaction_internal {
namespace {

using json = nlohmann::json;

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

std::string ExtractToolOutputSummaryText(std::string_view orig_content,
                                         bool is_error, int depth = 0);

std::string UnwrapStringField(const json& obj, const char* key, bool is_error,
                              int depth) {
  auto v = JsonStringView(obj, key);
  if (!v.has_value() || v->empty()) return {};
  return ExtractToolOutputSummaryText(*v, is_error, depth + 1);
}

std::string UnwrapJsonNode(const json& node,
                           std::initializer_list<const char*> keys,
                           bool is_error, int depth) {
  if (node.is_string() && !node.get_ref<const std::string&>().empty()) {
    return ExtractToolOutputSummaryText(node.get_ref<const std::string&>(),
                                        is_error, depth + 1);
  }
  if (!node.is_object()) return {};
  for (const char* key : keys) {
    if (std::string s = UnwrapStringField(node, key, is_error, depth);
        !s.empty()) {
      return s;
    }
  }
  return ExtractScalarObjectPreview(node);
}

// Unwraps nested MCP JSON envelopes (content[].text, structuredContent, and
// common tool JSON wrappers) up to a bounded depth to extract the real inner
// first-line summary rather than JSON protocol boilerplate.
std::string ExtractToolOutputSummaryText(std::string_view orig_content,
                                         bool is_error, int depth) {
  constexpr int kMaxUnwrapDepth = 3;
  const std::string_view trimmed = absl::StripAsciiWhitespace(orig_content);
  if (trimmed.empty()) return {};

  if (depth < kMaxUnwrapDepth && trimmed.front() == '{') {
    const json parsed = json::parse(trimmed, nullptr, false);
    if (parsed.is_object()) {
      if (is_error) {
        if (const json* err = JsonFieldPtr(parsed, "error")) {
          if (std::string s = UnwrapJsonNode(*err, {"message"}, true, depth);
              !s.empty()) {
            return s;
          }
        }
        for (const char* err_key : {"stderr", "message"}) {
          if (std::string s = UnwrapStringField(parsed, err_key, true, depth);
              !s.empty()) {
            return s;
          }
        }
      }

      if (const json* content_arr = JsonArrayPtr(parsed, "content")) {
        for (const auto& item : *content_arr) {
          if (!item.is_object()) continue;
          const json* type_field = JsonFieldPtr(item, "type");
          const bool is_text_item =
              type_field == nullptr ||
              (type_field->is_string() && *type_field == "text");
          if (is_text_item) {
            if (std::string s = UnwrapStringField(item, "text", is_error, depth);
                !s.empty()) {
              return s;
            }
          }
        }
      }

      if (const json* sc = JsonFieldPtr(parsed, "structuredContent")) {
        if (std::string s = UnwrapJsonNode(
                *sc,
                {"summary", "message", "text", "output", "result", "stdout",
                 "stderr", "error", "status", "title"},
                is_error, depth);
            !s.empty()) {
          return s;
        }
      }

      for (const char* key :
           {"summary", "message", "error", "text", "stdout", "stderr", "output",
            "result", "content"}) {
        if (std::string s = UnwrapStringField(parsed, key, is_error, depth);
            !s.empty()) {
          return s;
        }
      }

      if (const json* data = JsonFieldPtr(parsed, "data")) {
        if (std::string s = UnwrapJsonNode(
                *data,
                {"summary", "message", "text", "output", "result", "status",
                 "title"},
                is_error, depth);
            !s.empty()) {
          return s;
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

bool HasGenericLocatorSuffix(std::string_view key) {
  static constexpr std::string_view kSuffixes[] = {
      "_path", "_file", "_dir", "_uri", "_url", "_id",
  };
  for (std::string_view suffix : kSuffixes) {
    if (key.size() > suffix.size() && absl::EndsWith(key, suffix)) return true;
  }
  return false;
}

}  // namespace

bool IsToolErrorContent(std::string_view text) {
  const std::string_view trimmed = absl::StripAsciiWhitespace(text);
  if (trimmed.empty()) return false;
  if (trimmed.front() == '{') {
    const json parsed = json::parse(trimmed, nullptr, false);
    if (parsed.is_object()) {
      if (const json* err = JsonFieldPtr(parsed, "error")) {
        if ((err->is_string() && !err->get_ref<const std::string&>().empty()) ||
            (err->is_boolean() && err->get<bool>()) ||
            (err->is_object() && !err->empty())) {
          return true;
        }
      }
      for (const char* key : {"is_error", "isError"}) {
        if (JsonBool(parsed, key).value_or(false)) return true;
      }
      for (const char* key : {"ok", "success"}) {
        if (auto v = JsonBool(parsed, key); v.has_value() && !*v) return true;
      }
      for (const char* key : {"exit_code", "returncode"}) {
        if (auto v = JsonInt64(parsed, key); v.has_value() && *v != 0) {
          return true;
        }
      }
      return false;
    }
  }

  const std::string first_lower =
      absl::AsciiStrToLower(FirstNonEmptyLine(trimmed));
  for (std::string_view prefix :
       {"error:", "fatal:", "exception:", "traceback"}) {
    if (absl::StartsWith(first_lower, prefix)) return true;
  }
  return false;
}

// Extracts lightweight recoverable locator pointers from paired
// assistant.tool_calls JSON arguments in deterministic priority order:
// 1) core generic locator keys, 2) generic *_path/*_file/*_dir/*_uri/*_url/*_id
// suffix keys, 3) secondary generic keys.
std::string ExtractToolArgPointers(std::string_view canonical_args,
                                   std::size_t max_chars) {
  const json parsed = json::parse(canonical_args, nullptr, false);
  if (!parsed.is_object()) return {};

  static constexpr std::string_view kCoreKeys[] = {
      "path",     "file",     "filepath", "file_path", "target_file",
      "dir",      "directory", "cwd",     "uri",       "url",
      "endpoint", "resource", "id",
  };
  static constexpr std::string_view kSecondaryKeys[] = {
      "name", "key", "target", "query", "pattern", "command", "cmd",
  };

  std::string out;
  std::size_t count = 0;
  std::unordered_set<std::string_view> emitted;
  auto try_append = [&](std::string_view key, const json& value) -> bool {
    if (count >= 3) return false;
    if (emitted.contains(key)) return true;
    const std::string val = ScalarJsonToCompactString(value, 48);
    if (val.empty()) return true;
    const std::string entry = absl::StrCat(key, "=", val);
    if (!out.empty() && out.size() + 1 + entry.size() > max_chars) return false;
    if (!out.empty()) out.push_back(',');
    out.append(entry);
    emitted.insert(key);
    ++count;
    return count < 3;
  };

  for (std::string_view key : kCoreKeys) {
    if (const json* v = JsonFieldPtr(parsed, key)) {
      if (!try_append(key, *v)) break;
    }
  }
  if (count < 3) {
    for (auto it = parsed.begin(); it != parsed.end(); ++it) {
      if (!HasGenericLocatorSuffix(it.key())) continue;
      if (!try_append(it.key(), it.value())) break;
    }
  }
  if (count < 3) {
    for (std::string_view key : kSecondaryKeys) {
      if (const json* v = JsonFieldPtr(parsed, key)) {
        if (!try_append(key, *v)) break;
      }
    }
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
  if (!arg_pointers.empty()) absl::StrAppend(&out, " | ref=", arg_pointers);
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
  if (!arg_pointers.empty()) absl::StrAppend(&out, " | ref=", arg_pointers);
  absl::StrAppend(&out, " | superseded_by=",
                  superseded_by.empty() ? "newer" : superseded_by,
                  " | orig_chars=", orig_chars, "]");
  return out;
}

}  // namespace agentflow::openai::compaction_internal
