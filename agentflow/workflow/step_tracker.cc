// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/workflow/step_tracker.cc
#include "agentflow/workflow/step_tracker.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/strip.h"
#include <asio/awaitable.hpp>
#include <nlohmann/json.hpp>

#include "agentflow/core/cancel.h"
#include "agentflow/core/json_text.h"
#include "agentflow/core/utf8.h"
#include "agentflow/tools/native_fn_tool.h"

namespace agentflow::workflow {
namespace {

using json = nlohmann::json;

constexpr int kStateSchemaVersion = 1;

constexpr std::string_view kUpdateStepsParamsSchema =
    R"({"type":"object","properties":{"steps":{"type":"array",)"
    R"("description":"Full ordered list of steps (replaces previous list). )"
    R"(Pass [] to clear.","items":{"type":"object","properties":{)"
    R"("title":{"type":"string","description":"Short imperative title of the step."},)"
    R"("status":{"type":"string","enum":["pending","in_progress","done","skipped","failed"],)"
    R"("description":"Current status of the step."},)"
    R"("note":{"type":"string","description":"Optional concise note or precaution for the user (what to check or watch out for in this step)."}},)"
    R"("required":["title","status"]}}},"required":["steps"]})";

bool IsIncompleteStatus(StepStatus status) {
  return status == StepStatus::kPending || status == StepStatus::kInProgress;
}

std::string MakeErrorJson(std::string_view code, std::string_view message) {
  json err = {
      {"ok", false}, {"error", std::string(code)}, {"message", std::string(message)}};
  return ::agentflow::DumpJsonLenient(err);
}

json StepsToJsonArray(const std::vector<StepItem>& steps) {
  json arr = json::array();
  for (const auto& item : steps) {
    json obj = {{"title", item.title},
                {"status", std::string(StepStatusToString(item.status))}};
    if (!item.note.empty()) {
      obj["note"] = item.note;
    }
    arr.push_back(std::move(obj));
  }
  return arr;
}

json SummaryToJson(const StepSummary& s) {
  return json{{"total", s.total},
              {"done", s.done},
              {"in_progress", s.in_progress},
              {"failed", s.failed},
              {"skipped", s.skipped},
              {"pending", s.pending}};
}

bool ValidateStepsArray(const json& arr, const StepTrackerConfig& config,
                        std::vector<StepItem>* out, std::string* err_code,
                        std::string* err_msg) {
  if (arr.empty()) {
    out->clear();
    return true;
  }

  const std::size_t count = arr.size();
  auto fail = [&](std::string_view code, std::string msg) {
    *err_code = std::string(code);
    *err_msg = std::move(msg);
    return false;
  };
  if (config.min_steps > 0 && count < static_cast<std::size_t>(config.min_steps)) {
    return fail("invalid_step_count",
                absl::StrCat("steps must contain at least ", config.min_steps,
                             " items when non-empty (got ", count, ")"));
  }
  if (config.max_steps > 0 && count > static_cast<std::size_t>(config.max_steps)) {
    return fail("invalid_step_count",
                absl::StrCat("steps must contain at most ", config.max_steps,
                             " items (got ", count, ")"));
  }

  std::vector<StepItem> parsed;
  parsed.reserve(count);
  int in_progress_count = 0;
  for (std::size_t i = 0; i < count; ++i) {
    const json& item = arr[i];
    if (!item.is_object()) {
      return fail("invalid_step_item", absl::StrCat("steps[", i, "] must be an object"));
    }
    const auto title_opt = ::agentflow::JsonStringOpt(item, "title");
    if (!title_opt.has_value()) {
      return fail("invalid_title", absl::StrCat("steps[", i, "].title must be a string"));
    }
    const std::string_view trimmed = absl::StripAsciiWhitespace(*title_opt);
    if (trimmed.empty()) {
      return fail("invalid_title", absl::StrCat("steps[", i, "].title must not be empty"));
    }
    if (config.max_title_chars > 0 &&
        ::agentflow::CountUtf8CodePoints(trimmed) > config.max_title_chars) {
      return fail("invalid_title",
                  absl::StrCat("steps[", i, "].title exceeds ",
                               config.max_title_chars, " characters"));
    }
    const auto status_opt = ::agentflow::JsonStringOpt(item, "status");
    if (!status_opt.has_value()) {
      return fail("invalid_status", absl::StrCat("steps[", i, "].status must be a string"));
    }
    const auto status = ParseStepStatus(*status_opt);
    if (!status.has_value()) {
      return fail("invalid_status",
                  absl::StrCat("steps[", i, "].status '", *status_opt, "' is invalid"));
    }
    if (*status == StepStatus::kInProgress) ++in_progress_count;

    std::string_view trimmed_note;
    if (const json* note_field = ::agentflow::JsonField(item, "note");
        note_field != nullptr) {
      if (!note_field->is_string()) {
        return fail("invalid_note",
                    absl::StrCat("steps[", i, "].note must be a string"));
      }
      trimmed_note =
          absl::StripAsciiWhitespace(note_field->get_ref<const std::string&>());
      if (config.max_note_chars > 0 &&
          ::agentflow::CountUtf8CodePoints(trimmed_note) > config.max_note_chars) {
        return fail("invalid_note",
                    absl::StrCat("steps[", i, "].note exceeds ",
                                 config.max_note_chars, " characters"));
      }
    }

    parsed.push_back(
        StepItem{std::string(trimmed), *status, std::string(trimmed_note)});
  }

  if (config.max_in_progress > 0 && in_progress_count > config.max_in_progress) {
    return fail("too_many_in_progress",
                absl::StrCat("at most ", config.max_in_progress,
                             " steps may be in_progress simultaneously (got ",
                             in_progress_count, ")"));
  }

  *out = std::move(parsed);
  return true;
}

absl::Status ReadNonNegativeIntField(const json& obj, std::string_view key, int* out) {
  const json* field = ::agentflow::JsonField(obj, key);
  if (field == nullptr) {
    *out = 0;
    return absl::OkStatus();
  }
  constexpr auto kMaxInt = static_cast<std::uint64_t>(std::numeric_limits<int>::max());
  if (field->is_number_unsigned()) {
    const auto u = field->get<std::uint64_t>();
    if (u <= kMaxInt) {
      *out = static_cast<int>(u);
      return absl::OkStatus();
    }
  } else if (field->is_number_integer()) {
    const auto v = field->get<std::int64_t>();
    if (v >= 0 && v <= static_cast<std::int64_t>(std::numeric_limits<int>::max())) {
      *out = static_cast<int>(v);
      return absl::OkStatus();
    }
  }
  return absl::InvalidArgumentError(
      absl::StrCat("'", key, "' must be a non-negative integer"));
}

}  // namespace

std::string_view StepStatusToString(StepStatus status) {
  switch (status) {
    case StepStatus::kPending: return "pending";
    case StepStatus::kInProgress: return "in_progress";
    case StepStatus::kDone: return "done";
    case StepStatus::kSkipped: return "skipped";
    case StepStatus::kFailed: return "failed";
  }
  return "pending";
}

std::optional<StepStatus> ParseStepStatus(std::string_view raw) {
  const std::string_view trimmed = absl::StripAsciiWhitespace(raw);
  if (absl::EqualsIgnoreCase(trimmed, "pending")) return StepStatus::kPending;
  if (absl::EqualsIgnoreCase(trimmed, "in_progress")) return StepStatus::kInProgress;
  if (absl::EqualsIgnoreCase(trimmed, "done") ||
      absl::EqualsIgnoreCase(trimmed, "completed")) {
    return StepStatus::kDone;
  }
  if (absl::EqualsIgnoreCase(trimmed, "skipped") ||
      absl::EqualsIgnoreCase(trimmed, "cancelled") ||
      absl::EqualsIgnoreCase(trimmed, "canceled")) {
    return StepStatus::kSkipped;
  }
  if (absl::EqualsIgnoreCase(trimmed, "failed")) return StepStatus::kFailed;
  return std::nullopt;
}

StepTracker::StepTracker(StepTrackerConfig config) : config_(config) {}

std::string StepTracker::ApplyUpdate(std::string_view args_json) {
  const json args = json::parse(args_json, nullptr, /*allow_exceptions=*/false);
  if (args.is_discarded() || !args.is_object()) {
    return MakeErrorJson("invalid_json", "arguments must be a valid JSON object");
  }

  const json* steps_field = ::agentflow::JsonField(args, "steps");
  if (steps_field == nullptr) {
    return MakeErrorJson("missing_steps", "missing required 'steps' field");
  }

  json coerced_steps;
  const json* steps_array = nullptr;
  if (steps_field->is_array()) {
    steps_array = steps_field;
  } else if (steps_field->is_string()) {
    coerced_steps = json::parse(steps_field->get_ref<const std::string&>(),
                                nullptr, /*allow_exceptions=*/false);
    if (!coerced_steps.is_discarded() && coerced_steps.is_array()) {
      steps_array = &coerced_steps;
    }
  }
  if (steps_array == nullptr) {
    return MakeErrorJson("invalid_steps_type",
                         "'steps' must be a JSON array or stringified array");
  }

  std::vector<StepItem> parsed;
  std::string err_code;
  std::string err_msg;
  if (!ValidateStepsArray(*steps_array, config_, &parsed, &err_code, &err_msg)) {
    return MakeErrorJson(err_code, err_msg);
  }

  std::lock_guard<std::mutex> lock(mu_);
  steps_ = std::move(parsed);
  rounds_since_update_ = 0;
  boundary_dirty_ = false;
  if (!HasIncompleteStepsLocked()) {
    premature_stop_continuations_ = 0;
    last_stop_guard_fingerprint_.clear();
  }

  json response = {
      {"ok", true},
      {"steps", StepsToJsonArray(steps_)},
      {"summary", SummaryToJson(SummaryLocked())},
  };
  return ::agentflow::DumpJsonLenient(response);
}

std::vector<StepItem> StepTracker::Steps() const {
  std::lock_guard<std::mutex> lock(mu_);
  return steps_;
}

StepSummary StepTracker::Summary() const {
  std::lock_guard<std::mutex> lock(mu_);
  return SummaryLocked();
}

bool StepTracker::HasIncompleteSteps() const {
  std::lock_guard<std::mutex> lock(mu_);
  return HasIncompleteStepsLocked();
}

void StepTracker::OnCompactionBoundary() {
  std::lock_guard<std::mutex> lock(mu_);
  if (HasIncompleteStepsLocked()) boundary_dirty_ = true;
}

void StepTracker::OnTurnResumeBoundary() {
  std::lock_guard<std::mutex> lock(mu_);
  premature_stop_continuations_ = 0;
  last_stop_guard_fingerprint_.clear();
  if (HasIncompleteStepsLocked()) boundary_dirty_ = true;
}

void StepTracker::OnToolRoundCompleted(bool updated_steps_this_round) {
  std::lock_guard<std::mutex> lock(mu_);
  if (updated_steps_this_round) {
    rounds_since_update_ = 0;
    return;
  }
  if (HasIncompleteStepsLocked()) ++rounds_since_update_;
}

std::optional<std::string> StepTracker::TakePendingReminder() {
  std::lock_guard<std::mutex> lock(mu_);
  if (!HasIncompleteStepsLocked()) {
    boundary_dirty_ = false;
    rounds_since_update_ = 0;
    return std::nullopt;
  }
  const bool stale_due = config_.stale_nudge_rounds > 0 &&
                         rounds_since_update_ >= config_.stale_nudge_rounds;
  if (!boundary_dirty_ && !stale_due) return std::nullopt;
  boundary_dirty_ = false;
  rounds_since_update_ = 0;
  return BuildReminderLocked();
}

StopGuardDecision StepTracker::EvaluateStopGuard(const StopGuardContext& ctx) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!HasIncompleteStepsLocked() || ctx.has_pending_approval ||
      ctx.has_async_dispatch || ctx.yielded_to_user || ctx.cancelled ||
      ctx.hit_limit || config_.max_premature_stop_continuations <= 0) {
    return StopGuardDecision{.allow_stop = true, .circuit_broken = false};
  }

  std::string current_fp = ComputeFingerprintLocked();
  if (premature_stop_continuations_ >= config_.max_premature_stop_continuations ||
      (!last_stop_guard_fingerprint_.empty() &&
       current_fp == last_stop_guard_fingerprint_)) {
    return StopGuardDecision{.allow_stop = true, .circuit_broken = true};
  }

  ++premature_stop_continuations_;
  last_stop_guard_fingerprint_ = std::move(current_fp);
  return StopGuardDecision{
      .allow_stop = false,
      .continuation_prompt = BuildContinuationPromptLocked(),
      .circuit_broken = false,
  };
}

