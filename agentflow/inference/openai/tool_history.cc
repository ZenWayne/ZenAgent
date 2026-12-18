#include "agentflow/inference/openai/tool_history.h"

#include <algorithm>
#include <array>
#include <utility>

namespace agentflow::openai {
namespace {

using json = nlohmann::json;

const json* Member(const json& value, const char* name) {
  if (!value.is_object()) return nullptr;
  auto it = value.find(name);
  return it == value.end() ? nullptr : &*it;
}

std::string_view String(const json* value) {
  return value && value->is_string() ? value->get_ref<const std::string&>()
                                     : std::string_view{};
}

json ReadGeminiMetadata(const json& call) {
  const auto* extra = Member(call, "extra_content");
  const auto* google = extra ? Member(*extra, "google") : nullptr;
  const auto* signature = google ? Member(*google, "thought_signature") : nullptr;
  return String(signature).empty() ? json() : *signature;
}

struct FamilyAdapter {
  json (*read)(const json&);
  absl::Status (*write)(const json&, const ToolHistoryOrigin&, bool, json&);
};

const FamilyAdapter* AdapterFor(ModelFamily family);

absl::Status WriteGeminiStep(const json& source, const ToolHistoryOrigin& target,
                             bool current_turn, json& assistant) {
  auto& calls = assistant.at("tool_calls");
  const auto family = ParseModelFamily(String(Member(source, "family")));
  const bool native = family && AdapterFor(*family) == AdapterFor(target.family);
  const bool same_model = native && String(Member(source, "route")) == target.route &&
                          String(Member(source, "model")) == target.model;

  for (auto& call : calls) {
    if (!call.is_object()) continue;
    std::string_view signature;
    if (same_model) signature = String(Member(call, kToolHistoryMetadata));
    if (signature.empty() && current_turn && &call == &calls.front()) {
      if (!family || native) {
        return absl::FailedPreconditionError(
            "Gemini tool history is missing a compatible thought signature");
      }
      // Google accepts this value for a tool call produced by another family.
      signature = "skip_thought_signature_validator";
    }
    if (!signature.empty()) {
      call["extra_content"] = {{"google", {{"thought_signature", signature}}}};
    }
  }
  return absl::OkStatus();
}

absl::Status WriteDeepSeekStep(const json& source, const ToolHistoryOrigin&,
                               bool current_turn, json& assistant) {
  const auto family = ParseModelFamily(String(Member(source, "family")));
  if (current_turn && family && *family != ModelFamily::kDeepSeek &&
      !assistant.contains("reasoning_content")) {
    // DeepSeek requires the field on current-turn tool calls when thinking is
    // enabled. A foreign tool call has no DeepSeek reasoning to send.
    assistant["reasoning_content"] = "";
  }
  return absl::OkStatus();
}

constexpr FamilyAdapter kGemini{ReadGeminiMetadata, WriteGeminiStep};
constexpr FamilyAdapter kDeepSeek{nullptr, WriteDeepSeekStep};
struct FamilyEntry {
  std::string_view name;
  ModelFamily family;
  const FamilyAdapter* adapter;
};

constexpr std::array kFamilies{
    FamilyEntry{"generic", ModelFamily::kGeneric, nullptr},
    FamilyEntry{"gemini-3", ModelFamily::kGemini3, &kGemini},
    FamilyEntry{"gemini-4", ModelFamily::kGemini4, &kGemini},
    FamilyEntry{"deepseek", ModelFamily::kDeepSeek, &kDeepSeek},
};

const FamilyAdapter* AdapterFor(ModelFamily family) {
  for (const auto& entry : kFamilies) {
    if (entry.family == family) return entry.adapter;
  }
  return nullptr;
}

bool StartsUserTurn(const json& message) {
  if (String(Member(message, "role")) != "user") return false;
  const auto* content = Member(message, "content");
  if (!content) return false;
  if (!String(content).empty()) return true;
  return content->is_array() &&
         std::any_of(content->begin(), content->end(), [](const json& part) {
           return !String(Member(part, "text")).empty() ||
                  Member(part, "image_url") != nullptr;
         });
}

}  // namespace

std::optional<ModelFamily> ParseModelFamily(std::string_view name) {
  for (const auto& entry : kFamilies) {
    if (entry.name == name) return entry.family;
  }
  return std::nullopt;
}

json EncodeToolHistoryOrigin(const ToolHistoryOrigin& origin) {
  for (const auto& entry : kFamilies) {
    if (entry.family == origin.family) {
      return {{"family", entry.name}, {"route", origin.route}, {"model", origin.model}};
    }
  }
  return json::object();
}

json ReadToolHistoryMetadata(ModelFamily family, const json& call) {
  const auto* adapter = AdapterFor(family);
  return adapter && adapter->read ? adapter->read(call) : json();
}

absl::Status AdaptToolHistory(const ToolHistoryOrigin& target,
                              std::vector<json>& messages) {
  const auto* adapter = AdapterFor(target.family);
  const auto latest_user = std::find_if(messages.rbegin(), messages.rend(), StartsUserTurn);
  const auto current_start = latest_user == messages.rend()
                                 ? messages.begin() : latest_user.base();
  for (auto it = messages.begin(); it != messages.end(); ++it) {
    if (String(Member(*it, "role")) != "assistant") continue;
    auto origin = it->find(kToolHistoryOrigin);
    auto calls = it->find("tool_calls");
    if (calls != it->end() && calls->is_array() && !calls->empty()) {
      if (adapter) {
        const json empty;
        auto status = adapter->write(origin == it->end() ? empty : *origin,
                                     target, it >= current_start, *it);
        if (!status.ok()) return status;
      }
      for (auto& call : *calls) {
        if (call.is_object()) call.erase(kToolHistoryMetadata);
      }
    }
    if (origin != it->end()) it->erase(origin);
  }
  return absl::OkStatus();
}

}  // namespace agentflow::openai
