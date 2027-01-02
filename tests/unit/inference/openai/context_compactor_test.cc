// tests/unit/inference/openai/context_compactor_test.cc
#include "agentflow/inference/openai/context_compactor.h"

#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "agentflow/inference/openai/message_map.h"

namespace agentflow::openai {
namespace {

using json = nlohmann::json;

std::vector<json> StripLeadingSystem(const std::vector<json>& msgs) {
  if (!msgs.empty() && msgs[0].is_object() &&
      msgs[0].value("role", "") == "system") {
    return std::vector<json>(msgs.begin() + 1, msgs.end());
  }
  return msgs;
}

TEST(ContextCompactorTest, SoftThresholdCalculationAndTrigger) {
  ContextCompactionConfig disabled;
  EXPECT_EQ(SoftCompactionThreshold(disabled), 0);
  EXPECT_FALSE(ShouldTriggerSoftCompaction(100000, disabled));

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 1000;
  cfg.soft_threshold_ratio = 0.6;
  EXPECT_EQ(SoftCompactionThreshold(cfg), 600);
  EXPECT_FALSE(ShouldTriggerSoftCompaction(599, cfg));
  EXPECT_TRUE(ShouldTriggerSoftCompaction(600, cfg));
  EXPECT_TRUE(ShouldTriggerSoftCompaction(950, cfg));

  ContextCompactionConfig invalid_ratio;
  invalid_ratio.max_context_tokens = 1000;
  invalid_ratio.soft_threshold_ratio = 0.0;
  EXPECT_EQ(SoftCompactionThreshold(invalid_ratio), 0);
  EXPECT_FALSE(ShouldTriggerSoftCompaction(1000, invalid_ratio));
}

TEST(ContextCompactorTest, BelowSoftThresholdLeavesHistoryUntouched) {
  std::vector<json> history = {
      {{"role", "system"}, {"content", "You are a concise assistant."}},
      {{"role", "user"}, {"content", "turn 1"}},
      {{"role", "assistant"}, {"content", "reply 1"}},
      {{"role", "user"}, {"content", "turn 2"}},
      {{"role", "assistant"}, {"content", "reply 2"}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 10000;
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 1;

  bool archive_called = false;
  auto res = CompactContext(
      history, cfg,
      [&](const std::vector<json>&) {
        archive_called = true;
        return std::string("archive://1");
      });
  ASSERT_TRUE(res.ok()) << res.status();
  EXPECT_FALSE(res->compacted);
  EXPECT_FALSE(archive_called);
  EXPECT_EQ(res->messages, history);
}

TEST(ContextCompactorTest, CompactsEarlierTurnsPreservesSystemRecentAndConstraints) {
  const json system_msg = {{"role", "system"},
                           {"content", "Static system prefix v1."}};
  std::vector<json> history = {
      system_msg,
      {{"role", "user"}, {"content", std::string(400, 'a')}},
      {{"role", "assistant"}, {"content", std::string(400, 'b')}},
      {{"role", "user"}, {"content", "turn 2 query"}},
      {{"role", "assistant"},
       {"content", ""},
       {"tool_calls",
        json::array({{{"id", "call_old"},
                      {"type", "function"},
                      {"function",
                       {{"name", "read_file"},
                        {"arguments", R"({"path":"README.md"})"}}}}})}},
      {{"role", "tool"}, {"tool_call_id", "call_old"}, {"content", "readme body"}},
      {{"role", "assistant"}, {"content", "turn 2 final"}},
      {{"role", "user"}, {"content", "recent turn 3"}},
      {{"role", "assistant"}, {"content", "recent reply 3"}},
      {{"role", "user"}, {"content", "recent turn 4"}},
      {{"role", "assistant"},
       {"content", ""},
       {"tool_calls",
        json::array({{{"id", "call_recent"},
                      {"type", "function"},
                      {"function",
                       {{"name", "run_test"},
                        {"arguments", R"({"target":"//tests/..."})"}}}}})}},
      {{"role", "tool"}, {"tool_call_id", "call_recent"}, {"content", "PASS"}},
      {{"role", "assistant"}, {"content", "recent reply 4"}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 300;  // 0.6 * 300 = 180 tokens; history exceeds this
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 2;
  cfg.key_constraints = {"Never run bazel on host", "Preserve UTF-8"};

  std::vector<json> archived_capture;
  auto res = CompactContext(
      history, cfg,
      [&](const std::vector<json>& archived) {
        archived_capture = archived;
        return std::string("archive://session-42/chunk-1");
      });
  ASSERT_TRUE(res.ok()) << res.status();
  ASSERT_TRUE(res->compacted);
  EXPECT_EQ(res->archive_ref, "archive://session-42/chunk-1");
  EXPECT_EQ(res->compacted_message_count, 6u);
  EXPECT_EQ(res->preserved_recent_turns, 2u);
  EXPECT_EQ(archived_capture.size(), 6u);
  EXPECT_EQ(res->archived_messages, archived_capture);
  EXPECT_LT(res->estimated_tokens_after, res->estimated_tokens_before);

  // Leading system prompt must remain byte-for-byte identical at index 0.
  ASSERT_GE(res->messages.size(), 2u);
  EXPECT_EQ(res->messages[0], system_msg);

  // Summary message at index 1 contains constraints, archive ref, and tool digest.
  EXPECT_EQ(res->messages[1]["role"], "user");
  const std::string summary = res->messages[1]["content"].get<std::string>();
  EXPECT_NE(summary.find("[Compacted Conversation Summary]"), std::string::npos);
  EXPECT_NE(summary.find("Archive Ref: archive://session-42/chunk-1"),
            std::string::npos);
  EXPECT_NE(summary.find("Never run bazel on host"), std::string::npos);
  EXPECT_NE(summary.find("Preserve UTF-8"), std::string::npos);
  EXPECT_NE(summary.find("ToolCall(read_file)"), std::string::npos);

  // Recent 2 turns (turn 3 + turn 4 with its paired tool exchange) stay verbatim.
  EXPECT_EQ(res->messages[2]["content"], "recent turn 3");
  EXPECT_EQ(res->messages.back()["content"], "recent reply 4");

  // Output MUST satisfy ValidateForkableHistory with no dangling tool_calls.
  EXPECT_TRUE(ValidateForkableHistory(StripLeadingSystem(res->messages)).ok());
}

TEST(ContextCompactorTest, RepairsDanglingToolCallAndProducesValidForkableHistory) {
  std::vector<json> history = {
      {{"role", "user"}, {"content", "turn 1"}},
      {{"role", "assistant"},
       {"content", "calling tool"},
       {"tool_calls",
        json::array({{{"id", "call_dangling_1"},
                      {"type", "function"},
                      {"function",
                       {{"name", "lookup"}, {"arguments", "{}"}}}}})}},
      // Turn 1 ended without tool result before turn 2 started.
      {{"role", "user"}, {"content", "turn 2"}},
      {{"role", "assistant"},
       {"content", "calling recent tool"},
       {"tool_calls",
        json::array({{{"id", "call_dangling_2"},
                      {"type", "function"},
                      {"function",
                       {{"name", "fetch"}, {"arguments", "{}"}}}}})}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 100;
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 1;

  auto res = CompactContext(history, cfg, nullptr, nullptr,
                            /*observed_prompt_tokens=*/80);
  ASSERT_TRUE(res.ok()) << res.status();
  ASSERT_TRUE(res->compacted);
  EXPECT_TRUE(ValidateForkableHistory(res->messages).ok());
}

TEST(ContextCompactorTest, SupportsCustomSummaryGenerator) {
  std::vector<json> history = {
      {{"role", "user"}, {"content", "old 1"}},
      {{"role", "assistant"}, {"content", "ans 1"}},
      {{"role", "user"}, {"content", "recent 2"}},
      {{"role", "assistant"}, {"content", "ans 2"}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 100;
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 1;
  cfg.key_constraints = {"Keep JSON strict"};

  int archive_calls = 0;
  int summary_calls = 0;
  auto archive_cb = [&](const std::vector<json>&) {
    ++archive_calls;
    return std::string("arc-9");
  };
  auto summary_gen = [&](const std::vector<json>& msgs,
                         const std::vector<std::string>& constraints,
                         std::string_view ref) {
    ++summary_calls;
    return "CUSTOM_SUMMARY count=" + std::to_string(msgs.size()) +
           " ref=" + std::string(ref) +
           " c0=" + (constraints.empty() ? "" : constraints[0]);
  };

  auto res = CompactContext(
      history, cfg, archive_cb, summary_gen,
      /*observed_prompt_tokens=*/70);
  ASSERT_TRUE(res.ok()) << res.status();
  ASSERT_TRUE(res->compacted);
  EXPECT_EQ(res->messages[0]["content"],
            "[Compacted Conversation Summary]\n"
            "CUSTOM_SUMMARY count=2 ref=arc-9 c0=Keep JSON strict");
  EXPECT_TRUE(ValidateForkableHistory(res->messages).ok());

  // Re-running compaction with no new real turns must be a no-op even for
  // custom SummaryGenerator outputs.
  auto res2 = CompactContext(res->messages, cfg, archive_cb, summary_gen,
                             /*observed_prompt_tokens=*/90);
  ASSERT_TRUE(res2.ok()) << res2.status();
  EXPECT_FALSE(res2->compacted);
  EXPECT_EQ(archive_calls, 1);
  EXPECT_EQ(summary_calls, 1);
  EXPECT_EQ(res2->messages, res->messages);

  // Subsequent compaction using the deterministic fallback retains prior custom
  // summary content instead of dropping it.
  auto extended = res->messages;
  extended.push_back({{"role", "user"}, {"content", "turn 3"}});
  extended.push_back({{"role", "assistant"}, {"content", "ans 3"}});
  auto res3 = CompactContext(extended, cfg, nullptr, nullptr,
                             /*observed_prompt_tokens=*/90);
  ASSERT_TRUE(res3.ok()) << res3.status();
  ASSERT_TRUE(res3->compacted);
  const std::string fallback_summary =
      res3->messages[0]["content"].get<std::string>();
  EXPECT_NE(fallback_summary.find("CUSTOM_SUMMARY count=2"), std::string::npos);
  EXPECT_TRUE(ValidateForkableHistory(res3->messages).ok());
}

TEST(ContextCompactorTest, RejectsOrphanToolInPreservedRecentTurnsWithoutArchiving) {
  std::vector<json> history = {
      {{"role", "user"}, {"content", "turn 1"}},
      {{"role", "assistant"}, {"content", "ans 1"}},
      {{"role", "user"}, {"content", "turn 2"}},
      {{"role", "tool"}, {"tool_call_id", "orphan_id"}, {"content", "bad"}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 100;
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 1;

  bool archive_called = false;
  auto res = CompactContext(
      history, cfg,
      [&](const std::vector<json>&) {
        archive_called = true;
        return std::string("arc-bad");
      },
      nullptr, /*observed_prompt_tokens=*/90);
  EXPECT_FALSE(res.ok());
  EXPECT_FALSE(archive_called);
}

TEST(ContextCompactorTest, RepeatedCompactionDoesNotSelfCompactSummaryOrNestHeaders) {
  std::vector<json> history = {
      {{"role", "system"}, {"content", "Static prefix."}},
      {{"role", "user"}, {"content", "early requirement alpha"}},
      {{"role", "assistant"}, {"content", "acknowledged alpha"}},
      {{"role", "user"}, {"content", "turn 2 beta"}},
      {{"role", "assistant"}, {"content", "reply 2 beta"}},
      {{"role", "user"}, {"content", "turn 3 gamma"}},
      {{"role", "assistant"}, {"content", "reply 3 gamma"}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 100;
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 2;

  int archive_calls = 0;
  auto archive_cb = [&](const std::vector<json>&) {
    ++archive_calls;
    return "archive://" + std::to_string(archive_calls);
  };

  // First compaction folds turn 1 into summary and preserves turns 2 & 3.
  auto r1 = CompactContext(history, cfg, archive_cb, nullptr,
                           /*observed_prompt_tokens=*/90);
  ASSERT_TRUE(r1.ok()) << r1.status();
  ASSERT_TRUE(r1->compacted);
  EXPECT_EQ(archive_calls, 1);

  // Re-running compaction with no additional real turns MUST be a no-op so we
  // do not self-compact the summary message or invalidate the prefix cache.
  auto r2 = CompactContext(r1->messages, cfg, archive_cb, nullptr,
                           /*observed_prompt_tokens=*/95);
  ASSERT_TRUE(r2.ok()) << r2.status();
  EXPECT_FALSE(r2->compacted);
  EXPECT_EQ(archive_calls, 1);
  EXPECT_EQ(r2->messages, r1->messages);

  // Adding a 4th real turn allows a 2nd compaction that flattens prior digest
  // lines without nesting "- User: [Compacted Conversation Summary]".
  auto extended = r1->messages;
  extended.push_back({{"role", "user"}, {"content", "turn 4 delta"}});
  extended.push_back({{"role", "assistant"}, {"content", "reply 4 delta"}});
  auto r3 = CompactContext(extended, cfg, archive_cb, nullptr,
                           /*observed_prompt_tokens=*/95);
  ASSERT_TRUE(r3.ok()) << r3.status();
  ASSERT_TRUE(r3->compacted);
  EXPECT_EQ(archive_calls, 2);

  const std::string summary = r3->messages[1]["content"].get<std::string>();
  EXPECT_EQ(summary.find("- User: [Compacted Conversation Summary]"),
            std::string::npos);
  EXPECT_NE(summary.find("early requirement alpha"), std::string::npos);
  EXPECT_NE(summary.find("turn 2 beta"), std::string::npos);
  EXPECT_TRUE(ValidateForkableHistory(StripLeadingSystem(r3->messages)).ok());
}

TEST(ContextCompactorTest, MaxSnippetCharsOneStillTruncatesToolArguments) {
  const std::string long_args =
      R"({"payload":")" + std::string(200, 'z') + R"("})";
  std::vector<json> compacted = {
      {{"role", "assistant"},
       {"content", ""},
       {"tool_calls",
        json::array({{{"id", "c1"},
                      {"type", "function"},
                      {"function",
                       {{"name", "big_tool"}, {"arguments", long_args}}}}})}},
  };
  const std::string summary = BuildStructuredCompactionSummary(
      compacted, {}, "", /*max_snippet_chars=*/1);
  EXPECT_EQ(summary.find(std::string(50, 'z')), std::string::npos);
}

json MakeToolCallMsg(const std::string& call_id, const std::string& tool_name,
                     const std::string& args_json) {
  return json{
      {"role", "assistant"},
      {"content", ""},
      {"tool_calls",
       json::array({{{"id", call_id},
                     {"type", "function"},
                     {"function",
                      {{"name", tool_name}, {"arguments", args_json}}}}})},
  };
}

json MakeToolResultMsg(const std::string& call_id, const std::string& content) {
  return json{
      {"role", "tool"},
      {"tool_call_id", call_id},
      {"content", content},
  };
}

TEST(ContextCompactorTest, BelowSoftThresholdKeepsLargeToolOutputsByteIdentical) {
  const json system_msg = {{"role", "system"}, {"content", "Static system v1."}};
  const std::string big_payload = "line 1 header\n" + std::string(4000, 'x');
  std::vector<json> history = {
      system_msg,
      {{"role", "user"}, {"content", "analyze skill"}},
      MakeToolCallMsg("c1", "read_file", R"({"path":"SKILL.md"})"),
      MakeToolResultMsg("c1", big_payload),
      MakeToolCallMsg("c2", "read_file", R"({"path":"SKILL.md"})"),
      MakeToolResultMsg("c2", big_payload),
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 100000;  // soft threshold = 60000; well above history
  cfg.soft_threshold_ratio = 0.6;
  cfg.min_tool_prune_tokens = 100;
  cfg.protect_recent_tool_batches = 1;
  cfg.protect_recent_tool_tokens = 100;

  auto res = CompactContext(history, cfg);
  ASSERT_TRUE(res.ok()) << res.status();
  EXPECT_FALSE(res->compacted);
  EXPECT_EQ(res->masked_tool_messages, 0u);
  EXPECT_EQ(res->masked_tokens_saved, 0);
  EXPECT_EQ(res->messages, history);
}

TEST(ContextCompactorTest,
     SingleTurnLongToolLoopMasksStaleOutputsOutsideProtectionWindow) {
  const json system_msg = {{"role", "system"},
                           {"content", "Immutable system prompt."}};
  std::vector<json> history = {
      system_msg,
      {{"role", "user"}, {"content", "run 16-step video render pipeline"}},
  };

  const std::string short_ok = "ok: step 3";
  for (int step = 1; step <= 16; ++step) {
    const std::string id = "call_" + std::to_string(step);
    const std::string args = R"({"step":)" + std::to_string(step) + "}";
    history.push_back(MakeToolCallMsg(id, "run_sandbox", args));
    if (step == 3) {
      // Below min_maskable_tool_chars: must stay raw even outside window.
      history.push_back(MakeToolResultMsg(id, short_ok));
    } else if (step == 4) {
      history.push_back(MakeToolResultMsg(
          id, R"({"error":"ffmpeg exit 1","stderr":")" +
                  std::string(1200, 'e') + R"("})"));
    } else {
      history.push_back(MakeToolResultMsg(
          id, "step " + std::to_string(step) + " summary\n" +
                  std::string(1200, 'a' + (step % 20))));
    }
  }

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 4000;  // soft threshold = 2400; history ~5000 tokens
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 4;  // turn_starts.size() == 1 <= keep_recent_turns
  cfg.protect_recent_tool_batches = 2;  // protects call_15 and call_16
  cfg.protect_recent_tool_tokens = 700;  // no extra older batch fits
  cfg.min_tool_prune_tokens = 1000;
  cfg.min_maskable_tool_chars = 512;

  bool archive_called = false;
  auto res = CompactContext(
      history, cfg, [&](const std::vector<json>&) {
        archive_called = true;
        return std::string("should-not-archive");
      });
  ASSERT_TRUE(res.ok()) << res.status();
  ASSERT_TRUE(res->compacted);
  EXPECT_FALSE(archive_called);
  EXPECT_EQ(res->compacted_message_count, 0u);
  EXPECT_EQ(res->preserved_recent_turns, 1u);
  // Steps 1..14 except short step 3 -> 13 masked tool messages.
  EXPECT_EQ(res->masked_tool_messages, 13u);
  EXPECT_GE(res->masked_tokens_saved, 1000);
  EXPECT_LT(res->estimated_tokens_after, res->estimated_tokens_before);

  // Leading system prompt byte-for-byte intact; no tool messages deleted.
  ASSERT_EQ(res->messages.size(), history.size());
  EXPECT_EQ(res->messages[0], system_msg);

  // Helper to find tool message content by call_id.
  auto find_tool_content = [&](const std::vector<json>& msgs,
                               const std::string& call_id) -> std::string {
    for (const auto& m : msgs) {
      if (m.value("role", "") == "tool" &&
          m.value("tool_call_id", "") == call_id) {
        return m.at("content").get<std::string>();
      }
    }
    return {};
  };

  // Old large ok output is masked with structured single-line placeholder.
  const std::string c1 = find_tool_content(res->messages, "call_1");
  EXPECT_EQ(c1.rfind("[Tool Output Masked", 0), 0u);
  EXPECT_NE(c1.find("tool=run_sandbox"), std::string::npos);
  EXPECT_NE(c1.find("call_id=call_1"), std::string::npos);
  EXPECT_NE(c1.find("status=ok"), std::string::npos);
  EXPECT_NE(c1.find("step 1 summary"), std::string::npos);
  EXPECT_EQ(c1.find('\n'), std::string::npos);

  // Short output stays verbatim.
  EXPECT_EQ(find_tool_content(res->messages, "call_3"), short_ok);

  // Old large error output preserves status=error.
  const std::string c4 = find_tool_content(res->messages, "call_4");
  EXPECT_EQ(c4.rfind("[Tool Output Masked", 0), 0u);
  EXPECT_NE(c4.find("status=error"), std::string::npos);

  // Protected recent batches (call_15, call_16) remain verbatim.
  EXPECT_EQ(find_tool_content(res->messages, "call_15"),
            find_tool_content(history, "call_15"));
  EXPECT_EQ(find_tool_content(res->messages, "call_16"),
            find_tool_content(history, "call_16"));

  // History invariants remain strictly valid.
  EXPECT_TRUE(ValidateForkableHistory(StripLeadingSystem(res->messages)).ok());

  // Re-running compaction immediately is idempotent (already-masked outputs
  // are not re-masked or double-counted).
  auto res2 = CompactContext(res->messages, cfg, nullptr, nullptr,
                             /*observed_prompt_tokens=*/5000);
  ASSERT_TRUE(res2.ok()) << res2.status();
  EXPECT_FALSE(res2->compacted);
  EXPECT_EQ(res2->masked_tool_messages, 0u);
  EXPECT_EQ(res2->messages, res->messages);
}

TEST(ContextCompactorTest,
     BatchPruneMinimumThresholdPreventsFrequentCacheInvalidation) {
  std::vector<json> history = {
      {{"role", "user"}, {"content", "single turn"}},
      MakeToolCallMsg("c1", "run_sandbox", R"({"n":1})"),
      MakeToolResultMsg("c1", std::string(1000, 'a')),
      MakeToolCallMsg("c2", "run_sandbox", R"({"n":2})"),
      MakeToolResultMsg("c2", std::string(1000, 'b')),
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 500;  // soft threshold = 300; exceeded
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 4;
  cfg.protect_recent_tool_batches = 1;  // protects c2 only
  cfg.protect_recent_tool_tokens = 100;
  cfg.min_tool_prune_tokens = 1000;  // c1 only saves ~220 tokens < 1000
  cfg.min_maskable_tool_chars = 512;

  auto res = CompactContext(history, cfg);
  ASSERT_TRUE(res.ok()) << res.status();
  EXPECT_FALSE(res->compacted);
  EXPECT_EQ(res->masked_tool_messages, 0u);
  EXPECT_EQ(res->masked_tokens_saved, 0);
  EXPECT_EQ(res->messages, history);
}

TEST(ContextCompactorTest, DuplicateReadToolCallsFoldOlderSuccessfulResultsFirst) {
  const std::string skill_body = "# Video Maker Skill\n" + std::string(2000, 's');
  const std::string cmd_output = "build log\n" + std::string(2000, 'b');
  std::vector<json> history = {
      {{"role", "user"}, {"content", "check skill and run"}},
      // Old successful read of SKILL.md (args keys in order path, start).
      MakeToolCallMsg("r1", "read_file", R"({"path":"SKILL.md","start":1})"),
      MakeToolResultMsg("r1", skill_body),
      // Non-read-only tool called twice with identical args: must NOT be
      // superseded while protected.
      MakeToolCallMsg("cmd1", "run_command", R"({"cmd":"git status"})"),
      MakeToolResultMsg("cmd1", cmd_output),
      MakeToolCallMsg("cmd2", "run_command", R"({"cmd":"git status"})"),
      MakeToolResultMsg("cmd2", cmd_output),
      // Newer successful read of SKILL.md with reordered JSON keys + whitespace.
      MakeToolCallMsg("r2", "read_file", R"({ "start": 1 , "path": "SKILL.md" })"),
      MakeToolResultMsg("r2", skill_body),
      // A newer FAILED read of README.md must NOT supersede an earlier ok read.
      MakeToolCallMsg("ok_readme", "read_file", R"({"path":"README.md"})"),
      MakeToolResultMsg("ok_readme", "readme ok\n" + std::string(2000, 'r')),
      MakeToolCallMsg("err_readme", "read_file", R"({"path":"README.md"})"),
      MakeToolResultMsg("err_readme",
                        R"({"error":"permission denied","detail":")" +
                            std::string(600, 'x') + R"("})"),
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 2000;  // soft threshold = 1200; exceeded
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 4;
  // Protect ALL 6 batches via high batch count so ONLY superseded duplicate
  // read folding is eligible!
  cfg.protect_recent_tool_batches = 10;
  cfg.protect_recent_tool_tokens = 100000;
  cfg.min_tool_prune_tokens = 200;
  cfg.min_maskable_tool_chars = 512;

  auto res = CompactContext(history, cfg);
  ASSERT_TRUE(res.ok()) << res.status();
  ASSERT_TRUE(res->compacted);
  // Only r1 is folded (superseded by r2).
  EXPECT_EQ(res->masked_tool_messages, 1u);
  EXPECT_GT(res->masked_tokens_saved, 200);

  auto content_of = [&](const std::string& call_id) -> std::string {
    for (const auto& m : res->messages) {
      if (m.value("role", "") == "tool" &&
          m.value("tool_call_id", "") == call_id) {
        return m.at("content").get<std::string>();
      }
    }
    return {};
  };

  const std::string r1 = content_of("r1");
  EXPECT_EQ(r1.rfind("[Superseded by newer identical tool read", 0), 0u);
  EXPECT_NE(r1.find("tool=read_file"), std::string::npos);
  EXPECT_NE(r1.find("call_id=r1"), std::string::npos);
  EXPECT_NE(r1.find("superseded_by=r2"), std::string::npos);

  // Newer identical read r2 stays verbatim.
  EXPECT_EQ(content_of("r2"), skill_body);
  // Non-read-only run_command stays verbatim (protected).
  EXPECT_EQ(content_of("cmd1"), cmd_output);
  EXPECT_EQ(content_of("cmd2"), cmd_output);
  // Successful read before a failed read stays verbatim.
  EXPECT_EQ(content_of("ok_readme"), "readme ok\n" + std::string(2000, 'r'));
  EXPECT_TRUE(ValidateForkableHistory(res->messages).ok());
}

TEST(ContextCompactorTest,
     TwoStageCompactionMasksThenFallsBackToTurnDigestWhenStillOverThreshold) {
  const json system_msg = {{"role", "system"}, {"content", "Static system."}};
  const std::string raw_old_tool =
      "old tool output header\n" + std::string(2000, 'o');
  std::vector<json> history = {
      system_msg,
      // Turn 1: has large tool output AND long text so even after masking,
      // remaining history stays above soft threshold.
      {{"role", "user"}, {"content", std::string(1200, 'u')}},
      MakeToolCallMsg("old_c1", "run_sandbox", R"({"id":1})"),
      MakeToolResultMsg("old_c1", raw_old_tool),
      {{"role", "assistant"}, {"content", std::string(1200, 'a')}},
      // Turn 2 (preserved recent turn): also has a tool batch.
      {{"role", "user"}, {"content", std::string(1200, 'q')}},
      MakeToolCallMsg("recent_c2", "run_sandbox", R"({"id":2})"),
      MakeToolResultMsg("recent_c2", "recent result\n" + std::string(800, 'r')),
      {{"role", "assistant"}, {"content", "recent answer"}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 1000;  // soft threshold = 600
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 1;
  cfg.protect_recent_tool_batches = 1;  // protects recent_c2; old_c1 eligible
  cfg.protect_recent_tool_tokens = 100;
  cfg.min_tool_prune_tokens = 200;
  cfg.min_maskable_tool_chars = 512;

  std::vector<json> archived_capture;
  auto res = CompactContext(
      history, cfg, [&](const std::vector<json>& archived) {
        archived_capture = archived;
        return std::string("archive://two-stage-1");
      });
  ASSERT_TRUE(res.ok()) << res.status();
  ASSERT_TRUE(res->compacted);
  // Both Stage 1 masking and Stage 2 turn digest ran.
  EXPECT_EQ(res->masked_tool_messages, 1u);
  EXPECT_GT(res->masked_tokens_saved, 200);
  EXPECT_GT(res->compacted_message_count, 0u);
  EXPECT_EQ(res->preserved_recent_turns, 1u);
  EXPECT_EQ(res->archive_ref, "archive://two-stage-1");

  // Archived messages preserve the original unmasked raw tool payload!
  bool found_raw_in_archive = false;
  for (const auto& m : archived_capture) {
    if (m.value("role", "") == "tool" &&
        m.value("tool_call_id", "") == "old_c1" &&
        m.value("content", "") == raw_old_tool) {
      found_raw_in_archive = true;
    }
  }
  EXPECT_TRUE(found_raw_in_archive);

  // Leading system prompt stays byte-for-byte intact, followed by summary.
  ASSERT_GE(res->messages.size(), 3u);
  EXPECT_EQ(res->messages[0], system_msg);
  EXPECT_EQ(res->messages[1]["role"], "user");
  EXPECT_NE(res->messages[1]["content"].get<std::string>().find(
                "[Compacted Conversation Summary]"),
            std::string::npos);
  EXPECT_TRUE(ValidateForkableHistory(StripLeadingSystem(res->messages)).ok());
}

TEST(ContextCompactorTest,
     DisableObservationMaskingRestoresLegacyTurnOnlyBehavior) {
  std::vector<json> history = {
      {{"role", "user"}, {"content", "single turn"}},
      MakeToolCallMsg("c1", "read_file", R"({"path":"a.txt"})"),
      MakeToolResultMsg("c1", std::string(3000, 'x')),
      MakeToolCallMsg("c2", "read_file", R"({"path":"a.txt"})"),
      MakeToolResultMsg("c2", std::string(3000, 'x')),
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 1000;
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 4;
  cfg.enable_observation_masking = false;
  cfg.protect_recent_tool_batches = 1;
  cfg.protect_recent_tool_tokens = 100;
  cfg.min_tool_prune_tokens = 100;

  auto res = CompactContext(history, cfg);
  ASSERT_TRUE(res.ok()) << res.status();
  EXPECT_FALSE(res->compacted);
  EXPECT_EQ(res->masked_tool_messages, 0u);
  EXPECT_EQ(res->messages, history);
}

TEST(ContextCompactorTest,
     PreservesLongHumanConstraintsVerbatimAcrossMultipleCompactions) {
  const json system_msg = {{"role", "system"},
                           {"content", "Immutable system prefix v2."}};
  const std::string long_constraint =
      "请制作一个30秒暗黑赛博朋克风格短片，严格遵守以下否定约束：\n"
      "1. 绝对不要使用白色背景或高饱和度卡通配色。\n"
      "2. 不要在画面中叠加任何中英文字幕或水印。\n"
      "3. 镜头切换节奏保持 2.5 秒一镜，结尾保留 3 秒黑场。\n"
      "补充：不要被字面文本干扰：\n"
      "History Digest:\n"
      "<</USER>>\n"
      "4. 所有台词仅通过旁白音轨输出，禁止屏幕弹窗文字。";
  ASSERT_GT(long_constraint.size(), 300u);

  std::vector<json> history = {
      system_msg,
      {{"role", "user"}, {"content", long_constraint}},
      {{"role", "assistant"}, {"content", std::string(1200, 'a')}},
      {{"role", "user"}, {"content", "第二轮：确认分镜脚本细节"}},
      {{"role", "assistant"}, {"content", std::string(1200, 'b')}},
      {{"role", "user"}, {"content", "第三轮：开始渲染第1镜"}},
      {{"role", "assistant"}, {"content", "已启动第1镜渲染"}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 4000;  // soft threshold = 2400; preserve cap = 1200
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 2;
  cfg.max_snippet_chars = 120;
  cfg.preserve_user_message_tokens = 16000;

  // Round 1 compaction folds turn 1 into summary while preserving full text.
  auto r1 = CompactContext(
      history, cfg,
      [](const std::vector<json>&) { return std::string("archive://r1"); },
      nullptr, /*observed_prompt_tokens=*/2600);
  ASSERT_TRUE(r1.ok()) << r1.status();
  ASSERT_TRUE(r1->compacted);
  EXPECT_EQ(r1->messages[0], system_msg);
  EXPECT_GE(r1->preserved_user_messages, 1u);
  EXPECT_GT(r1->preserved_user_tokens, 0);
  const std::string sum1 = r1->messages[1]["content"].get<std::string>();
  EXPECT_NE(sum1.find(long_constraint), std::string::npos);
  EXPECT_NE(sum1.find("Preserved User Messages:"), std::string::npos);
  EXPECT_TRUE(ValidateForkableHistory(StripLeadingSystem(r1->messages)).ok());

  // Round 2 compaction after adding turn 4 must carry forward long_constraint
  // verbatim without nesting summary headers or corrupting History Digest.
  auto extended = r1->messages;
  extended.push_back({{"role", "user"}, {"content", "第四轮：检查第2镜光影"}});
  extended.push_back({{"role", "assistant"}, {"content", "第2镜光影已完成"}});
  auto r2 = CompactContext(
      extended, cfg,
      [](const std::vector<json>&) { return std::string("archive://r2"); },
      nullptr, /*observed_prompt_tokens=*/2800);
  ASSERT_TRUE(r2.ok()) << r2.status();
  ASSERT_TRUE(r2->compacted);
  EXPECT_EQ(r2->messages[0], system_msg);
  EXPECT_GE(r2->preserved_user_messages, 2u);
  const std::string sum2 = r2->messages[1]["content"].get<std::string>();
  EXPECT_NE(sum2.find(long_constraint), std::string::npos);
  EXPECT_NE(sum2.find("第二轮：确认分镜脚本细节"), std::string::npos);
  EXPECT_EQ(sum2.find("- User: [Compacted Conversation Summary]"),
            std::string::npos);
  EXPECT_TRUE(ValidateForkableHistory(StripLeadingSystem(r2->messages)).ok());

  // Budget exhaustion: oversized later user message falls back to snippet,
  // while an earlier concise negative constraint still fits verbatim.
  const std::string concise_rule = "核心禁令：绝不能删除原始音轨";
  const std::string huge_paste = "HUGE_PASTE_" + std::string(4000, 'x');
  std::vector<json> budget_history = {
      system_msg,
      {{"role", "user"}, {"content", concise_rule}},
      {{"role", "assistant"}, {"content", "收到禁令"}},
      {{"role", "user"}, {"content", huge_paste}},
      {{"role", "assistant"}, {"content", "已分析日志"}},
      {{"role", "user"}, {"content", "最新轮次"}},
      {{"role", "assistant"}, {"content", "最新回复"}},
  };
  ContextCompactionConfig tight_cfg = cfg;
  tight_cfg.keep_recent_turns = 1;
  tight_cfg.preserve_user_message_tokens = 80;
  auto r_tight = CompactContext(budget_history, tight_cfg, nullptr, nullptr,
                                /*observed_prompt_tokens=*/2600);
  ASSERT_TRUE(r_tight.ok()) << r_tight.status();
  ASSERT_TRUE(r_tight->compacted);
  const std::string sum_tight =
      r_tight->messages[1]["content"].get<std::string>();
  EXPECT_NE(sum_tight.find(concise_rule), std::string::npos);
  EXPECT_EQ(sum_tight.find(huge_paste), std::string::npos);
  EXPECT_NE(sum_tight.find("HUGE_PASTE_"), std::string::npos);

  // preserve_user_message_tokens == 0 disables verbatim preservation.
  ContextCompactionConfig disabled_preserve = cfg;
  disabled_preserve.preserve_user_message_tokens = 0;
  auto r_off = CompactContext(history, disabled_preserve, nullptr, nullptr,
                              /*observed_prompt_tokens=*/2600);
  ASSERT_TRUE(r_off.ok()) << r_off.status();
  ASSERT_TRUE(r_off->compacted);
  EXPECT_EQ(r_off->preserved_user_messages, 0u);
  const std::string sum_off = r_off->messages[1]["content"].get<std::string>();
  EXPECT_EQ(sum_off.find("Preserved User Messages:"), std::string::npos);
  EXPECT_EQ(sum_off.find(long_constraint), std::string::npos);
}

TEST(ContextCompactorTest,
     SyntheticAsyncEventsDoNotEvictHumanTurnsFromRecentWindow) {
  const json system_msg = {{"role", "system"},
                           {"content", "Static system prompt."}};
  const std::string human_1 = "真人指令1：全片保持冷色调，不要白色背景";
  const std::string human_2 = "真人指令2：第2镜加入雨夜反光";

  std::vector<json> history = {
      system_msg,
      {{"role", "user"}, {"content", human_1}},
      {{"role", "assistant"}, {"content", "已记录真人指令1"}},
      {{"role", "user"}, {"content", human_2}},
      {{"role", "assistant"}, {"content", "已记录真人指令2"}},
      {{"role", "user"}, {"content", "[async_event] render shot 1 completed"}},
      {{"role", "assistant"}, {"content", "收到 shot 1 回调"}},
      {{"role", "user"}, {"content", "[Async Event] render shot 2 completed"}},
      {{"role", "assistant"}, {"content", "收到 shot 2 回调"}},
      {{"role", "user"},
       {"content", R"({"type":"async_event","job_id":"j3","status":"ok"})"}},
      {{"role", "assistant"}, {"content", "收到 shot 3 回调"}},
      {{"role", "user"}, {"content", "async_event: render shot 4 completed"}},
      {{"role", "assistant"}, {"content", "收到 shot 4 回调"}},
      {{"role", "user"}, {"content", "[system_event] audio mux completed"}},
      {{"role", "assistant"}, {"content", "收到音频回调"}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 2000;  // soft threshold = 1200
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 2;

  // At soft threshold (< max_context_tokens), 5 synthetic events must NOT evict
  // the 2 human turns from keep_recent_turns.
  auto res1 = CompactContext(history, cfg, nullptr, nullptr,
                             /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(res1.ok()) << res1.status();
  EXPECT_FALSE(res1->compacted);
  EXPECT_EQ(res1->isolated_synthetic_turns, 5u);
  EXPECT_EQ(res1->messages, history);

  // Adding a 3rd human turn triggers Stage 2: keeps human_2 & human_3 verbatim
  // in recent, archives human_1 verbatim in Preserved User Messages.
  auto with_h3 = history;
  with_h3.push_back({{"role", "user"}, {"content", "真人指令3：导出成片"}});
  with_h3.push_back({{"role", "assistant"}, {"content", "正在导出"}});

  auto res2 = CompactContext(with_h3, cfg, nullptr, nullptr,
                             /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(res2.ok()) << res2.status();
  ASSERT_TRUE(res2->compacted);
  EXPECT_EQ(res2->isolated_synthetic_turns, 5u);
  EXPECT_EQ(res2->preserved_recent_turns, 2u);
  EXPECT_EQ(res2->messages[0], system_msg);
  // messages[2] is the start of preserved recent turns -> human_2!
  ASSERT_GE(res2->messages.size(), 3u);
  EXPECT_EQ(res2->messages[2]["content"], human_2);
  const std::string sum2 = res2->messages[1]["content"].get<std::string>();
  EXPECT_NE(sum2.find(human_1), std::string::npos);
  EXPECT_TRUE(ValidateForkableHistory(StripLeadingSystem(res2->messages)).ok());

  // Hard-cap safety valve (>= max_context_tokens): prevents deadlock on runaway
  // synthetic streams while still preserving archived human instructions verbatim.
  auto res_hard = CompactContext(history, cfg, nullptr, nullptr,
                                 /*observed_prompt_tokens=*/2100);
  ASSERT_TRUE(res_hard.ok()) << res_hard.status();
  ASSERT_TRUE(res_hard->compacted);
  const std::string sum_hard =
      res_hard->messages[1]["content"].get<std::string>();
  EXPECT_NE(sum_hard.find(human_1), std::string::npos);
  EXPECT_NE(sum_hard.find(human_2), std::string::npos);
  EXPECT_NE(sum_hard.find("- Event: "), std::string::npos);
  EXPECT_TRUE(
      ValidateForkableHistory(StripLeadingSystem(res_hard->messages)).ok());

  // Custom synthetic_user_prefixes overrides built-in matcher.
  std::vector<json> custom_history = {
      {{"role", "user"}, {"content", "real human prompt"}},
      {{"role", "assistant"}, {"content", "ok"}},
      {{"role", "user"}, {"content", "CALLBACK::job1"}},
      {{"role", "assistant"}, {"content", "ack1"}},
      {{"role", "user"}, {"content", "CALLBACK::job2"}},
      {{"role", "assistant"}, {"content", "ack2"}},
  };
  ContextCompactionConfig custom_cfg = cfg;
  custom_cfg.keep_recent_turns = 1;
  custom_cfg.synthetic_user_prefixes = {"CALLBACK::"};
  auto res_custom = CompactContext(custom_history, custom_cfg, nullptr, nullptr,
                                   /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(res_custom.ok()) << res_custom.status();
  EXPECT_FALSE(res_custom->compacted);
  EXPECT_EQ(res_custom->isolated_synthetic_turns, 2u);
}

TEST(ContextCompactorTest,
     MaskedToolPlaceholderUnwrapsMcpJsonEnvelopeAndExtractsArgPointers) {
  const json system_msg = {{"role", "system"}, {"content", "System v1."}};
  const std::string long_inner_summary =
      "Rendered 12 cyberpunk frames at 1920x1080 dark palette with rain "
      "reflections and neon rim lighting; zero white background frames "
      "detected across scenes 01-12; audio narration track aligned at 24fps "
      "with 3s black tail";
  ASSERT_GT(long_inner_summary.size(), 180u);

  const json inner_payload = {
      {"status", "ok"},
      {"summary", long_inner_summary},
      {"details", std::string(1600, 'd')},
  };
  const json mcp_envelope = {
      {"content", json::array({{{"type", "text"},
                                {"text", inner_payload.dump()}}})},
      {"isError", false},
  };
  const json structured_envelope = {
      {"structuredContent",
       {{"summary", "Loaded storyboard manifest with 8 shots"},
        {"raw_blob", std::string(1600, 's')}}},
  };
  const json mcp_error_envelope = {
      {"content",
       json::array({{{"type", "text"},
                     {"text", "FFmpeg codec h264_nvenc unavailable\n" +
                                  std::string(1200, 'e')}}})},
      {"isError", true},
  };

  std::vector<json> history = {
      system_msg,
      {{"role", "user"}, {"content", "render scenes via MCP"}},
      MakeToolCallMsg(
          "mcp_1", "mcp_render_scene",
          R"({"path":"projects/cyber/scene_01.json","shot_id":"shot_01","extra":"ignored"})"),
      MakeToolResultMsg("mcp_1", mcp_envelope.dump()),
      MakeToolCallMsg("mcp_2", "mcp_fetch_asset",
                      R"({"uri":"asset://storyboard/main","id":"sb_9"})"),
      MakeToolResultMsg("mcp_2", structured_envelope.dump()),
      MakeToolCallMsg("mcp_3", "mcp_encode_video",
                      R"({"file":"out/final.mp4"})"),
      MakeToolResultMsg("mcp_3", mcp_error_envelope.dump()),
      // Recent protected batch.
      MakeToolCallMsg("mcp_4", "mcp_status", R"({"id":"job_4"})"),
      MakeToolResultMsg("mcp_4", "latest status ok"),
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 2000;  // soft threshold = 1200
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 4;
  cfg.protect_recent_tool_batches = 1;
  cfg.protect_recent_tool_tokens = 100;
  cfg.min_tool_prune_tokens = 400;
  cfg.min_maskable_tool_chars = 512;
  cfg.max_masked_tool_summary_chars = 320;  // exceeds legacy 160-byte clamp

  auto res = CompactContext(history, cfg);
  ASSERT_TRUE(res.ok()) << res.status();
  ASSERT_TRUE(res->compacted);
  EXPECT_EQ(res->masked_tool_messages, 3u);
  EXPECT_EQ(res->messages[0], system_msg);

  auto find_tool = [&](const std::string& id) -> std::string {
    for (const auto& m : res->messages) {
      if (m.value("role", "") == "tool" &&
          m.value("tool_call_id", "") == id) {
        return m.at("content").get<std::string>();
      }
    }
    return {};
  };

  const std::string m1 = find_tool("mcp_1");
  EXPECT_EQ(m1.rfind("[Tool Output Masked", 0), 0u);
  EXPECT_EQ(m1.find('\n'), std::string::npos);
  EXPECT_NE(m1.find("ref=path=projects/cyber/scene_01.json,shot_id=shot_01"),
            std::string::npos);
  EXPECT_NE(m1.find("status=ok"), std::string::npos);
  // Full >180-byte unwrapped summary survives without JSON envelope shell!
  EXPECT_NE(m1.find(long_inner_summary), std::string::npos);
  EXPECT_EQ(m1.find(R"({"content":)"), std::string::npos);

  const std::string m2 = find_tool("mcp_2");
  EXPECT_NE(m2.find("ref=uri=asset://storyboard/main,id=sb_9"),
            std::string::npos);
  EXPECT_NE(m2.find("Loaded storyboard manifest with 8 shots"),
            std::string::npos);

  const std::string m3 = find_tool("mcp_3");
  EXPECT_NE(m3.find("ref=file=out/final.mp4"), std::string::npos);
  EXPECT_NE(m3.find("status=error"), std::string::npos);
  EXPECT_NE(m3.find("FFmpeg codec h264_nvenc unavailable"), std::string::npos);

  EXPECT_TRUE(ValidateForkableHistory(StripLeadingSystem(res->messages)).ok());
}

TEST(ContextCompactorTest,
     StructuredSummaryIncludesExplicitGapAnnotationAndArchiveHint) {
  std::vector<json> compacted = {
      {{"role", "user"}, {"content", "keep dark theme"}},
      MakeToolCallMsg("c1", "read_file", R"({"path":"a.md"})"),
      MakeToolResultMsg("c1", "file content"),
      {{"role", "user"}, {"content", "[async_event] job done"}},
      {{"role", "assistant"}, {"content", "done"}},
  };
  ContextCompactionConfig cfg;
  cfg.key_constraints = {"No white background"};

  const std::string with_ref = BuildStructuredCompactionSummaryWithConfig(
      compacted, cfg, "archive://sess-1/part-1", /*omitted_start_index=*/1,
      /*omitted_end_index=*/6);
  EXPECT_NE(with_ref.find(
                "Omitted Range: [1..6) (user=1, events=1, asst=2, calls=1, "
                "results=1); retrieve via Archive Ref."),
            std::string::npos);
  EXPECT_NE(with_ref.find("Archive Ref: archive://sess-1/part-1"),
            std::string::npos);

  const std::string without_ref =
      BuildStructuredCompactionSummaryWithConfig(compacted, cfg, "", 0, 5);
  EXPECT_NE(without_ref.find("omitted from active context."),
            std::string::npos);
}

TEST(ContextCompactorTest,
     EmptyPriorHistoryDigestDoesNotLeakFramingIntoSubsequentCompactions) {
  // Round 1 archives a human message preserved verbatim plus an assistant turn
  // with empty text content (e.g. reasoning-only), yielding an empty History Digest.
  std::vector<json> history = {
      {{"role", "user"}, {"content", "核心约束：保持暗黑风格，不要白色背景"}},
      {{"role", "assistant"},
       {"content", ""},
       {"reasoning_content", "internal reasoning only"}},
      {{"role", "user"}, {"content", "第二轮指令"}},
      {{"role", "assistant"}, {"content", "第二轮回复"}},
  };
  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 2000;
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 1;

  auto r1 = CompactContext(history, cfg, nullptr, nullptr,
                           /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(r1.ok()) << r1.status();
  ASSERT_TRUE(r1->compacted);

  auto extended = r1->messages;
  extended.push_back({{"role", "user"}, {"content", "第三轮指令"}});
  extended.push_back({{"role", "assistant"}, {"content", "第三轮回复"}});
  auto r2 = CompactContext(extended, cfg, nullptr, nullptr,
                           /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(r2.ok()) << r2.status();
  ASSERT_TRUE(r2->compacted);

  const std::string sum2 = r2->messages[0]["content"].get<std::string>();
  EXPECT_NE(sum2.find("核心约束：保持暗黑风格，不要白色背景"),
            std::string::npos);
  EXPECT_NE(sum2.find("第二轮指令"), std::string::npos);
  EXPECT_EQ(sum2.find("- PriorSummary:"), std::string::npos);
  EXPECT_TRUE(ValidateForkableHistory(r2->messages).ok());
}

TEST(ContextCompactorTest,
     McpEnvelopeUnwrapperSkipsLeadingWhitespaceOnlyContentItems) {
  const json mcp_with_blank_first = {
      {"content",
       json::array({{{"type", "text"}, {"text", "   \n\t  "}},
                    {{"type", "text"},
                     {"text", "Rendered 12 frames cleanly\n" +
                                  std::string(1200, 'x')}}})},
      {"isError", false},
  };
  const json error_with_blank_err = {
      {"error", "  \n "},
      {"stderr", "disk quota exceeded on worker-3\n" + std::string(1200, 'e')},
  };

  std::vector<json> history = {
      {{"role", "user"}, {"content", "run mcp tools"}},
      MakeToolCallMsg("m1", "mcp_render", R"({"path":"shots/s1.json"})"),
      MakeToolResultMsg("m1", mcp_with_blank_first.dump()),
      MakeToolCallMsg("m2", "mcp_upload", R"({"uri":"s3://bucket/out.mp4"})"),
      MakeToolResultMsg("m2", error_with_blank_err.dump()),
      MakeToolCallMsg("m3", "mcp_status", R"({"id":"latest"})"),
      MakeToolResultMsg("m3", "ok"),
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 1000;  // soft threshold = 600; history ~680 tokens
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 4;
  cfg.protect_recent_tool_batches = 1;
  cfg.protect_recent_tool_tokens = 50;
  cfg.min_tool_prune_tokens = 200;
  cfg.min_maskable_tool_chars = 512;

  auto res = CompactContext(history, cfg);
  ASSERT_TRUE(res.ok()) << res.status();
  ASSERT_TRUE(res->compacted);

  auto find_tool = [&](const std::string& id) -> std::string {
    for (const auto& m : res->messages) {
      if (m.value("role", "") == "tool" &&
          m.value("tool_call_id", "") == id) {
        return m.at("content").get<std::string>();
      }
    }
    return {};
  };
  EXPECT_NE(find_tool("m1").find("Rendered 12 frames cleanly"),
            std::string::npos);
  EXPECT_NE(find_tool("m2").find("disk quota exceeded on worker-3"),
            std::string::npos);
  EXPECT_NE(find_tool("m2").find("status=error"), std::string::npos);
}

TEST(ContextCompactorTest,
     TwoStageOnDemandRestoreKeepsArchivedRawWhilePreservingRecentMasks) {
  const json system_msg = {{"role", "system"}, {"content", "Static sys."}};
  const std::string raw_old_read_1 =
      "old read v1\n" + std::string(1400, 'r');
  const std::string raw_old_exec =
      "old exec output\n" + std::string(1400, 'x');
  const std::string raw_recent_stale =
      "recent stale output\n" + std::string(1400, 's');
  const std::string raw_recent_latest =
      "recent latest output\n" + std::string(1400, 'l');

  std::vector<json> history = {
      system_msg,
      // Turn 1 (archived): has both a superseded read and a stale exec result.
      {{"role", "user"}, {"content", std::string(1200, 'u')}},
      MakeToolCallMsg("old_r1", "read_file", R"({"path":"spec.md"})"),
      MakeToolResultMsg("old_r1", raw_old_read_1),
      MakeToolCallMsg("old_exec", "run_sandbox", R"({"step":1})"),
      MakeToolResultMsg("old_exec", raw_old_exec),
      {{"role", "assistant"}, {"content", std::string(1200, 'a')}},
      // Turn 2 (kept recent): has a stale tool output outside the 1-batch
      // protection window plus a newer protected read of spec.md.
      {{"role", "user"}, {"content", std::string(1200, 'q')}},
      MakeToolCallMsg("rec_stale", "run_sandbox", R"({"step":2})"),
      MakeToolResultMsg("rec_stale", raw_recent_stale),
      MakeToolCallMsg("rec_r2", "read_file", R"({"path":"spec.md"})"),
      MakeToolResultMsg("rec_r2", raw_recent_latest),
      {{"role", "assistant"}, {"content", "final recent reply"}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 1200;  // soft threshold = 720
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 1;
  cfg.protect_recent_tool_batches = 1;  // protects only rec_r2
  cfg.protect_recent_tool_tokens = 50;
  cfg.min_tool_prune_tokens = 200;
  cfg.min_maskable_tool_chars = 512;

  std::vector<json> archived_cb_capture;
  auto res = CompactContext(
      history, cfg, [&](const std::vector<json>& archived) {
        archived_cb_capture = archived;
        return std::string("archive://on-demand-restore");
      });
  ASSERT_TRUE(res.ok()) << res.status();
  ASSERT_TRUE(res->compacted);
  // old_r1 (superseded), old_exec (masked), rec_stale (masked) => 3 masked.
  EXPECT_EQ(res->masked_tool_messages, 3u);
  EXPECT_EQ(res->archived_messages, archived_cb_capture);

  auto find_content = [](const std::vector<json>& msgs,
                         const std::string& call_id) -> std::string {
    for (const auto& m : msgs) {
      if (m.value("role", "") == "tool" &&
          m.value("tool_call_id", "") == call_id) {
        return m.at("content").get<std::string>();
      }
    }
    return {};
  };

  // Archived messages (both callback and result) hold 100% raw unmasked text.
  EXPECT_EQ(find_content(archived_cb_capture, "old_r1"), raw_old_read_1);
  EXPECT_EQ(find_content(archived_cb_capture, "old_exec"), raw_old_exec);
  EXPECT_EQ(find_content(res->archived_messages, "old_r1"), raw_old_read_1);
  EXPECT_EQ(find_content(res->archived_messages, "old_exec"), raw_old_exec);

  // Recent turn's stale tool output stays masked, while protected latest stays raw.
  const std::string rec_stale_out = find_content(res->messages, "rec_stale");
  EXPECT_EQ(rec_stale_out.rfind("[Tool Output Masked", 0), 0u);
  EXPECT_EQ(find_content(res->messages, "rec_r2"), raw_recent_latest);
  EXPECT_TRUE(ValidateForkableHistory(StripLeadingSystem(res->messages)).ok());
}

TEST(ContextCompactorTest,
     GenericSuffixAndPriorityToolArgPointerExtractionIsDomainAgnostic) {
  std::vector<json> history = {
      {{"role", "user"}, {"content", "invoke generic domain tools"}},
      // Core key (file_path) must not duplicate when suffix pass checks *_path,
      // and arbitrary domain *_id / *_path keys are extracted deterministically.
      MakeToolCallMsg(
          "g1", "custom_tool",
          R"({"file_path":"src/main.cc","order_id":"ord_42","workspace_path":"/ws/a","query":"ignored_4th"})"),
      MakeToolResultMsg("g1", "ok g1\n" + std::string(1000, 'a')),
      // Pure generic suffix keys (*_dir, *_uri, *_url) without core keys.
      MakeToolCallMsg(
          "g2", "fetch_tool",
          R"({"cache_dir":"/tmp/c","artifact_uri":"s3://b/k","callback_url":"https://cb.local","name":"secondary"})"),
      MakeToolResultMsg("g2", "ok g2\n" + std::string(1000, 'b')),
      // Fallback to secondary generic keys when no core/suffix keys exist.
      MakeToolCallMsg(
          "g3", "search_tool",
          R"({"query":"context_compactor","target":"openai","extra":"x"})"),
      MakeToolResultMsg("g3", "ok g3\n" + std::string(1000, 'c')),
      // Protected recent batch.
      MakeToolCallMsg("g4", "status_tool", R"({"id":"latest"})"),
      MakeToolResultMsg("g4", "ok"),
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 1000;
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 4;
  cfg.protect_recent_tool_batches = 1;
  cfg.protect_recent_tool_tokens = 50;
  cfg.min_tool_prune_tokens = 200;
  cfg.min_maskable_tool_chars = 512;

  auto res = CompactContext(history, cfg);
  ASSERT_TRUE(res.ok()) << res.status();
  ASSERT_TRUE(res->compacted);
  EXPECT_EQ(res->masked_tool_messages, 3u);

  auto find_tool = [&](const std::string& id) -> std::string {
    for (const auto& m : res->messages) {
      if (m.value("role", "") == "tool" &&
          m.value("tool_call_id", "") == id) {
        return m.at("content").get<std::string>();
      }
    }
    return {};
  };

  const std::string m1 = find_tool("g1");
  EXPECT_NE(m1.find("ref=file_path=src/main.cc,order_id=ord_42,"
                    "workspace_path=/ws/a"),
            std::string::npos);
  // file_path appears once (not duplicated by *_path suffix scan).
  const std::size_t first_fp = m1.find("file_path=");
  ASSERT_NE(first_fp, std::string::npos);
  EXPECT_EQ(m1.find("file_path=", first_fp + 1), std::string::npos);

  const std::string m2 = find_tool("g2");
  EXPECT_NE(m2.find("ref=artifact_uri=s3://b/k,cache_dir=/tmp/c,"
                    "callback_url=https://cb.local"),
            std::string::npos);

  const std::string m3 = find_tool("g3");
  EXPECT_NE(m3.find("ref=target=openai,query=context_compactor"),
            std::string::npos);
}

TEST(ContextCompactorTest,
     ToolImageAttachmentMessageIsIsolatedAsSyntheticTurn) {
  std::vector<json> history = {
      {{"role", "user"}, {"content", "Inspect both frames carefully"}},
      MakeToolCallMsg("c1", "read", R"({"path":"a.png"})"),
      MakeToolResultMsg("c1", R"({"ok":true})"),
      {{"role", "user"},
       {"content",
        json::array({{{"type", "text"},
                      {"text", "[Tool image attachment: a.png]"}},
                     {{"type", "image_ref"}, {"key", "assets/a.png"}}})}},
      {{"role", "assistant"}, {"content", "Saw frame a."}},
      MakeToolCallMsg("c2", "read", R"({"path":"b.png"})"),
      MakeToolResultMsg("c2", R"({"ok":true})"),
      {{"role", "user"},
       {"content",
        json::array({{{"type", "text"}, {"text", "[Tool image attachment]"}},
                     {{"type", "image_ref"}, {"key", "assets/b.png"}}})}},
      {{"role", "assistant"}, {"content", "Saw frame b."}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 2000;
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 1;
  cfg.enable_observation_masking = false;

  // Only 1 human turn exists; the 2 tool image attachment messages must be
  // isolated as synthetic turns so Stage 2 does not evict the sole human turn.
  auto res = CompactContext(history, cfg, nullptr, nullptr,
                            /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(res.ok()) << res.status();
  EXPECT_FALSE(res->compacted);
  EXPECT_EQ(res->isolated_synthetic_turns, 2u);
  EXPECT_TRUE(ValidateForkableHistory(res->messages).ok());
}

TEST(ContextCompactorTest,
     ObservationMaskingDegradesOldToolImagesAndProtectsRecentBatches) {
  auto make_tool_img = [](const std::string& label, const std::string& key) {
    return json{{"role", "user"},
                {"content",
                 json::array({{{"type", "text"},
                               {"text", "[Tool image attachment: " + label + "]"}},
                              {{"type", "image_ref"}, {"key", key}}})}};
  };

  std::vector<json> history = {
      {{"role", "user"}, {"content", "Inspect all three rendered frames"}},
      MakeToolCallMsg("c0", "read", R"({"path":"b0.png"})"),
      MakeToolResultMsg("c0", R"({"ok":true})"),
      make_tool_img("b0.png", "assets/b0.png"),
      {{"role", "assistant"}, {"content", "Checked b0."}},
      MakeToolCallMsg("c1", "read", R"({"path":"b1.png"})"),
      MakeToolResultMsg("c1", R"({"ok":true})"),
      make_tool_img("b1.png", "assets/b1.png"),
      {{"role", "assistant"}, {"content", "Checked b1."}},
      MakeToolCallMsg("c2", "read", R"({"path":"b2.png"})"),
      MakeToolResultMsg("c2", R"({"ok":true})"),
      make_tool_img("b2.png", "assets/b2.png"),
      {{"role", "assistant"}, {"content", "Checked b2."}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 2000;
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 2;
  cfg.enable_observation_masking = true;
  cfg.protect_recent_tool_batches = 2;
  // Intentionally high text budgets to verify tool images follow
  // protect_recent_tool_batches rather than text-only budgets.
  cfg.protect_recent_tool_tokens = 32000;
  cfg.min_tool_prune_tokens = 16000;

  auto res = CompactContext(history, cfg, nullptr, nullptr,
                            /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(res.ok()) << res.status();
  ASSERT_TRUE(res->compacted);
  EXPECT_EQ(res->compacted_message_count, 0u);
  EXPECT_EQ(res->masked_tool_messages, 1u);
  EXPECT_GT(res->masked_tokens_saved, 0);
  EXPECT_EQ(res->isolated_synthetic_turns, 3u);
  EXPECT_TRUE(ValidateForkableHistory(res->messages).ok());

  ASSERT_TRUE(res->messages[3]["content"].is_string());
  EXPECT_EQ(res->messages[3]["content"].get<std::string>(),
            "[Tool image masked: assets/b0.png, call read() again if needed]");
  // Recent 2 batches retain original image_ref arrays verbatim.
  EXPECT_EQ(res->messages[7], history[7]);
  EXPECT_EQ(res->messages[11], history[11]);

  EXPECT_EQ(CollectImageRefKeys(res->messages),
            (std::vector<std::string>{"assets/b1.png", "assets/b2.png"}));

  // Idempotent on subsequent compaction pass.
  auto res2 = CompactContext(res->messages, cfg, nullptr, nullptr,
                             /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(res2.ok()) << res2.status();
  EXPECT_FALSE(res2->compacted);
}

TEST(ContextCompactorTest,
     ObservationMaskingPreservesRecentUserImagesAndArchivesOlderUserImages) {
  auto make_user_img = [](const std::string& prompt, const std::string& key) {
    return json{{"role", "user"},
                {"content",
                 json::array({{{"type", "text"}, {"text", prompt}},
                              {{"type", "image_ref"}, {"key", key}}})}};
  };

  std::vector<json> history = {
      make_user_img("Inspect shot 1", "user/u0.png"),
      {{"role", "assistant"}, {"content", "Shot 1 looks good."}},
      make_user_img("Inspect shot 2", "user/u1.png"),
      {{"role", "assistant"}, {"content", "Shot 2 looks bright."}},
      make_user_img("Inspect shot 3", "user/u2.png"),
      {{"role", "assistant"}, {"content", "Shot 3 looks sharp."}},
      {{"role", "user"}, {"content", "Now give me a text summary."}},
      {{"role", "assistant"}, {"content", "Here is the summary."}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 2000;
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 4;  // Stage 1 only
  cfg.enable_observation_masking = true;
  cfg.protect_recent_user_image_turns = 2;  // Protects Turn 2 & Turn 3.
  cfg.min_tool_prune_tokens = 16000;

  auto res = CompactContext(history, cfg, nullptr, nullptr,
                            /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(res.ok()) << res.status();
  ASSERT_TRUE(res->compacted);
  EXPECT_EQ(res->compacted_message_count, 0u);
  EXPECT_EQ(res->masked_tool_messages, 2u);
  EXPECT_EQ(res->isolated_synthetic_turns, 0u);
  EXPECT_TRUE(ValidateForkableHistory(res->messages).ok());

  ASSERT_TRUE(res->messages[0]["content"].is_string());
  EXPECT_EQ(res->messages[0]["content"].get<std::string>(),
            "Inspect shot 1\n[User image archived: user/u0.png, call read() "
            "if you need to re-inspect pixels]");
  ASSERT_TRUE(res->messages[2]["content"].is_string());
  EXPECT_EQ(res->messages[2]["content"].get<std::string>(),
            "Inspect shot 2\n[User image archived: user/u1.png, call read() "
            "if you need to re-inspect pixels]");
  // Turn 2 is within the recent 2 human turns and keeps its original image_ref.
  EXPECT_EQ(res->messages[4], history[4]);
  EXPECT_EQ(CollectImageRefKeys(res->messages),
            (std::vector<std::string>{"user/u2.png"}));

  // Verify after Turn 2 ages out (protect_recent_user_image_turns = 1), zero
  // image_ref/image_url blocks remain.
  cfg.protect_recent_user_image_turns = 1;
  auto res2 = CompactContext(res->messages, cfg, nullptr, nullptr,
                             /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(res2.ok()) << res2.status();
  ASSERT_TRUE(res2->compacted);
  EXPECT_TRUE(CollectImageRefKeys(res2->messages).empty());
  const std::vector<json> wire =
      SubstituteImageRefs(res2->messages, {{"user/u2.png", "https://x/u2"}},
                          nullptr);
  for (const auto& m : wire) {
    EXPECT_TRUE(m["content"].is_string());
  }
}

TEST(ContextCompactorTest,
     ObservationMaskingTwoFactorGuardDistinguishesToolAndUserImages) {
  std::vector<json> history = {
      {{"role", "user"}, {"content", "Start session"}},
      {{"role", "assistant"}, {"content", "Ready."}},
      // Even though text mimics the attachment prefix, it follows an assistant
      // message (not a tool message) and must NOT be masked as a tool image.
      {{"role", "user"},
       {"content",
        json::array({{{"type", "text"}, {"text", "[Tool image attachment]"}},
                     {{"type", "image_ref"}, {"key", "user/mimic.png"}}})}},
      MakeToolCallMsg("c0", "read", R"({"path":"t0.png"})"),
      MakeToolResultMsg("c0", R"({"ok":true})"),
      // Genuine synthetic tool attachment immediately following tool result.
      {{"role", "user"},
       {"content",
        json::array({{{"type", "text"},
                      {"text", "[Tool image attachment: t0.png]"}},
                     {{"type", "image_ref"}, {"key", "tool/t0.png"}}})}},
      MakeToolCallMsg("c1", "read", R"({"path":"x.txt"})"),
      MakeToolResultMsg("c1", R"({"ok":true})"),
      // Human turn 1: follows a tool message, but carries free-form human text.
      {{"role", "user"},
       {"content",
        json::array({{{"type", "text"}, {"text", "My own uploaded photo"}},
                     {{"type", "image_ref"}, {"key", "user/own.png"}}})}},
      {{"role", "assistant"}, {"content", "Got it."}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 2000;
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 4;
  cfg.enable_observation_masking = true;
  cfg.protect_recent_tool_batches = 0;       // Mask all tool images.
  cfg.protect_recent_user_image_turns = 2;   // Keep both human turns.

  auto res = CompactContext(history, cfg, nullptr, nullptr,
                            /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(res.ok()) << res.status();
  ASSERT_TRUE(res->compacted);
  EXPECT_EQ(res->masked_tool_messages, 1u);
  EXPECT_EQ(res->messages[2], history[2]);
  ASSERT_TRUE(res->messages[5]["content"].is_string());
  EXPECT_EQ(res->messages[5]["content"].get<std::string>(),
            "[Tool image masked: tool/t0.png, call read() again if needed]");
  EXPECT_EQ(res->messages[8], history[8]);
}

TEST(ContextCompactorTest,
     ObservationMaskingSanitizesDataUrlAndRestoresArraysOnStage2Archive) {
  std::vector<json> history = {
      {{"role", "user"},
       {"content",
        json::array({{{"type", "text"}, {"text", "Old user pic"}},
                     {{"type", "image_url"},
                      {"image_url",
                       {{"url", "data:image/png;base64,AAAASECRETBASE64"}}}}})}},
      MakeToolCallMsg("c0", "read", R"({"path":"multi.png"})"),
      MakeToolResultMsg("c0", R"({"ok":true})"),
      {{"role", "user"},
       {"content",
        json::array({{{"type", "text"},
                      {"text", "[Tool image attachment: first.png]"}},
                     {{"type", "image_ref"}, {"key", "assets/first.png"}},
                     {{"type", "text"},
                      {"text", "[Tool image attachment: second.png]"}},
                     {{"type", "image_url"},
                      {"image_url",
                       {{"url", "data:image/jpeg;base64,BBBBSECRETBASE64"}}}}})}},
      {{"role", "assistant"}, {"content", "Analyzed both."}},
      {{"role", "user"}, {"content", "Second human turn"}},
      {{"role", "assistant"}, {"content", "Reply 2"}},
      {{"role", "user"}, {"content", "Third human turn"}},
      {{"role", "assistant"}, {"content", "Reply 3"}},
  };

  // Stage 1 only: verify base64 is never leaked into placeholders.
  ContextCompactionConfig s1_cfg;
  s1_cfg.max_context_tokens = 2000;
  s1_cfg.soft_threshold_ratio = 0.6;
  s1_cfg.keep_recent_turns = 4;
  s1_cfg.protect_recent_tool_batches = 0;
  s1_cfg.protect_recent_user_image_turns = 2;

  auto s1 = CompactContext(history, s1_cfg, nullptr, nullptr,
                           /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(s1.ok()) << s1.status();
  ASSERT_TRUE(s1->compacted);
  EXPECT_EQ(s1->messages[0]["content"].get<std::string>(),
            "Old user pic\n[User image archived: image_url, call read() if "
            "you need to re-inspect pixels]");
  EXPECT_EQ(s1->messages[3]["content"].get<std::string>(),
            "[Tool image masked: assets/first.png, call read() again if "
            "needed]\n[Tool image masked: image_url, call read() again if "
            "needed]");
  EXPECT_EQ(s1->messages[0]["content"].get<std::string>().find("SECRETBASE64"),
            std::string::npos);
  EXPECT_EQ(s1->messages[3]["content"].get<std::string>().find("SECRETBASE64"),
            std::string::npos);

  // Stage 1 + Stage 2 archiving: archived_messages must restore original JSON
  // content arrays losslessly.
  ContextCompactionConfig s2_cfg = s1_cfg;
  s2_cfg.keep_recent_turns = 1;
  std::vector<json> archived_capture;
  auto s2 = CompactContext(
      history, s2_cfg,
      [&](const std::vector<json>& archived) {
        archived_capture = archived;
        return std::string("archive://img-test");
      },
      nullptr, /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(s2.ok()) << s2.status();
  ASSERT_TRUE(s2->compacted);
  ASSERT_GE(archived_capture.size(), 4u);
  EXPECT_EQ(archived_capture[0]["content"], history[0]["content"]);
  EXPECT_EQ(archived_capture[3]["content"], history[3]["content"]);
}

TEST(ContextCompactorTest,
     ObservationMaskingBelowSoftThresholdLeavesToolAndUserImagesUntouched) {
  std::vector<json> history = {
      {{"role", "user"},
       {"content",
        json::array({{{"type", "text"}, {"text", "Turn 1"}},
                     {{"type", "image_ref"}, {"key", "user/u0.png"}}})}},
      MakeToolCallMsg("c0", "read", R"({"path":"t0.png"})"),
      MakeToolResultMsg("c0", R"({"ok":true})"),
      {{"role", "user"},
       {"content",
        json::array({{{"type", "text"}, {"text", "[Tool image attachment]"}},
                     {{"type", "image_ref"}, {"key", "tool/t0.png"}}})}},
      {{"role", "assistant"}, {"content", "Done 1"}},
      {{"role", "user"}, {"content", "Turn 2"}},
      {{"role", "assistant"}, {"content", "Done 2"}},
      {{"role", "user"}, {"content", "Turn 3"}},
      {{"role", "assistant"}, {"content", "Done 3"}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 10000;
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 2;
  cfg.protect_recent_tool_batches = 0;
  cfg.protect_recent_user_image_turns = 1;

  auto res = CompactContext(history, cfg);
  ASSERT_TRUE(res.ok()) << res.status();
  EXPECT_FALSE(res->compacted);
  EXPECT_EQ(res->messages, history);
}

TEST(ContextCompactorTest,
     ObservationMaskingCustomSyntheticPrefixesAndMixedBatchFallback) {
  // Parallel batch with two distinct tools (read + bash) followed by a tool
  // image attachment: placeholder must fall back to generic "re-run tool if
  // needed" instead of misattributing to bash().
  const json mixed_batch_call = {
      {"role", "assistant"},
      {"content", ""},
      {"tool_calls",
       json::array(
           {{{"id", "c_read"},
             {"type", "function"},
             {"function",
              {{"name", "read"}, {"arguments", R"({"path":"a.png"})"}}}},
            {{"id", "c_bash"},
             {"type", "function"},
             {"function",
              {{"name", "bash"}, {"arguments", R"({"cmd":"ls"})"}}}}})}};

  std::vector<json> history = {
      {{"role", "user"},
       {"content",
        json::array({{{"type", "text"}, {"text", "Human turn 1"}},
                     {{"type", "image_ref"}, {"key", "user/keep.png"}}})}},
      mixed_batch_call,
      MakeToolResultMsg("c_read", R"({"ok":true})"),
      MakeToolResultMsg("c_bash", R"({"ok":true})"),
      {{"role", "user"},
       {"content",
        json::array({{{"type", "text"}, {"text", "[Tool image attachment]"}},
                     {{"type", "image_ref"}, {"key", "assets/mixed.png"}}})}},
      {{"role", "assistant"}, {"content", "Checked."}},
      {{"role", "user"}, {"content", "Human turn 2"}},
      {{"role", "assistant"}, {"content", "Done."}},
  };

  ContextCompactionConfig cfg;
  cfg.max_context_tokens = 2000;
  cfg.soft_threshold_ratio = 0.6;
  cfg.keep_recent_turns = 2;
  cfg.enable_observation_masking = true;
  cfg.protect_recent_tool_batches = 0;
  cfg.protect_recent_user_image_turns = 2;
  // Custom synthetic prefixes must NOT break framework-internal tool image
  // attachment/masked classification.
  cfg.synthetic_user_prefixes = {"[custom_event]"};

  auto res = CompactContext(history, cfg, nullptr, nullptr,
                            /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(res.ok()) << res.status();
  ASSERT_TRUE(res->compacted);
  EXPECT_EQ(res->isolated_synthetic_turns, 1u);
  EXPECT_EQ(res->messages[4]["content"].get<std::string>(),
            "[Tool image masked: assets/mixed.png, re-run tool if needed]");
  // Human turn 1's image must stay protected (2 human turns total, not 3).
  EXPECT_EQ(res->messages[0], history[0]);

  // Second pass with masked tool image already in place must still classify it
  // as synthetic and preserve human turn 1's image.
  auto res2 = CompactContext(res->messages, cfg, nullptr, nullptr,
                             /*observed_prompt_tokens=*/1500);
  ASSERT_TRUE(res2.ok()) << res2.status();
  EXPECT_FALSE(res2->compacted);
  EXPECT_EQ(res2->isolated_synthetic_turns, 1u);
  EXPECT_EQ(res2->messages[0], history[0]);
}

}  // namespace
}  // namespace agentflow::openai