std::string StepTracker::ExportStateJson() const {
  std::lock_guard<std::mutex> lock(mu_);
  json state = {
      {"version", kStateSchemaVersion},
      {"steps", StepsToJsonArray(steps_)},
      {"rounds_since_update", rounds_since_update_},
      {"boundary_dirty", boundary_dirty_},
      {"premature_stop_continuations", premature_stop_continuations_},
      {"last_stop_guard_fingerprint", last_stop_guard_fingerprint_},
  };
  return ::agentflow::DumpJsonLenient(state);
}

absl::Status StepTracker::ImportStateJson(std::string_view state_json) {
  const json root = json::parse(state_json, nullptr, /*allow_exceptions=*/false);
  if (root.is_discarded() || !root.is_object()) {
    return absl::InvalidArgumentError("state_json must be a valid JSON object");
  }
  const auto version = ::agentflow::JsonInt64Opt(root, "version");
  if (!version.has_value() || *version != kStateSchemaVersion) {
    return absl::InvalidArgumentError(
        absl::StrCat("unsupported StepTracker state version (expected ",
                     kStateSchemaVersion, ")"));
  }
  const json* steps_arr = ::agentflow::JsonArrayPtr(root, "steps");
  if (steps_arr == nullptr) {
    return absl::InvalidArgumentError("'steps' must be a JSON array");
  }

  std::vector<StepItem> parsed_steps;
  std::string err_code;
  std::string err_msg;
  if (!ValidateStepsArray(*steps_arr, config_, &parsed_steps, &err_code, &err_msg)) {
    return absl::InvalidArgumentError(absl::StrCat(err_code, ": ", err_msg));
  }

  int rounds_since_update = 0;
  if (auto st = ReadNonNegativeIntField(root, "rounds_since_update",
                                        &rounds_since_update);
      !st.ok()) {
    return st;
  }

  bool boundary_dirty = false;
  if (const json* dirty_field = ::agentflow::JsonField(root, "boundary_dirty");
      dirty_field != nullptr) {
    if (!dirty_field->is_boolean()) {
      return absl::InvalidArgumentError("'boundary_dirty' must be a boolean");
    }
    boundary_dirty = dirty_field->get<bool>();
  }

  int continuations = 0;
  if (auto st = ReadNonNegativeIntField(root, "premature_stop_continuations",
                                        &continuations);
      !st.ok()) {
    return st;
  }

  std::string last_fp;
  if (const json* fp_field =
          ::agentflow::JsonField(root, "last_stop_guard_fingerprint");
      fp_field != nullptr) {
    if (!fp_field->is_string()) {
      return absl::InvalidArgumentError(
          "'last_stop_guard_fingerprint' must be a string");
    }
    last_fp = fp_field->get<std::string>();
  }

  std::lock_guard<std::mutex> lock(mu_);
  steps_ = std::move(parsed_steps);
  rounds_since_update_ = rounds_since_update;
  boundary_dirty_ = boundary_dirty;
  premature_stop_continuations_ = continuations;
  last_stop_guard_fingerprint_ = std::move(last_fp);
  return absl::OkStatus();
}

