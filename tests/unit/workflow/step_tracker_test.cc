// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/workflow/step_tracker_test.cc
#include "agentflow/workflow/step_tracker.h"

#include <memory>
#include <string>
#include <vector>

#include "absl/strings/match.h"
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/use_future.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "agentflow/core/cancel.h"

namespace agentflow::workflow {
namespace {

using json = nlohmann::json;

StepTrackerConfig DefaultEnabledConfig() {
  StepTrackerConfig cfg;
  cfg.enabled = true;
  return cfg;
}

std::string MakeStepsPayload(const json& steps) {
  return json{{"steps", steps}}.dump();
}

TEST(StepTrackerTest, FullSnapshotReplaceAndCompactEcho) {
  StepTracker tracker(DefaultEnabledConfig());
  const std::string res_str = tracker.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "  Inspect config  "}, {"status", "done"}},
      {{"title", "Apply patch"}, {"status", "in_progress"}},
      {{"title", "Verify output"}, {"status", "pending"}},
  })));

  const json res = json::parse(res_str);
  EXPECT_TRUE(res.at("ok").get<bool>());
  ASSERT_EQ(res.at("steps").size(), 3u);
  EXPECT_EQ(res.at("steps")[0].at("title"), "Inspect config");
  EXPECT_EQ(res.at("steps")[0].at("status"), "done");
  EXPECT_EQ(res.at("summary").at("total"), 3);
  EXPECT_EQ(res.at("summary").at("done"), 1);
  EXPECT_EQ(res.at("summary").at("in_progress"), 1);
  EXPECT_EQ(res.at("summary").at("pending"), 1);
  EXPECT_EQ(res.at("summary").at("skipped"), 0);
  EXPECT_EQ(res.at("summary").at("failed"), 0);
  EXPECT_TRUE(tracker.HasIncompleteSteps());

  // Full overwrite with a different list.
  const std::string res2_str =
      tracker.ApplyUpdate(MakeStepsPayload(json::array({
          {{"title", "Step A"}, {"status", "done"}},
          {{"title", "Step B"}, {"status", "skipped"}},
          {{"title", "Step C"}, {"status", "failed"}},
      })));
  const json res2 = json::parse(res2_str);
  EXPECT_TRUE(res2.at("ok").get<bool>());
  EXPECT_FALSE(tracker.HasIncompleteSteps());
  EXPECT_EQ(tracker.Steps().size(), 3u);
  EXPECT_EQ(tracker.Summary().done, 1u);
  EXPECT_EQ(tracker.Summary().skipped, 1u);
  EXPECT_EQ(tracker.Summary().failed, 1u);
}

TEST(StepTrackerTest, EmptyArrayExplicitlyClearsState) {
  StepTracker tracker(DefaultEnabledConfig());
  ASSERT_TRUE(json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "One"}, {"status", "in_progress"}},
      {{"title", "Two"}, {"status", "pending"}},
      {{"title", "Three"}, {"status", "pending"}},
  })))).at("ok").get<bool>());
  ASSERT_TRUE(tracker.HasIncompleteSteps());

  const json cleared = json::parse(tracker.ApplyUpdate(R"({"steps":[]})"));
  EXPECT_TRUE(cleared.at("ok").get<bool>());
  EXPECT_TRUE(cleared.at("steps").empty());
  EXPECT_EQ(cleared.at("summary").at("total"), 0);
  EXPECT_TRUE(tracker.Steps().empty());
  EXPECT_FALSE(tracker.HasIncompleteSteps());
}

