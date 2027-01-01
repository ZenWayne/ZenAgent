// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/workflow/step_tracker.h
#ifndef AGENTFLOW_WORKFLOW_STEP_TRACKER_H_
#define AGENTFLOW_WORKFLOW_STEP_TRACKER_H_

#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "agentflow/tools/tool.h"

namespace agentflow::workflow {

inline constexpr std::string_view kUpdateStepsToolName = "update_steps";

enum class StepStatus {
  kPending,
  kInProgress,
  kDone,
  kSkipped,
  kFailed,
};

std::string_view StepStatusToString(StepStatus status);

// Parses canonical status strings ("pending", "in_progress", "done",
// "skipped", "failed") and common aliases ("completed" -> kDone,
// "cancelled"/"canceled" -> kSkipped), ignoring surrounding ASCII whitespace
// and ASCII letter case.
std::optional<StepStatus> ParseStepStatus(std::string_view raw);

struct StepItem {
  std::string title;
  StepStatus status = StepStatus::kPending;
  // Optional concise note or precaution for the user.
  std::string note;

  bool operator==(const StepItem&) const = default;
};

struct StepSummary {
  std::size_t total = 0;
  std::size_t done = 0;
  std::size_t in_progress = 0;
  std::size_t failed = 0;
  std::size_t skipped = 0;
  std::size_t pending = 0;

  bool operator==(const StepSummary&) const = default;
};

struct StepTrackerConfig {
  bool enabled = false;
  int min_steps = 3;
  int max_steps = 12;
  std::size_t max_title_chars = 80;
  // 0 disables note length limiting.
  std::size_t max_note_chars = 160;
  // 0 allows multiple concurrent in_progress steps (e.g. parallel tool calls
  // or subagents). >0 caps simultaneous in_progress steps.
  int max_in_progress = 0;
  // <= 0 disables stale-round reminder nudges.
  int stale_nudge_rounds = 8;
  // <= 0 disables premature-stop soft continuation.
  int max_premature_stop_continuations = 1;
};

struct StopGuardContext {
  bool has_pending_approval = false;
  bool has_async_dispatch = false;
  bool yielded_to_user = false;
  bool cancelled = false;
  bool hit_limit = false;
};

struct StopGuardDecision {
  bool allow_stop = true;
  // Populated only when allow_stop is false.
  std::string continuation_prompt;
  // True when stop is allowed because the continuation cap or no-progress
  // circuit breaker tripped.
  bool circuit_broken = false;
};

// Domain-agnostic, KV-Cache-friendly working-memory tracker for a single
// agent's multi-step execution loop. Thread-safe for concurrent tool dispatch
// and external inspection.
class StepTracker {
 public:
  explicit StepTracker(StepTrackerConfig config = {});

  StepTracker(const StepTracker&) = delete;
  StepTracker& operator=(const StepTracker&) = delete;

  const StepTrackerConfig& config() const { return config_; }

  // Replaces the full step snapshot from {"steps": [...]}. Supports empty
  // arrays to clear the list, stringified JSON array coercion, synonym status
  // normalization, and all-or-nothing validation.
  std::string ApplyUpdate(std::string_view args_json);

  std::vector<StepItem> Steps() const;
  StepSummary Summary() const;
  bool HasIncompleteSteps() const;

  // KV-Cache-safe <system-reminder> boundary and staleness hooks.
  void OnCompactionBoundary();
  void OnTurnResumeBoundary();
  void OnToolRoundCompleted(bool updated_steps_this_round);
  std::optional<std::string> TakePendingReminder();

  // Soft guard evaluated when the model stops without emitting tool calls.
  StopGuardDecision EvaluateStopGuard(const StopGuardContext& ctx);

  // Versioned checkpoint persistence (all-or-nothing import).
  std::string ExportStateJson() const;
  absl::Status ImportStateJson(std::string_view state_json);

 private:
  bool HasIncompleteStepsLocked() const;
  StepSummary SummaryLocked() const;
  std::string ComputeFingerprintLocked() const;
  std::string BuildReminderLocked() const;
  std::string BuildContinuationPromptLocked() const;

  StepTrackerConfig config_;
  mutable std::mutex mu_;
  std::vector<StepItem> steps_;
  int rounds_since_update_ = 0;
  bool boundary_dirty_ = false;
  int premature_stop_continuations_ = 0;
  std::string last_stop_guard_fingerprint_;
};

// Constructs the native "update_steps" tool bound to `tracker`, embedding the
// Zero-RTT parallel-call guidance in its schema description.
std::shared_ptr<::agentflow::Tool> MakeUpdateStepsTool(
    std::shared_ptr<StepTracker> tracker);

}  // namespace agentflow::workflow

#endif  // AGENTFLOW_WORKFLOW_STEP_TRACKER_H_
