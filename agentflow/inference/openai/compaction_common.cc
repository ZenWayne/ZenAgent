// agentflow/inference/openai/compaction_common.cc
#include "agentflow/inference/openai/compaction_common.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"

#include "agentflow/observability/json_log.h"

namespace agentflow::openai {

using json = nlohmann::json;

namespace compaction_internal {

std::string_view FirstNonEmptyLine(std::string_view text) {
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    const std::string_view line =
        nl == std::string_view::npos ? text.substr(pos)
                                     : text.substr(pos, nl - pos);
    const std::string_view trimmed = absl::StripAsciiWhitespace(line);
    if (!trimmed.empty()) return trimmed;
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  return {};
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

std::string_view RoleOf(const json& message) {
  return JsonStringView(message, "role").value_or(std::string_view{});
}

std::string ExtractReadableContent(const json& message) {
  const json* content = JsonFieldPtr(message, "content");
  if (content == nullptr) return {};
  if (content->is_string()) return content->get<std::string>();
  if (!content->is_array()) return {};

  std::string out;
  for (const auto& part : *content) {
    if (!part.is_object()) continue;
    const std::string_view type =
        JsonStringView(part, "type").value_or(std::string_view{});
    if (type == "text") {
      if (auto text = JsonStringView(part, "text")) {
        if (!out.empty()) out.push_back(' ');
        out.append(*text);
      }
    } else if (type == "image_ref" || type == "image_url") {
      if (!out.empty()) out.push_back(' ');
      out.append("[image]");
    }
  }
  return out;
}

bool IsCompactionSummaryMessage(const json& message) {
  if (RoleOf(message) != "user") return false;
  const std::string text = ExtractReadableContent(message);
  return absl::StartsWith(text, kSummaryHeader);
}

bool IsSyntheticUserMessage(const json& message,
                            const ContextCompactionConfig& config) {
  if (RoleOf(message) != "user" || IsCompactionSummaryMessage(message)) {
    return false;
  }
  const std::string text = ExtractReadableContent(message);
  const std::string_view trimmed = absl::StripAsciiWhitespace(text);
  if (trimmed.empty()) return false;

  if (!config.synthetic_user_prefixes.empty()) {
    for (const auto& prefix : config.synthetic_user_prefixes) {
      if (!prefix.empty() && absl::StartsWith(trimmed, prefix)) {
        return true;
      }
    }
    return false;
  }

  const std::string lower = absl::AsciiStrToLower(
      trimmed.substr(0, std::min<std::size_t>(trimmed.size(), 64)));
  static constexpr std::string_view kBuiltinPrefixes[] = {
      "[async_event",  "[async event",  "[system_event",
      "[system event", "<async_event",  "<system_event",
      "async_event:",
  };
  for (std::string_view prefix : kBuiltinPrefixes) {
    if (absl::StartsWith(lower, prefix)) return true;
  }

  if (trimmed.front() == '{') {
    const json parsed = json::parse(trimmed, nullptr, false);
    if (parsed.is_object()) {
      for (const char* key : {"type", "event_type"}) {
        if (auto kind_raw = JsonStringView(parsed, key)) {
          const std::string kind = absl::AsciiStrToLower(*kind_raw);
          if (kind == "async_event" || kind == "system_event") {
            return true;
          }
        }
      }
    }
  }
  return false;
}

}  // namespace compaction_internal

long long EstimateMessageTokens(const json& message) {
  using compaction_internal::EstimateTextTokens;
  using compaction_internal::JsonArrayPtr;
  using compaction_internal::JsonFieldPtr;
  using compaction_internal::JsonObjectPtr;
  using compaction_internal::JsonStringView;

  if (!message.is_object()) return 0;
  // Base per-message framing overhead (role + structural tokens).
  long long total = 4;

  if (const json* content = JsonFieldPtr(message, "content")) {
    if (content->is_string()) {
      total += EstimateTextTokens(content->get_ref<const std::string&>());
    } else if (content->is_array()) {
      for (const auto& part : *content) {
        if (!part.is_object()) continue;
        if (auto text = JsonStringView(part, "text")) {
          total += EstimateTextTokens(*text);
        } else if (auto type = JsonStringView(part, "type")) {
          if (*type == "image_ref" || *type == "image_url") {
            // Conservative placeholder budget for an inline image reference.
            total += 85;
          }
        }
      }
    }
  }

  if (auto reasoning = JsonStringView(message, "reasoning_content")) {
    total += EstimateTextTokens(*reasoning);
  }
  if (auto tool_call_id = JsonStringView(message, "tool_call_id")) {
    total += EstimateTextTokens(*tool_call_id);
  }
  if (const json* tool_calls = JsonArrayPtr(message, "tool_calls")) {
    for (const auto& call : *tool_calls) {
      if (!call.is_object()) continue;
      total += 4;
      if (auto id = JsonStringView(call, "id")) {
        total += EstimateTextTokens(*id);
      }
      if (const json* fn = JsonObjectPtr(call, "function")) {
        if (auto name = JsonStringView(*fn, "name")) {
          total += EstimateTextTokens(*name);
        }
        if (auto args = JsonStringView(*fn, "arguments")) {
          total += EstimateTextTokens(*args);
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

}  // namespace agentflow::openai
