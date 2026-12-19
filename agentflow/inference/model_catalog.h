// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/inference/model_catalog.h
//
// Registry of model capabilities and family metadata, paired with the pure
// two-step `ResolveEffectiveModel` decision rule:
//   1. Base model priority:
//        user_locked_model (explicit user choice / switch_model lock)
//          > turn_model_override (System 1 single-turn recommendation)
//          > default_model (Agent default)
//   2. Same-family multimodal fallback:
//        If `!has_image` or `M.supports_vision`, keep `M`.
//        Only when `has_image && !M.supports_vision`, degrade to a vision
//        model within `M.family` (never crossing into a foreign family).
#ifndef AGENTFLOW_INFERENCE_MODEL_CATALOG_H_
#define AGENTFLOW_INFERENCE_MODEL_CATALOG_H_

#include <cstddef>
#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "absl/status/status.h"

namespace agentflow {

struct ModelEntry {
  std::string name;
  std::string family;
  bool supports_vision = false;
  std::string vision_fallback;
};

class ModelCatalog {
 public:
  ModelCatalog() = default;

  // Registers or updates a model's metadata. Preserves insertion order for
  // deterministic family scanning when `vision_fallback` is omitted.
  absl::Status Register(ModelEntry entry);

  // Atomically validates and registers a batch of entries; leaves the catalog
  // unchanged if any entry is invalid.
  absl::Status RegisterAll(std::initializer_list<ModelEntry> entries);

  const ModelEntry* Find(std::string_view name) const noexcept;
  bool Contains(std::string_view name) const noexcept;

  std::vector<ModelEntry> EntriesForFamily(std::string_view family) const;

  const std::vector<ModelEntry>& entries() const noexcept { return entries_; }
  size_t size() const noexcept { return entries_.size(); }
  bool empty() const noexcept { return entries_.empty(); }

 private:
  struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
      return std::hash<std::string_view>{}(sv);
    }
  };

  std::vector<ModelEntry> entries_;
  std::unordered_map<std::string, size_t, TransparentStringHash,
                     std::equal_to<>>
      index_by_name_;
};

enum class ModelSelectionSource {
  kNone,
  kUserLocked,
  kTurnOverride,
  kDefault,
};

struct ModelResolutionInput {
  // Priority 1 (highest): user explicit choice or `switch_model` lock.
  // Never overridden by automatic System 1 routing.
  std::string user_locked_model;

  // Priority 2: System 1 single-turn model recommendation.
  std::string turn_model_override;

  // Priority 3: Agent default model.
  std::string default_model;

  // True when the current request contains image content.
  bool has_image = false;
};

struct ModelResolutionResult {
  // Final model selected after applying both priority and vision fallback.
  std::string effective_model;
  // Base model selected by Step 1 before checking vision capability.
  std::string base_model;
  ModelSelectionSource source = ModelSelectionSource::kNone;
  // True iff Step 2 switched `base_model` to a same-family vision model.
  bool vision_degraded = false;
};

// Pure two-step model resolution function. No I/O, no mutation.
ModelResolutionResult ResolveEffectiveModel(const ModelCatalog& catalog,
                                            const ModelResolutionInput& input);

ModelResolutionResult ResolveEffectiveModel(
    const ModelCatalog& catalog, std::string_view user_locked_model,
    std::string_view turn_model_override, std::string_view default_model,
    bool has_image);

}  // namespace agentflow

#endif  // AGENTFLOW_INFERENCE_MODEL_CATALOG_H_
