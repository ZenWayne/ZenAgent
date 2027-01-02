// agentflow/inference/openai/observation_masker.cc
#include "agentflow/inference/openai/observation_masker.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"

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

bool IsImagePart(const json& part) {
  if (!part.is_object()) return false;
  const std::string_view type = JsonStringView(part, "type");
  if (type == "image_ref") {
    auto key = JsonStringOpt(part, "key");
    return key.has_value() && !absl::StripAsciiWhitespace(*key).empty();
  }
  return type == "image_url";
}

std::optional<std::string> ExtractImagePartRef(const json& part) {
  if (!part.is_object()) return std::nullopt;
  const std::string_view type = JsonStringView(part, "type");
  if (type == "image_ref") {
    if (auto key = JsonStringOpt(part, "key")) {
      const std::string_view trimmed = absl::StripAsciiWhitespace(*key);
      if (!trimmed.empty()) return std::string(trimmed);
    }
    return std::nullopt;
  }
  if (type == "image_url") {
    if (const json* img = JsonObjectPtr(part, "image_url")) {
      if (auto url = JsonStringOpt(*img, "url"); url && !url->empty()) {
        const std::string_view trimmed = absl::StripAsciiWhitespace(*url);
        if (!trimmed.empty() && !absl::StartsWithIgnoreCase(trimmed, "data:")) {
          return Snippet(trimmed, 96);
        }
      }
    }
    return std::string("image_url");
  }
  return std::nullopt;
}

bool HasImagePart(const json& msg) {
  const json* content = JsonArrayPtr(msg, "content");
  if (content == nullptr || content->empty()) return false;
  return std::any_of(content->begin(), content->end(), IsImagePart);
}

// Strict content check for synthetic user messages emitted by
// BuildToolAttachedImagesMessage: every text block must start with
// kToolImageAttachmentPrefix, at least one image_ref/image_url must exist, and
// no unknown part types may be present.
bool IsToolAttachedImageMessage(const json& msg) {
  if (RoleOf(msg) != "user") return false;
  const json* content = JsonArrayPtr(msg, "content");
  if (content == nullptr || content->empty()) return false;

  bool has_image = false;
  bool has_attachment_marker = false;
  for (const auto& part : *content) {
    if (!part.is_object()) return false;
    const std::string_view type = JsonStringView(part, "type");
    if (type == "image_ref" || type == "image_url") {
      if (!IsImagePart(part)) return false;
      has_image = true;
    } else if (type == "text") {
      const std::string_view trimmed =
          absl::StripAsciiWhitespace(JsonStringView(part, "text"));
      if (!absl::StartsWithIgnoreCase(trimmed, kToolImageAttachmentPrefix)) {
        return false;
      }
      has_attachment_marker = true;
    } else {
      return false;
    }
  }
  return has_image && has_attachment_marker;
}

std::string FormatMaskedToolImagePlaceholder(const json& content,
                                             std::string_view tool_name) {
  std::string out;
  for (const auto& part : content) {
    auto ref = ExtractImagePartRef(part);
    if (!ref.has_value()) continue;
    if (!out.empty()) out.push_back('\n');
    if (!tool_name.empty()) {
      absl::StrAppend(&out, kMaskedToolImagePrefix, ": ", *ref, ", call ",
                      tool_name, "() again if needed]");
    } else {
      absl::StrAppend(&out, kMaskedToolImagePrefix, ": ", *ref,
                      ", re-run tool if needed]");
    }
  }
  return out;
}