TEST(StepTrackerTest, SynonymStatusAliasesAreNormalized) {
  EXPECT_EQ(ParseStepStatus("completed"), StepStatus::kDone);
  EXPECT_EQ(ParseStepStatus("  COMPLETED "), StepStatus::kDone);
  EXPECT_EQ(ParseStepStatus("cancelled"), StepStatus::kSkipped);
  EXPECT_EQ(ParseStepStatus("CANCELED"), StepStatus::kSkipped);
  EXPECT_EQ(ParseStepStatus("in_progress"), StepStatus::kInProgress);
  EXPECT_EQ(ParseStepStatus("failed"), StepStatus::kFailed);
  EXPECT_EQ(ParseStepStatus("pending"), StepStatus::kPending);
  EXPECT_EQ(ParseStepStatus("unknown_status"), std::nullopt);

  StepTracker tracker(DefaultEnabledConfig());
  const json res = json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "First"}, {"status", "completed"}},
      {{"title", "Second"}, {"status", "cancelled"}},
      {{"title", "Third"}, {"status", "canceled"}},
  }))));
  EXPECT_TRUE(res.at("ok").get<bool>());
  EXPECT_EQ(res.at("steps")[0].at("status"), "done");
  EXPECT_EQ(res.at("steps")[1].at("status"), "skipped");
  EXPECT_EQ(res.at("steps")[2].at("status"), "skipped");
  EXPECT_FALSE(tracker.HasIncompleteSteps());
}

TEST(StepTrackerTest, StringifiedJsonArrayCoercionWorks) {
  StepTracker tracker(DefaultEnabledConfig());
  const std::string inner = json::array({
      {{"title", "Alpha"}, {"status", "in_progress"}},
      {{"title", "Beta"}, {"status", "pending"}},
      {{"title", "Gamma"}, {"status", "pending"}},
  }).dump();
  const std::string outer = json{{"steps", inner}}.dump();

  const json res = json::parse(tracker.ApplyUpdate(outer));
  EXPECT_TRUE(res.at("ok").get<bool>());
  EXPECT_EQ(tracker.Steps().size(), 3u);
  EXPECT_EQ(tracker.Steps()[0].title, "Alpha");

  // Stringified empty array also clears.
  const json clear_res = json::parse(tracker.ApplyUpdate(R"({"steps":"[]"})"));
  EXPECT_TRUE(clear_res.at("ok").get<bool>());
  EXPECT_TRUE(tracker.Steps().empty());

  // Non-array stringified JSON is rejected.
  const json bad_res =
      json::parse(tracker.ApplyUpdate(R"({"steps":"{\"not\":\"array\"}"})"));
  EXPECT_FALSE(bad_res.at("ok").get<bool>());
  EXPECT_EQ(bad_res.at("error"), "invalid_steps_type");
}

TEST(StepTrackerTest, InvalidUpdateRollsBackAtomically) {
  StepTrackerConfig cfg = DefaultEnabledConfig();
  cfg.min_steps = 3;
  cfg.max_steps = 4;
  cfg.max_title_chars = 6;
  cfg.max_in_progress = 1;
  StepTracker tracker(cfg);

  const std::string initial = MakeStepsPayload(json::array({
      {{"title", "Step1"}, {"status", "in_progress"}},
      {{"title", "Step2"}, {"status", "pending"}},
      {{"title", "Step3"}, {"status", "pending"}},
  }));
  ASSERT_TRUE(json::parse(tracker.ApplyUpdate(initial)).at("ok").get<bool>());
  const auto saved_steps = tracker.Steps();

  // 1. Invalid JSON
  EXPECT_EQ(json::parse(tracker.ApplyUpdate("{bad")).at("error"),
            "invalid_json");
  // 2. Missing steps
  EXPECT_EQ(json::parse(tracker.ApplyUpdate("{}")).at("error"),
            "missing_steps");
  // 3. Too few steps (< min_steps)
  EXPECT_EQ(json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
                {{"title", "A"}, {"status", "pending"}},
                {{"title", "B"}, {"status", "pending"}},
            }))))
                .at("error"),
            "invalid_step_count");
  // 4. Too many steps (> max_steps)
  EXPECT_EQ(json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
                {{"title", "1"}, {"status", "pending"}},
                {{"title", "2"}, {"status", "pending"}},
                {{"title", "3"}, {"status", "pending"}},
                {{"title", "4"}, {"status", "pending"}},
                {{"title", "5"}, {"status", "pending"}},
            }))))
                .at("error"),
            "invalid_step_count");
  // 5. Empty / whitespace-only title
  EXPECT_EQ(json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
                {{"title", "   "}, {"status", "pending"}},
                {{"title", "2"}, {"status", "pending"}},
                {{"title", "3"}, {"status", "pending"}},
            }))))
                .at("error"),
            "invalid_title");
  // 6. Title exceeding max_title_chars (UTF-8 codepoints: 7 CJK chars > 6)
  EXPECT_EQ(json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
                {{"title", "一二三四五六七"}, {"status", "pending"}},
                {{"title", "2"}, {"status", "pending"}},
                {{"title", "3"}, {"status", "pending"}},
            }))))
                .at("error"),
            "invalid_title");
  // 7. Invalid status
  EXPECT_EQ(json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
                {{"title", "1"}, {"status", "bogus"}},
                {{"title", "2"}, {"status", "pending"}},
                {{"title", "3"}, {"status", "pending"}},
            }))))
                .at("error"),
            "invalid_status");
  // 8. Too many in_progress
  EXPECT_EQ(json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
                {{"title", "1"}, {"status", "in_progress"}},
                {{"title", "2"}, {"status", "in_progress"}},
                {{"title", "3"}, {"status", "pending"}},
            }))))
                .at("error"),
            "too_many_in_progress");

  // Original state remained untouched after all failures.
  EXPECT_EQ(tracker.Steps(), saved_steps);

  // Exactly 6 UTF-8 codepoints (18 bytes) succeeds.
  const json utf8_ok = json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "一二三四五六"}, {"status", "in_progress"}},
      {{"title", "2"}, {"status", "pending"}},
      {{"title", "3"}, {"status", "pending"}},
  }))));
  EXPECT_TRUE(utf8_ok.at("ok").get<bool>());
}