bool StepTracker::HasIncompleteStepsLocked() const {
  for (const auto& item : steps_) {
    if (IsIncompleteStatus(item.status)) return true;
  }
  return false;
}

StepSummary StepTracker::SummaryLocked() const {
  StepSummary s;
  s.total = steps_.size();
  for (const auto& item : steps_) {
    switch (item.status) {
      case StepStatus::kPending: ++s.pending; break;
      case StepStatus::kInProgress: ++s.in_progress; break;
      case StepStatus::kDone: ++s.done; break;
      case StepStatus::kSkipped: ++s.skipped; break;
      case StepStatus::kFailed: ++s.failed; break;
    }
  }
  return s;
}

std::string StepTracker::ComputeFingerprintLocked() const {
  std::string fp;
  for (const auto& item : steps_) {
    absl::StrAppend(&fp, StepStatusToString(item.status), ":",
                    item.title.size(), ":", item.title);
    if (!item.note.empty()) {
      absl::StrAppend(&fp, ":", item.note.size(), ":", item.note);
    }
    absl::StrAppend(&fp, "\n");
  }
  return fp;
}

std::string StepTracker::BuildReminderLocked() const {
  const StepSummary s = SummaryLocked();
  std::string out = absl::StrCat("<system-reminder>\nStep progress (", s.done, "/",
                                 s.total, " done, ", s.pending + s.in_progress,
                                 " remaining):\n");
  for (std::size_t i = 0; i < steps_.size(); ++i) {
    absl::StrAppend(&out, i + 1, ". [", StepStatusToString(steps_[i].status),
                    "] ", steps_[i].title);
    if (steps_[i].status == StepStatus::kInProgress &&
        !steps_[i].note.empty()) {
      absl::StrAppend(&out, " (note: ", steps_[i].note, ")");
    }
    absl::StrAppend(&out, "\n");
  }
  absl::StrAppend(&out, "When advancing or revising the plan, call update_steps "
                        "in parallel with your next action tool.\n</system-reminder>");
  return out;
}