std::string FormatArchivedUserImageContent(const json& content) {
  std::string out;
  for (const auto& part : content) {
    if (!part.is_object()) continue;
    const std::string_view type = JsonStringView(part, "type");
    if (type == "text") {
      if (auto text = JsonStringOpt(part, "text"); text && !text->empty()) {
        if (!out.empty()) out.push_back('\n');
        out.append(*text);
      }
    } else if (auto ref = ExtractImagePartRef(part)) {
      if (!out.empty()) out.push_back('\n');
      absl::StrAppend(&out, kArchivedUserImagePrefix, ": ", *ref,
                      ", call read() if you need to re-inspect pixels]");
    }
  }
  return out;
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

struct ToolImageMsgInfo {
  std::size_t msg_index = 0;
  std::size_t batch_index = 0;
  std::string tool_name;
  bool has_batch = false;
  long long orig_tokens = 0;
};

struct UserImageMsgInfo {
  std::size_t msg_index = 0;
  std::size_t user_turn_index = 0;
  long long orig_tokens = 0;
};

struct MaskingScan {
  std::vector<ToolMsgInfo> tool_infos;
  std::vector<ToolImageMsgInfo> tool_image_infos;
  std::vector<UserImageMsgInfo> user_image_infos;
  std::size_t batch_count = 0;
  std::size_t human_user_turn_count = 0;
};

struct Replacement {
  std::size_t msg_index = 0;
  std::string new_content;
};

MaskingScan ScanMaskingCandidates(const std::vector<json>& body,
                                  std::size_t scan_start,
                                  const ContextCompactionConfig& config) {
  MaskingScan scan;
  std::unordered_map<std::string, ToolCallMeta> call_meta_by_id;

  for (std::size_t i = scan_start; i < body.size(); ++i) {
    const auto& msg = body[i];
    const std::string_view role = RoleOf(msg);
    if (role == "assistant") {
      if (const json* calls = JsonArrayPtr(msg, "tool_calls");
          calls != nullptr && !calls->empty()) {
        const std::size_t current_batch = scan.batch_count++;
        for (const auto& call : *calls) {
          auto id = JsonStringOpt(call, "id");
          if (!id.has_value() || id->empty()) continue;
          ToolCallMeta meta;
          meta.batch_index = current_batch;
          if (const json* fn = JsonObjectPtr(call, "function")) {
            if (auto name = JsonStringOpt(*fn, "name")) {
              meta.tool_name = std::string(*name);
            }
            if (auto args = JsonStringOpt(*fn, "arguments")) {
              meta.canonical_args = CanonicalizeArguments(*args);
            }
          }
          call_meta_by_id[std::string(*id)] = std::move(meta);
        }
      }
      continue;
    }

    if (role == "tool") {
      ToolMsgInfo info;
      info.msg_index = i;
      if (auto call_id = JsonStringOpt(msg, "tool_call_id")) {
        info.call_id = std::string(*call_id);
        if (auto it = call_meta_by_id.find(info.call_id);
            it != call_meta_by_id.end()) {
          info.tool_name = it->second.tool_name;
          info.canonical_args = it->second.canonical_args;
          info.batch_index = it->second.batch_index;
          info.has_batch = true;
        }
      }
      if (auto content = JsonStringOpt(msg, "content")) {
        info.is_string_content = true;
        info.orig_chars = content->size();
        info.already_masked = IsAlreadyMaskedToolContent(*content);
        if (!info.already_masked) {
          info.is_error = IsToolErrorContent(*content);
        }
      }
      info.orig_tokens = EstimateMessageTokens(msg);
      scan.tool_infos.push_back(std::move(info));
      continue;
    }

    if (role == "user") {
      // Two-factor guard: a tool-injected image message must both immediately
      // follow a tool message and match the canonical attachment structure.
      if (!scan.tool_infos.empty() &&
          scan.tool_infos.back().msg_index == i - 1 &&
          IsToolAttachedImageMessage(msg)) {
        const auto& prev_tool = scan.tool_infos.back();
        std::string batch_tool_name = prev_tool.tool_name;
        if (prev_tool.has_batch && !batch_tool_name.empty()) {
          for (std::size_t k = scan.tool_infos.size(); k > 0; --k) {
            const auto& ti = scan.tool_infos[k - 1];
            if (!ti.has_batch || ti.batch_index != prev_tool.batch_index) break;
            if (ti.tool_name != batch_tool_name) {
              batch_tool_name.clear();
              break;
            }
          }
        }
        scan.tool_image_infos.push_back({i, prev_tool.batch_index,
                                         std::move(batch_tool_name),
                                         prev_tool.has_batch,
                                         EstimateMessageTokens(msg)});
        continue;
      }
      if (!IsCompactionSummaryMessage(msg) &&
          !IsSyntheticUserMessage(msg, config)) {
        const std::size_t turn_idx = scan.human_user_turn_count++;
        if (HasImagePart(msg)) {
          scan.user_image_infos.push_back(
              {i, turn_idx, EstimateMessageTokens(msg)});
        }
      }
    }
  }
  return scan;
}

void MarkProtectedToolMessages(std::vector<ToolMsgInfo>* tool_infos,
                               std::size_t protected_batch_floor,
                               const ContextCompactionConfig& config) {
  long long protected_tokens = 0;
  for (std::size_t idx = tool_infos->size(); idx > 0; --idx) {
    auto& info = (*tool_infos)[idx - 1];
    if (info.has_batch && info.batch_index >= protected_batch_floor) {
      info.is_protected = true;
      protected_tokens += info.orig_tokens;
    }
  }
  bool budget_exhausted = false;
  for (std::size_t idx = tool_infos->size(); idx > 0; --idx) {
    auto& info = (*tool_infos)[idx - 1];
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
}

std::pair<std::vector<Replacement>, long long> BuildTextToolReplacements(
    const std::vector<json>& body, const std::vector<ToolMsgInfo>& tool_infos,
    const ContextCompactionConfig& config) {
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
        body[info.msg_index]["content"].get_ref<const std::string&>();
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
  return {std::move(replacements), total_saved};
}

std::pair<std::vector<Replacement>, long long> BuildImageReplacements(
    const std::vector<json>& body, const MaskingScan& scan,
    std::size_t protected_batch_floor, const ContextCompactionConfig& config) {
  std::vector<Replacement> replacements;
  long long total_saved = 0;

  for (const auto& info : scan.tool_image_infos) {
    if (info.has_batch && info.batch_index >= protected_batch_floor) continue;
    std::string placeholder = FormatMaskedToolImagePlaceholder(
        body[info.msg_index]["content"], info.tool_name);
    if (placeholder.empty()) continue;
    const long long after_tokens = 4 + EstimateTextTokens(placeholder);
    total_saved += std::max<long long>(0, info.orig_tokens - after_tokens);
    replacements.push_back({info.msg_index, std::move(placeholder)});
  }

  const std::size_t protected_user_turn_floor =
      (config.protect_recent_user_image_turns >= scan.human_user_turn_count)
          ? 0
          : (scan.human_user_turn_count -
             config.protect_recent_user_image_turns);
  for (const auto& info : scan.user_image_infos) {
    if (info.user_turn_index >= protected_user_turn_floor) continue;
    std::string placeholder =
        FormatArchivedUserImageContent(body[info.msg_index]["content"]);
    if (placeholder.empty()) continue;
    const long long after_tokens = 4 + EstimateTextTokens(placeholder);
    total_saved += std::max<long long>(0, info.orig_tokens - after_tokens);
    replacements.push_back({info.msg_index, std::move(placeholder)});
  }

  return {std::move(replacements), total_saved};
}

}  // namespace

MaskingOutcome ApplyObservationMasking(std::vector<json>* body,
                                       std::size_t scan_start,
                                       const ContextCompactionConfig& config) {
  if (body == nullptr || !config.enable_observation_masking ||
      scan_start >= body->size()) {
    return {};
  }

  MaskingScan scan = ScanMaskingCandidates(*body, scan_start, config);
  if (scan.tool_infos.empty() && scan.tool_image_infos.empty() &&
      scan.user_image_infos.empty()) {
    return {};
  }

  const std::size_t protected_batch_floor =
      (config.protect_recent_tool_batches >= scan.batch_count)
          ? 0
          : (scan.batch_count - config.protect_recent_tool_batches);
  MarkProtectedToolMessages(&scan.tool_infos, protected_batch_floor, config);

  auto [text_replacements, text_saved] =
      BuildTextToolReplacements(*body, scan.tool_infos, config);
  auto [image_replacements, image_saved] =
      BuildImageReplacements(*body, scan, protected_batch_floor, config);

  const long long min_prune =
      std::max<long long>(1, config.min_tool_prune_tokens);
  const bool apply_text =
      !text_replacements.empty() && text_saved >= min_prune;
  const bool apply_images = !image_replacements.empty();
  if (!apply_text && !apply_images) {
    return {};
  }

  MaskingOutcome outcome;
  const std::size_t total_count =
      (apply_text ? text_replacements.size() : 0) +
      (apply_images ? image_replacements.size() : 0);
  outcome.masked_count = total_count;
  outcome.tokens_saved =
      (apply_text ? text_saved : 0) + (apply_images ? image_saved : 0);
  outcome.original_contents.reserve(total_count);

  auto apply_batch = [&](std::vector<Replacement>& batch) {
    for (auto& r : batch) {
      auto& content_ref = (*body)[r.msg_index]["content"];
      outcome.original_contents.push_back(
          {r.msg_index, std::move(content_ref)});
      content_ref = std::move(r.new_content);
    }
  };
  if (apply_text) apply_batch(text_replacements);
  if (apply_images) apply_batch(image_replacements);
  return outcome;
}

}  // namespace agentflow::openai::compaction_internal