TEST(StepTrackerTest, ReminderBoundariesStaleNudgeAndDeduplication) {
  StepTrackerConfig cfg = DefaultEnabledConfig();
  cfg.stale_nudge_rounds = 3;
  StepTracker tracker(cfg);

  // No steps -> boundaries and rounds never produce reminders.
  tracker.OnCompactionBoundary();
  tracker.OnTurnResumeBoundary();
  for (int i = 0; i < 5; ++i) tracker.OnToolRoundCompleted(false);
  EXPECT_EQ(tracker.TakePendingReminder(), std::nullopt);

  ASSERT_TRUE(json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "Gather context"}, {"status", "done"}},
      {{"title", "Edit module"}, {"status", "in_progress"}},
      {{"title", "Run tests"}, {"status", "pending"}},
  })))).at("ok").get<bool>());

  // Compaction boundary triggers once, then deduplicates.
  tracker.OnCompactionBoundary();
  auto rem1 = tracker.TakePendingReminder();
  ASSERT_TRUE(rem1.has_value());
  EXPECT_TRUE(absl::StrContains(*rem1, "<system-reminder>"));
  EXPECT_TRUE(absl::StrContains(*rem1, "1/3 done"));
  EXPECT_TRUE(absl::StrContains(*rem1, "[in_progress] Edit module"));
  EXPECT_TRUE(absl::StrContains(*rem1, "update_steps"));
  EXPECT_EQ(tracker.TakePendingReminder(), std::nullopt);

  // Turn resume boundary triggers once, then deduplicates.
  tracker.OnTurnResumeBoundary();
  EXPECT_TRUE(tracker.TakePendingReminder().has_value());
  EXPECT_EQ(tracker.TakePendingReminder(), std::nullopt);

  // Stale nudge triggers precisely at stale_nudge_rounds (3).
  tracker.OnToolRoundCompleted(false);
  EXPECT_EQ(tracker.TakePendingReminder(), std::nullopt);
  tracker.OnToolRoundCompleted(false);
  EXPECT_EQ(tracker.TakePendingReminder(), std::nullopt);
  tracker.OnToolRoundCompleted(false);
  EXPECT_TRUE(tracker.TakePendingReminder().has_value());
  EXPECT_EQ(tracker.TakePendingReminder(), std::nullopt);

  // Calling update_steps resets the stale counter.
  tracker.OnToolRoundCompleted(false);
  tracker.OnToolRoundCompleted(false);
  tracker.OnToolRoundCompleted(true);
  tracker.OnToolRoundCompleted(false);
  EXPECT_EQ(tracker.TakePendingReminder(), std::nullopt);
}

