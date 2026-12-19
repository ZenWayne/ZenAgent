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

}  // namespace
}  // namespace agentflow::openai
