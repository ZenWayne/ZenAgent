// agentflow/inference/openai/observation_masker.cc
#include "agentflow/inference/openai/observation_masker.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"

#include "agentflow/inference/openai/compaction_common.h"
#include "agentflow/inference/openai/tool_output_summary.h"

namespace agentflow::openai::compaction_internal {
namespace {

using json = nlohmann::json;

bool IsAlreadyMaskedToolContent(std::string_view text) {
  return absl::StartsWith(text, kMaskedToolPrefix) ||
         absl::StartsWith(text, kSupersededToolPrefix);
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
  const std::string lower = absl::AsciiStrToLower(tool_name);
  static const std::unordered_set<std::string_view> kExactReadTools = {
      "read",       "read_file",    "view_file",    "open_file",
      "load_file",  "read_skill",   "load_skill",   "list_dir",
      "list_files", "glob",         "grep",         "grep_search",
      "find_by_name", "search_files",
  };
  if (kExactReadTools.contains(lower)) return true;
  return absl::StartsWith(lower, "read_") || absl::StartsWith(lower, "view_") ||
         absl::StartsWith(lower, "list_") || absl::StartsWith(lower, "get_");
}

std::string CanonicalizeArguments(std::string_view args_raw) {
  const json parsed = json::parse(args_raw, nullptr, false);
  if (!parsed.is_discarded()) return parsed.dump();
  return CollapseWhitespace(args_raw);
}

}  // namespace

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
    const std::string_view role = RoleOf(msg);
    if (role == "assistant") {
      if (const json* calls = JsonArrayPtr(msg, "tool_calls");
          calls != nullptr && !calls->empty()) {
        const std::size_t current_batch = batch_count++;
        for (const auto& call : *calls) {
          auto id = JsonStringView(call, "id");
          if (!id.has_value() || id->empty()) continue;
          ToolCallMeta meta;
          meta.batch_index = current_batch;
          if (const json* fn = JsonObjectPtr(call, "function")) {
            if (auto name = JsonStringView(*fn, "name")) {
              meta.tool_name = std::string(*name);
            }
            if (auto args = JsonStringView(*fn, "arguments")) {
              meta.canonical_args = CanonicalizeArguments(*args);
            }
          }
          call_meta_by_id[std::string(*id)] = std::move(meta);
        }
      }
      continue;
    }
    if (role != "tool") continue;

    ToolMsgInfo info;
    info.msg_index = i;
    if (auto call_id = JsonStringView(msg, "tool_call_id")) {
      info.call_id = std::string(*call_id);
      if (auto it = call_meta_by_id.find(info.call_id);
          it != call_meta_by_id.end()) {
        info.tool_name = it->second.tool_name;
        info.canonical_args = it->second.canonical_args;
        info.batch_index = it->second.batch_index;
        info.has_batch = true;
      }
    }
    if (auto content = JsonStringView(msg, "content")) {
      info.is_string_content = true;
      info.orig_chars = content->size();
      info.already_masked = IsAlreadyMaskedToolContent(*content);
      if (!info.already_masked) {
        info.is_error = IsToolErrorContent(*content);
      }
    }
    info.orig_tokens = EstimateMessageTokens(msg);
    tool_infos.push_back(std::move(info));
  }

  if (tool_infos.empty()) return {};

  // Step 1: Reverse-order protection window (batches first, then token budget).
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
  };
  std::vector<Replacement> replacements;
  long long total_saved = 0;
  const std::size_t masked_summary_limit =
      config.max_masked_tool_summary_chars > 0
          ? config.max_masked_tool_summary_chars
          : (config.max_snippet_chars > 0 ? config.max_snippet_chars : 240);

  for (std::size_t idx = 0; idx < tool_infos.size(); ++idx) {
    const auto& info = tool_infos[idx];
    if (!info.is_string_content || info.already_masked) continue;
    if (info.orig_chars < config.min_maskable_tool_chars) continue;

    const auto& orig_content =
        (*body)[info.msg_index]["content"].get_ref<const std::string&>();
    const std::string arg_pointers =
        ExtractToolArgPointers(info.canonical_args);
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

    const long long delta =
        EstimateTextTokens(orig_content) - EstimateTextTokens(placeholder);
    if (delta <= 0) continue;
    replacements.push_back({info.msg_index, std::move(placeholder)});
    total_saved += delta;
  }

  const long long min_prune =
      std::max<long long>(1, config.min_tool_prune_tokens);
  if (replacements.empty() || total_saved < min_prune) {
    return {};
  }

  MaskingOutcome outcome;
  outcome.masked_count = replacements.size();
  outcome.tokens_saved = total_saved;
  outcome.original_contents.reserve(replacements.size());
  for (auto& r : replacements) {
    auto& content_ref =
        (*body)[r.msg_index]["content"].get_ref<std::string&>();
    outcome.original_contents.push_back({r.msg_index, std::move(content_ref)});
    content_ref = std::move(r.new_content);
  }
  return outcome;
}

}  // namespace agentflow::openai::compaction_internal