TEST(StepTrackerTest, StopGuardExemptionsSoftContinuationAndCircuitBreaker) {
  StepTrackerConfig cfg = DefaultEnabledConfig();
  cfg.max_premature_stop_continuations = 1;
  StepTracker tracker(cfg);

  ASSERT_TRUE(json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "Step 1"}, {"status", "done"}},
      {{"title", "Step 2"}, {"status", "in_progress"}},
      {{"title", "Step 3"}, {"status", "pending"}},
  })))).at("ok").get<bool>());

  // Legitimate suspension / termination exemptions always allow stop.
  EXPECT_TRUE(
      tracker.EvaluateStopGuard(StopGuardContext{.has_pending_approval = true})
          .allow_stop);
  EXPECT_TRUE(
      tracker.EvaluateStopGuard(StopGuardContext{.has_async_dispatch = true})
          .allow_stop);
  EXPECT_TRUE(
      tracker.EvaluateStopGuard(StopGuardContext{.yielded_to_user = true})
          .allow_stop);
  EXPECT_TRUE(
      tracker.EvaluateStopGuard(StopGuardContext{.cancelled = true}).allow_stop);
  EXPECT_TRUE(
      tracker.EvaluateStopGuard(StopGuardContext{.hit_limit = true}).allow_stop);

  // First premature stop triggers soft continuation.
  const auto d1 = tracker.EvaluateStopGuard(StopGuardContext{});
  EXPECT_FALSE(d1.allow_stop);
  EXPECT_FALSE(d1.circuit_broken);
  EXPECT_TRUE(absl::StrContains(d1.continuation_prompt, "<system-reminder>"));
  EXPECT_TRUE(absl::StrContains(d1.continuation_prompt, "Step 2"));
  EXPECT_TRUE(absl::StrContains(d1.continuation_prompt, "Step 3"));

  // Second premature stop hits cap -> circuit broken, allows stop.
  const auto d2 = tracker.EvaluateStopGuard(StopGuardContext{});
  EXPECT_TRUE(d2.allow_stop);
  EXPECT_TRUE(d2.circuit_broken);
}

TEST(StepTrackerTest, StopGuardNoProgressCircuitBreakerTripsBeforeCap) {
  StepTrackerConfig cfg = DefaultEnabledConfig();
  cfg.max_premature_stop_continuations = 3;
  StepTracker tracker(cfg);

  ASSERT_TRUE(json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "Step 1"}, {"status", "in_progress"}},
      {{"title", "Step 2"}, {"status", "pending"}},
      {{"title", "Step 3"}, {"status", "pending"}},
  })))).at("ok").get<bool>());

  // First stop -> continue.
  const auto d1 = tracker.EvaluateStopGuard(StopGuardContext{});
  EXPECT_FALSE(d1.allow_stop);

  // No step progress -> fingerprint unchanged -> immediate circuit break even
  // though cap is 3.
  const auto d2 = tracker.EvaluateStopGuard(StopGuardContext{});
  EXPECT_TRUE(d2.allow_stop);
  EXPECT_TRUE(d2.circuit_broken);

  // New user turn resets stop-guard state; making progress allows continuation
  // again up to the cap.
  tracker.OnTurnResumeBoundary();
  const auto d3 = tracker.EvaluateStopGuard(StopGuardContext{});
  EXPECT_FALSE(d3.allow_stop);

  ASSERT_TRUE(json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "Step 1"}, {"status", "done"}},
      {{"title", "Step 2"}, {"status", "in_progress"}},
      {{"title", "Step 3"}, {"status", "pending"}},
  })))).at("ok").get<bool>());

  const auto d4 = tracker.EvaluateStopGuard(StopGuardContext{});
  EXPECT_FALSE(d4.allow_stop);
}