std::string StepTracker::BuildContinuationPromptLocked() const {
  const StepSummary s = SummaryLocked();
  std::string out = absl::StrCat(
      "<system-reminder>\nIncomplete steps remain (", s.done, "/", s.total,
      " done, ", s.pending + s.in_progress, " remaining):\n");
  for (std::size_t i = 0; i < steps_.size(); ++i) {
    if (!IsIncompleteStatus(steps_[i].status)) continue;
    absl::StrAppend(&out, i + 1, ". [", StepStatusToString(steps_[i].status),
                    "] ", steps_[i].title);
    if (steps_[i].status == StepStatus::kInProgress &&
        !steps_[i].note.empty()) {
      absl::StrAppend(&out, " (note: ", steps_[i].note, ")");
    }
    absl::StrAppend(&out, "\n");
  }
  absl::StrAppend(&out, "Continue executing the remaining steps (calling "
                        "update_steps in parallel with your next action tool), or "
                        "finalize all steps as done/skipped if work is already "
                        "complete or blocked.\n</system-reminder>");
  return out;
}

std::shared_ptr<::agentflow::Tool> MakeUpdateStepsTool(
    std::shared_ptr<StepTracker> tracker) {
  ::agentflow::ToolSchema schema{
      std::string(kUpdateStepsToolName),
      "Track and update your ordered execution checklist for multi-step tasks "
      "(>= 3 distinct steps; skip for simple 1-2 step requests). Always send "
      "the full ordered list (pass steps: [] to clear). Zero-RTT parallel call "
      "rule: invoke update_steps in parallel with the first real action tool "
      "of the step in the same tool-call turn—never spend a standalone turn "
      "only updating steps. When the final step finishes, mark all steps done "
      "or skipped.",
      std::string(kUpdateStepsParamsSchema)};
  auto fn = [tracker = std::move(tracker)](
                std::string_view args_json, std::string_view /*tool_call_id*/,
                const ::agentflow::CancelToken& cancel)
      -> asio::awaitable<std::string> {
    if (cancel.IsCancelled()) {
      co_return MakeErrorJson("cancelled", "invocation cancelled");
    }
    if (!tracker) {
      co_return MakeErrorJson("no_tracker", "step tracker is not attached");
    }
    co_return tracker->ApplyUpdate(args_json);
  };
  return std::make_shared<::agentflow::NativeFnTool>(std::move(schema),
                                                     std::move(fn));
}

}  // namespace agentflow::workflow
