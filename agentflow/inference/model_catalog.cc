// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/inference/model_catalog.cc
#include "agentflow/inference/model_catalog.h"

#include <utility>

#include "absl/strings/str_cat.h"

#include "agentflow/inference/model_name.h"

namespace agentflow {
namespace {

absl::Status ValidateModelEntry(const ModelEntry& entry) {
  if (auto s = ValidateModelName(entry.name); !s.ok()) return s;
  if (auto s = ValidatePrintableToken(entry.family, "family", 64); !s.ok()) {
    return s;
  }
  if (!entry.vision_fallback.empty()) {
    if (auto s = ValidateModelName(entry.vision_fallback); !s.ok()) {
      return absl::InvalidArgumentError(
          absl::StrCat("invalid vision_fallback: ", s.message()));
    }
    if (!entry.supports_vision && entry.vision_fallback == entry.name) {
      return absl::InvalidArgumentError(
          "non-vision model cannot name itself as vision_fallback");
    }
  }
  return absl::OkStatus();
}

}  // namespace

absl::Status ModelCatalog::Register(ModelEntry entry) {
  if (auto s = ValidateModelEntry(entry); !s.ok()) return s;
  auto it = index_by_name_.find(entry.name);
  if (it != index_by_name_.end()) {
    entries_[it->second] = std::move(entry);
    return absl::OkStatus();
  }
  const size_t idx = entries_.size();
  index_by_name_.emplace(entry.name, idx);
  entries_.push_back(std::move(entry));
  return absl::OkStatus();
}

absl::Status ModelCatalog::RegisterAll(
    std::initializer_list<ModelEntry> entries) {
  for (const auto& e : entries) {
    if (auto s = ValidateModelEntry(e); !s.ok()) return s;
  }
  for (const auto& e : entries) {
    if (auto s = Register(e); !s.ok()) return s;
  }
  return absl::OkStatus();
}

const ModelEntry* ModelCatalog::Find(std::string_view name) const noexcept {
  auto it = index_by_name_.find(name);
  if (it == index_by_name_.end()) return nullptr;
  return &entries_[it->second];
}

bool ModelCatalog::Contains(std::string_view name) const noexcept {
  return Find(name) != nullptr;
}

std::vector<ModelEntry> ModelCatalog::EntriesForFamily(
    std::string_view family) const {
  std::vector<ModelEntry> out;
  for (const auto& entry : entries_) {
    if (entry.family == family) out.push_back(entry);
  }
  return out;
}

ModelResolutionResult ResolveEffectiveModel(
    const ModelCatalog& catalog, std::string_view user_locked_model,
    std::string_view turn_model_override, std::string_view default_model,
    bool has_image) {
  ModelResolutionResult out;

  // Step 1: Base model priority:
  //   user_locked_model > turn_model_override > default_model.
  // When `user_locked_model` is non-empty, automatic `turn_model_override` is
  // NEVER allowed to override it (even if `user_locked_model` is malformed, in
  // which case we fall back only to a valid `default_model`).
  if (!user_locked_model.empty()) {
    if (ValidateModelName(user_locked_model).ok()) {
      out.base_model = std::string(user_locked_model);
      out.source = ModelSelectionSource::kUserLocked;
    } else if (!default_model.empty() &&
               ValidateModelName(default_model).ok()) {
      out.base_model = std::string(default_model);
      out.source = ModelSelectionSource::kDefault;
    } else {
      return out;
    }
  } else if (!turn_model_override.empty() &&
             ValidateModelName(turn_model_override).ok()) {
    out.base_model = std::string(turn_model_override);
    out.source = ModelSelectionSource::kTurnOverride;
  } else if (!default_model.empty() &&
             ValidateModelName(default_model).ok()) {
    out.base_model = std::string(default_model);
    out.source = ModelSelectionSource::kDefault;
  } else {
    return out;
  }

  out.effective_model = out.base_model;

  // Step 2: Same-family multimodal fallback.
  if (!has_image) return out;

  const ModelEntry* base = catalog.Find(out.base_model);
  if (base == nullptr || base->supports_vision) return out;

  // 2a. Explicit vision_fallback on `base`: accepted ONLY when registered in
  //     `catalog` within the exact same `base->family` and with
  //     `supports_vision == true`, so an unregistered or misconfigured target
  //     can never silently cross families or route to a non-vision model.
  if (!base->vision_fallback.empty()) {
    const ModelEntry* fb = catalog.Find(base->vision_fallback);
    if (fb != nullptr && fb->family == base->family && fb->supports_vision) {
      out.effective_model = fb->name;
      out.vision_degraded = (out.effective_model != out.base_model);
      return out;
    }
  }

  // 2b. Scan registered models in the exact same `base->family` in registration
  //     order for the first vision-capable model.
  for (const auto& candidate : catalog.entries()) {
    if (candidate.family == base->family && candidate.supports_vision) {
      out.effective_model = candidate.name;
      out.vision_degraded = (out.effective_model != out.base_model);
      return out;
    }
  }

  // No vision model exists in `base->family`; never cross families silently.
  return out;
}

ModelResolutionResult ResolveEffectiveModel(const ModelCatalog& catalog,
                                            const ModelResolutionInput& input) {
  return ResolveEffectiveModel(catalog, input.user_locked_model,
                               input.turn_model_override, input.default_model,
                               input.has_image);
}

}  // namespace agentflow