TEST(StepTrackerTest, ExportAndImportStateRoundTrip) {
  StepTrackerConfig cfg = DefaultEnabledConfig();
  cfg.stale_nudge_rounds = 4;
  cfg.max_premature_stop_continuations = 2;
  StepTracker original(cfg);

  ASSERT_TRUE(json::parse(original.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "Plan"}, {"status", "done"}},
      {{"title", "Execute"}, {"status", "in_progress"}},
      {{"title", "Verify"}, {"status", "pending"}},
  })))).at("ok").get<bool>());
  original.OnToolRoundCompleted(false);
  original.OnToolRoundCompleted(false);
  original.OnCompactionBoundary();
  const auto first_stop = original.EvaluateStopGuard(StopGuardContext{});
  ASSERT_FALSE(first_stop.allow_stop);

  const std::string exported = original.ExportStateJson();

  StepTracker restored(cfg);
  ASSERT_TRUE(restored.ImportStateJson(exported).ok());
  EXPECT_EQ(restored.Steps(), original.Steps());
  EXPECT_EQ(restored.Summary(), original.Summary());

  // Restored boundary_dirty triggers reminder immediately.
  EXPECT_TRUE(restored.TakePendingReminder().has_value());
  EXPECT_EQ(restored.TakePendingReminder(), std::nullopt);

  // Restored stop-guard fingerprint trips no-progress breaker immediately.
  const auto second_stop = restored.EvaluateStopGuard(StopGuardContext{});
  EXPECT_TRUE(second_stop.allow_stop);
  EXPECT_TRUE(second_stop.circuit_broken);

  // Invalid import leaves restored state unchanged.
  const auto saved = restored.Steps();
  EXPECT_FALSE(restored.ImportStateJson(R"({"version":99,"steps":[]})").ok());
  EXPECT_FALSE(restored.ImportStateJson("not-json").ok());
  EXPECT_EQ(restored.Steps(), saved);
}

TEST(StepTrackerTest, MakeUpdateStepsToolSchemaAndExecution) {
  auto tracker = std::make_shared<StepTracker>(DefaultEnabledConfig());
  auto tool = MakeUpdateStepsTool(tracker);

  EXPECT_EQ(tool->Schema().name, kUpdateStepsToolName);
  EXPECT_TRUE(absl::StrContains(tool->Schema().description, "parallel"));
  const json schema = json::parse(tool->Schema().params_json_schema);
  EXPECT_EQ(schema.at("type"), "object");
  EXPECT_TRUE(schema.at("properties").contains("steps"));
  const auto& item_schema = schema.at("properties").at("steps").at("items");
  EXPECT_TRUE(item_schema.at("properties").contains("note"));
  EXPECT_EQ(item_schema.at("properties").at("note").at("type"), "string");
  EXPECT_EQ(item_schema.at("required"), json::array({"title", "status"}));

  asio::io_context io;
  CancelSource cancel;
  const std::string payload = MakeStepsPayload(json::array({
      {{"title", "A"}, {"status", "in_progress"}},
      {{"title", "B"}, {"status", "pending"}},
      {{"title", "C"}, {"status", "pending"}},
  }));
  auto fut = asio::co_spawn(
      io,
      [&]() -> asio::awaitable<std::string> {
        co_return co_await tool->Invoke(payload, "call_1", cancel.Token());
      },
      asio::use_future);
  io.run();
  const json res = json::parse(fut.get());
  EXPECT_TRUE(res.at("ok").get<bool>());
  EXPECT_EQ(tracker->Steps().size(), 3u);

  // Cancelled invocation returns error without mutating tracker.
  io.restart();
  cancel.Cancel();
  auto fut2 = asio::co_spawn(
      io,
      [&]() -> asio::awaitable<std::string> {
        co_return co_await tool->Invoke(R"({"steps":[]})", "call_2",
                                        cancel.Token());
      },
      asio::use_future);
  io.run();
  const json cancelled_res = json::parse(fut2.get());
  EXPECT_FALSE(cancelled_res.at("ok").get<bool>());
  EXPECT_EQ(cancelled_res.at("error"), "cancelled");
  EXPECT_EQ(tracker->Steps().size(), 3u);
}

