// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/inference/model_catalog_test.cc
#include "agentflow/inference/model_catalog.h"

#include <gtest/gtest.h>

#include "absl/status/status.h"

namespace agentflow {
namespace {

ModelCatalog BuildMultiFamilyCatalog() {
  ModelCatalog catalog;
  EXPECT_TRUE(
      catalog
          .RegisterAll({
              {.name = "deepseek-chat",
               .family = "deepseek",
               .supports_vision = false,
               .vision_fallback = "deepseek-vl2"},
              {.name = "deepseek-reasoner",
               .family = "deepseek",
               .supports_vision = false,
               .vision_fallback = ""},
              {.name = "deepseek-vl2",
               .family = "deepseek",
               .supports_vision = true,
               .vision_fallback = ""},
              {.name = "gemini-2.5-flash",
               .family = "gemini",
               .supports_vision = true,
               .vision_fallback = ""},
              {.name = "gemini-2.5-pro",
               .family = "gemini",
               .supports_vision = true,
               .vision_fallback = ""},
              {.name = "qwen-coder-plus",
               .family = "qwen",
               .supports_vision = false,
               .vision_fallback = "qwen-vl-max"},
              {.name = "qwen-vl-plus",
               .family = "qwen",
               .supports_vision = true,
               .vision_fallback = ""},
              {.name = "qwen-vl-max",
               .family = "qwen",
               .supports_vision = true,
               .vision_fallback = ""},
              {.name = "legacy-text-only",
               .family = "legacy",
               .supports_vision = false,
               .vision_fallback = ""},
          })
          .ok());
  return catalog;
}

TEST(ModelCatalogTest, ValidatesMetadataAndSupportsAtomicBatchRegistration) {
  ModelCatalog catalog;
  EXPECT_TRUE(absl::IsInvalidArgument(
      catalog.Register({.name = "", .family = "gemini"})));
  EXPECT_TRUE(absl::IsInvalidArgument(
      catalog.Register({.name = "bad model", .family = "gemini"})));
  EXPECT_TRUE(absl::IsInvalidArgument(
      catalog.Register({.name = "gemini-2.5-flash", .family = ""})));
  EXPECT_TRUE(absl::IsInvalidArgument(
      catalog.Register({.name = "gemini-2.5-flash", .family = "bad family"})));
  EXPECT_TRUE(absl::IsInvalidArgument(
      catalog.Register({.name = "deepseek-chat",
                        .family = "deepseek",
                        .supports_vision = false,
                        .vision_fallback = "bad fallback"})));
  // Non-vision model naming itself as its own vision fallback is nonsensical.
  EXPECT_TRUE(absl::IsInvalidArgument(
      catalog.Register({.name = "deepseek-chat",
                        .family = "deepseek",
                        .supports_vision = false,
                        .vision_fallback = "deepseek-chat"})));
  EXPECT_TRUE(catalog.empty());

  // RegisterAll is atomic: one invalid entry aborts the entire batch.
  EXPECT_TRUE(absl::IsInvalidArgument(catalog.RegisterAll({
      {.name = "gemini-2.5-flash",
       .family = "gemini",
       .supports_vision = true},
      {.name = "invalid\nname", .family = "gemini"},
  })));
  EXPECT_TRUE(catalog.empty());
}

TEST(ModelCatalogTest,
     PriorityOrderHonorsUserLockOverTurnOverrideOverAgentDefault) {
  const ModelCatalog catalog = BuildMultiFamilyCatalog();

  // 1. User locked model wins unconditionally over System 1 turn_model_override
  //    and Agent default_model.
  {
    const auto res = ResolveEffectiveModel(
        catalog, ModelResolutionInput{
                     .user_locked_model = "deepseek-chat",
                     .turn_model_override = "gemini-2.5-pro",
                     .default_model = "gemini-2.5-flash",
                     .has_image = false,
                 });
    EXPECT_EQ(res.source, ModelSelectionSource::kUserLocked);
    EXPECT_EQ(res.base_model, "deepseek-chat");
    EXPECT_EQ(res.effective_model, "deepseek-chat");
    EXPECT_FALSE(res.vision_degraded);
  }

  // 2. Even if user_locked_model is corrupted, automatic turn_model_override
  //    must NEVER hijack a locked session; falls back only to default_model.
  {
    const auto res = ResolveEffectiveModel(
        catalog, ModelResolutionInput{
                     .user_locked_model = "corrupt model",
                     .turn_model_override = "gemini-2.5-pro",
                     .default_model = "gemini-2.5-flash",
                     .has_image = false,
                 });
    EXPECT_EQ(res.source, ModelSelectionSource::kDefault);
    EXPECT_EQ(res.effective_model, "gemini-2.5-flash");
  }

  // 3. Without user lock, System 1 turn_model_override beats default_model.
  {
    const auto res = ResolveEffectiveModel(
        catalog, ModelResolutionInput{
                     .user_locked_model = "",
                     .turn_model_override = "gemini-2.5-pro",
                     .default_model = "deepseek-chat",
                     .has_image = false,
                 });
    EXPECT_EQ(res.source, ModelSelectionSource::kTurnOverride);
    EXPECT_EQ(res.base_model, "gemini-2.5-pro");
    EXPECT_EQ(res.effective_model, "gemini-2.5-pro");
    EXPECT_FALSE(res.vision_degraded);
  }

  // 4. Malformed System 1 turn_model_override fails open to default_model.
  {
    const auto res = ResolveEffectiveModel(
        catalog, ModelResolutionInput{
                     .user_locked_model = "",
                     .turn_model_override = "bad\tmodel",
                     .default_model = "deepseek-chat",
                     .has_image = false,
                 });
    EXPECT_EQ(res.source, ModelSelectionSource::kDefault);
    EXPECT_EQ(res.effective_model, "deepseek-chat");
  }

  // 5. All empty yields kNone.
  {
    const auto res = ResolveEffectiveModel(catalog, ModelResolutionInput{});
    EXPECT_EQ(res.source, ModelSelectionSource::kNone);
    EXPECT_TRUE(res.effective_model.empty());
  }
}

TEST(ModelCatalogTest,
     VisionCapableModelOrTextTurnUsesTargetModelDirectlyWithoutDegrading) {
  const ModelCatalog catalog = BuildMultiFamilyCatalog();

  // Text-only turn on a non-vision model: keeps `qwen-coder-plus` directly.
  {
    const auto res = ResolveEffectiveModel(
        catalog, /*user_locked_model=*/"qwen-coder-plus",
        /*turn_model_override=*/"", /*default_model=*/"gemini-2.5-flash",
        /*has_image=*/false);
    EXPECT_EQ(res.effective_model, "qwen-coder-plus");
    EXPECT_FALSE(res.vision_degraded);
  }

  // Multimodal turn on a vision-capable model: keeps `gemini-2.5-pro` directly.
  {
    const auto res = ResolveEffectiveModel(
        catalog, /*user_locked_model=*/"",
        /*turn_model_override=*/"gemini-2.5-pro",
        /*default_model=*/"gemini-2.5-flash", /*has_image=*/true);
    EXPECT_EQ(res.effective_model, "gemini-2.5-pro");
    EXPECT_FALSE(res.vision_degraded);
  }
}

TEST(ModelCatalogTest,
     ImageTurnOnNonVisionModelDegradesStrictlyWithinSameFamily) {
  const ModelCatalog catalog = BuildMultiFamilyCatalog();

  // Explicit `vision_fallback` within same family ("qwen-coder-plus" ->
  // "qwen-vl-max", NOT the earlier-registered "qwen-vl-plus").
  {
    const auto res = ResolveEffectiveModel(
        catalog, ModelResolutionInput{
                     .user_locked_model = "qwen-coder-plus",
                     .turn_model_override = "gemini-2.5-pro",
                     .default_model = "gemini-2.5-flash",
                     .has_image = true,
                 });
    EXPECT_EQ(res.source, ModelSelectionSource::kUserLocked);
    EXPECT_EQ(res.base_model, "qwen-coder-plus");
    EXPECT_EQ(res.effective_model, "qwen-vl-max");
    EXPECT_TRUE(res.vision_degraded);
  }

  // Omitted `vision_fallback` scans the same family ("deepseek-reasoner" ->
  // "deepseek-vl2", never crossing into "gemini" or "qwen").
  {
    const auto res = ResolveEffectiveModel(
        catalog, ModelResolutionInput{
                     .user_locked_model = "deepseek-reasoner",
                     .turn_model_override = "gemini-2.5-flash",
                     .default_model = "gemini-2.5-flash",
                     .has_image = true,
                 });
    EXPECT_EQ(res.source, ModelSelectionSource::kUserLocked);
    EXPECT_EQ(res.base_model, "deepseek-reasoner");
    EXPECT_EQ(res.effective_model, "deepseek-vl2");
    EXPECT_TRUE(res.vision_degraded);
  }

  // Family with no vision model at all ("legacy") stays in-family rather than
  // silently crossing to a foreign vendor.
  {
    const auto res = ResolveEffectiveModel(
        catalog, ModelResolutionInput{
                     .default_model = "legacy-text-only",
                     .has_image = true,
                 });
    EXPECT_EQ(res.base_model, "legacy-text-only");
    EXPECT_EQ(res.effective_model, "legacy-text-only");
    EXPECT_FALSE(res.vision_degraded);
  }
}

TEST(ModelCatalogTest, RejectsCrossFamilyOrNonVisionRegisteredFallbackTarget) {
  ModelCatalog catalog;
  ASSERT_TRUE(
      catalog
          .RegisterAll({
              // Misconfigured: points at a foreign family ("gemini").
              {.name = "deepseek-chat",
               .family = "deepseek",
               .supports_vision = false,
               .vision_fallback = "gemini-2.5-flash"},
              {.name = "deepseek-vl2",
               .family = "deepseek",
               .supports_vision = true},
              {.name = "gemini-2.5-flash",
               .family = "gemini",
               .supports_vision = true},
              // Misconfigured: points at a same-family model that ALSO lacks
              // vision.
              {.name = "qwen-a",
               .family = "qwen",
               .supports_vision = false,
               .vision_fallback = "qwen-b"},
              {.name = "qwen-b",
               .family = "qwen",
               .supports_vision = false},
          })
          .ok());

  // Must reject cross-family "gemini-2.5-flash" and instead pick same-family
  // "deepseek-vl2".
  const auto ds = ResolveEffectiveModel(
      catalog, ModelResolutionInput{
                   .user_locked_model = "deepseek-chat",
                   .has_image = true,
               });
  EXPECT_EQ(ds.effective_model, "deepseek-vl2");
  EXPECT_TRUE(ds.vision_degraded);

  // Must reject non-vision "qwen-b" and stay on "qwen-a" with vision_degraded
  // false since family "qwen" has no vision model registered here.
  const auto qw = ResolveEffectiveModel(
      catalog, ModelResolutionInput{
                   .default_model = "qwen-a",
                   .has_image = true,
               });
  EXPECT_EQ(qw.effective_model, "qwen-a");
  EXPECT_FALSE(qw.vision_degraded);
}

TEST(ModelCatalogTest, RejectsUnregisteredVisionFallbackTarget) {
  ModelCatalog catalog;
  ASSERT_TRUE(
      catalog
          .RegisterAll({
              // Points at an unregistered model name (could be a typo or
              // foreign family); must NOT bypass same-family registration check.
              {.name = "deepseek-chat",
               .family = "deepseek",
               .supports_vision = false,
               .vision_fallback = "unregistered-foreign-vl"},
              {.name = "deepseek-vl2",
               .family = "deepseek",
               .supports_vision = true},
              {.name = "solo-text",
               .family = "solo",
               .supports_vision = false,
               .vision_fallback = "unregistered-solo-vl"},
          })
          .ok());

  // Falls through to registered same-family "deepseek-vl2".
  const auto ds = ResolveEffectiveModel(
      catalog, ModelResolutionInput{
                   .user_locked_model = "deepseek-chat",
                   .has_image = true,
               });
  EXPECT_EQ(ds.effective_model, "deepseek-vl2");
  EXPECT_TRUE(ds.vision_degraded);

  // When no vision model is registered in family "solo", keeps "solo-text"
  // rather than routing to an unverified unregistered model name.
  const auto solo = ResolveEffectiveModel(
      catalog, ModelResolutionInput{
                   .default_model = "solo-text",
                   .has_image = true,
               });
  EXPECT_EQ(solo.effective_model, "solo-text");
  EXPECT_FALSE(solo.vision_degraded);
}

}  // namespace
}  // namespace agentflow