TEST(StepTrackerTest, OptionalNoteParsingTrimmingValidationAndOmission) {
  StepTrackerConfig cfg = DefaultEnabledConfig();
  cfg.max_note_chars = 6;
  StepTracker tracker(cfg);

  // Trimmed non-empty note is kept; absent or whitespace-only notes are omitted.
  const json res = json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "Step 1"}, {"status", "done"}, {"note", "   "}},
      {{"title", "Step 2"}, {"status", "in_progress"}, {"note", "  一二三四五六  "}},
      {{"title", "Step 3"}, {"status", "pending"}},
  }))));
  ASSERT_TRUE(res.at("ok").get<bool>());
  ASSERT_EQ(res.at("steps").size(), 3u);
  EXPECT_FALSE(res.at("steps")[0].contains("note"));
  EXPECT_EQ(res.at("steps")[1].at("note"), "一二三四五六");
  EXPECT_FALSE(res.at("steps")[2].contains("note"));

  const auto saved_steps = tracker.Steps();
  ASSERT_EQ(saved_steps.size(), 3u);
  EXPECT_TRUE(saved_steps[0].note.empty());
  EXPECT_EQ(saved_steps[1].note, "一二三四五六");
  EXPECT_TRUE(saved_steps[2].note.empty());

  // Non-string note is rejected atomically.
  const json non_str = json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "Step 1"}, {"status", "in_progress"}, {"note", 123}},
      {{"title", "Step 2"}, {"status", "pending"}},
      {{"title", "Step 3"}, {"status", "pending"}},
  }))));
  EXPECT_FALSE(non_str.at("ok").get<bool>());
  EXPECT_EQ(non_str.at("error"), "invalid_note");

  const json null_note = json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "Step 1"}, {"status", "in_progress"}, {"note", nullptr}},
      {{"title", "Step 2"}, {"status", "pending"}},
      {{"title", "Step 3"}, {"status", "pending"}},
  }))));
  EXPECT_FALSE(null_note.at("ok").get<bool>());
  EXPECT_EQ(null_note.at("error"), "invalid_note");

  // Note exceeding max_note_chars (7 UTF-8 codepoints > 6) is rejected atomically.
  const json too_long = json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "Step 1"}, {"status", "in_progress"}, {"note", "一二三四五六七"}},
      {{"title", "Step 2"}, {"status", "pending"}},
      {{"title", "Step 3"}, {"status", "pending"}},
  }))));
  EXPECT_FALSE(too_long.at("ok").get<bool>());
  EXPECT_EQ(too_long.at("error"), "invalid_note");
  EXPECT_EQ(tracker.Steps(), saved_steps);

  // max_note_chars == 0 disables note length limiting.
  StepTrackerConfig unlimited_cfg = DefaultEnabledConfig();
  unlimited_cfg.max_note_chars = 0;
  StepTracker unlimited(unlimited_cfg);
  const std::string long_note(200, 'x');
  const json unlimited_res =
      json::parse(unlimited.ApplyUpdate(MakeStepsPayload(json::array({
          {{"title", "Step 1"}, {"status", "in_progress"}, {"note", long_note}},
          {{"title", "Step 2"}, {"status", "pending"}},
          {{"title", "Step 3"}, {"status", "pending"}},
      }))));
  ASSERT_TRUE(unlimited_res.at("ok").get<bool>());
  EXPECT_EQ(unlimited.Steps()[0].note, long_note);
}

TEST(StepTrackerTest, NoteInReminderContinuationAndFingerprint) {
  StepTrackerConfig cfg = DefaultEnabledConfig();
  cfg.max_premature_stop_continuations = 3;
  StepTracker tracker(cfg);

  ASSERT_TRUE(json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "Gather"}, {"status", "done"}, {"note", "Done note"}},
      {{"title", "Edit"}, {"status", "in_progress"}, {"note", "Check formatting"}},
      {{"title", "Verify"}, {"status", "pending"}, {"note", "Pending note"}},
  })))).at("ok").get<bool>());

  // Reminder includes note for in_progress step only.
  tracker.OnCompactionBoundary();
  auto rem = tracker.TakePendingReminder();
  ASSERT_TRUE(rem.has_value());
  EXPECT_TRUE(absl::StrContains(*rem, "[in_progress] Edit (note: Check formatting)"));
  EXPECT_FALSE(absl::StrContains(*rem, "Done note"));
  EXPECT_FALSE(absl::StrContains(*rem, "Pending note"));

  // First premature stop includes in_progress note in continuation prompt.
  const auto d1 = tracker.EvaluateStopGuard(StopGuardContext{});
  EXPECT_FALSE(d1.allow_stop);
  EXPECT_TRUE(absl::StrContains(d1.continuation_prompt,
                                "[in_progress] Edit (note: Check formatting)"));
  EXPECT_FALSE(absl::StrContains(d1.continuation_prompt, "Pending note"));

  // Updating note alone changes fingerprint, so stop guard allows another continuation.
  ASSERT_TRUE(json::parse(tracker.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "Gather"}, {"status", "done"}, {"note", "Done note"}},
      {{"title", "Edit"}, {"status", "in_progress"}, {"note", "Check edge cases"}},
      {{"title", "Verify"}, {"status", "pending"}, {"note", "Pending note"}},
  })))).at("ok").get<bool>());
  const auto d2 = tracker.EvaluateStopGuard(StopGuardContext{});
  EXPECT_FALSE(d2.allow_stop);
  EXPECT_TRUE(absl::StrContains(d2.continuation_prompt,
                                "[in_progress] Edit (note: Check edge cases)"));

  // No change on next stop trips no-progress circuit breaker.
  const auto d3 = tracker.EvaluateStopGuard(StopGuardContext{});
  EXPECT_TRUE(d3.allow_stop);
  EXPECT_TRUE(d3.circuit_broken);
}

TEST(StepTrackerTest, NoteCheckpointRoundTripAndLegacyCompatibility) {
  StepTrackerConfig cfg = DefaultEnabledConfig();
  StepTracker original(cfg);

  ASSERT_TRUE(json::parse(original.ApplyUpdate(MakeStepsPayload(json::array({
      {{"title", "Plan"}, {"status", "done"}},
      {{"title", "Execute"}, {"status", "in_progress"}, {"note", "Review diff carefully"}},
      {{"title", "Verify"}, {"status", "pending"}},
  })))).at("ok").get<bool>());

  const std::string exported = original.ExportStateJson();
  const json exported_json = json::parse(exported);
  EXPECT_FALSE(exported_json.at("steps")[0].contains("note"));
  EXPECT_EQ(exported_json.at("steps")[1].at("note"), "Review diff carefully");
  EXPECT_FALSE(exported_json.at("steps")[2].contains("note"));

  StepTracker restored(cfg);
  ASSERT_TRUE(restored.ImportStateJson(exported).ok());
  EXPECT_EQ(restored.Steps(), original.Steps());

  // Legacy v1 checkpoint without any "note" field imports cleanly with empty notes.
  const std::string legacy_v1 = json{
      {"version", 1},
      {"steps", json::array({
          {{"title", "Old 1"}, {"status", "done"}},
          {{"title", "Old 2"}, {"status", "in_progress"}},
          {{"title", "Old 3"}, {"status", "pending"}},
      })},
      {"rounds_since_update", 2},
      {"boundary_dirty", false},
      {"premature_stop_continuations", 1},
      {"last_stop_guard_fingerprint",
       "done:5:Old 1\nin_progress:5:Old 2\npending:5:Old 3\n"},
  }.dump();

  StepTracker legacy_restored(cfg);
  ASSERT_TRUE(legacy_restored.ImportStateJson(legacy_v1).ok());
  ASSERT_EQ(legacy_restored.Steps().size(), 3u);
  EXPECT_TRUE(legacy_restored.Steps()[0].note.empty());
  EXPECT_TRUE(legacy_restored.Steps()[1].note.empty());
  EXPECT_TRUE(legacy_restored.Steps()[2].note.empty());

  // Legacy fingerprint remains compatible with no-note steps.
  const auto stop = legacy_restored.EvaluateStopGuard(StopGuardContext{});
  EXPECT_TRUE(stop.allow_stop);
  EXPECT_TRUE(stop.circuit_broken);
}

}  // namespace
}  // namespace agentflow::workflow
