// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/inference/openai/stream_accumulator_test.cc
#include "agentflow/inference/openai/stream_accumulator.h"

#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace agentflow::openai {
namespace {

using json = nlohmann::json;

std::string TextFrame(const std::string& piece) {
  json f = {{"choices", json::array({{{"delta", {{"content", piece}}}}})}};
  return f.dump();
}

TEST(StreamAccumulatorTest, JoinsTextDeltasAndReportsEachOne) {
  StreamAccumulator a;
  EXPECT_EQ(a.Feed(TextFrame("He")), "He");
  EXPECT_EQ(a.Feed(TextFrame("llo")), "llo");

  EXPECT_EQ(json::parse(a.Canonical()),
            json::parse(
                R"({"role":"assistant","content":[{"type":"text","text":"Hello"}]})"));
}

TEST(StreamAccumulatorTest, KeepsTheModelTheProviderServed) {
  StreamAccumulator a;
  a.Feed(R"({"model":"deepseek-flash","choices":[{"delta":{"content":"Hi"}}]})");
  a.Feed(R"({"model":"deepseek-flash","choices":[],)"
         R"("usage":{"prompt_tokens":3,"completion_tokens":1}})");
  json got = json::parse(a.Canonical());
  EXPECT_EQ(got["model"], "deepseek-flash");
  EXPECT_EQ(got["usage"]["input_tokens"], 3);
}

TEST(StreamAccumulatorTest, RejoinsToolCallArgumentsSplitAcrossFrames) {
  // id and function.name appear ONLY in the first frame for an index; later
  // frames carry bare argument fragments.
  StreamAccumulator a;
  a.Feed(R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"call_1",)"
         R"("function":{"name":"search","arguments":"{\"q\":"}}]}}]})");
  a.Feed(R"({"choices":[{"delta":{"tool_calls":[{"index":0,)"
         R"("function":{"arguments":"\"zen\"}"}}]}}]})");

  json got = json::parse(a.Canonical());
  ASSERT_TRUE(got.contains("tool_calls"));
  ASSERT_EQ(got["tool_calls"].size(), 1u);
  EXPECT_EQ(got["tool_calls"][0]["id"], "call_1");
  EXPECT_EQ(got["tool_calls"][0]["function"]["name"], "search");
  // Arguments stay a STRING, as OpenAI sends and AgentNode expects.
  EXPECT_EQ(got["tool_calls"][0]["function"]["arguments"], R"({"q":"zen"})");
}

TEST(StreamAccumulatorTest, MergesParallelToolCallsByIndex) {
  StreamAccumulator a;
  a.Feed(R"({"choices":[{"delta":{"tool_calls":[)"
         R"({"index":0,"id":"c0","function":{"name":"a","arguments":"{}"}},)"
         R"({"index":1,"id":"c1","function":{"name":"b","arguments":"{"}}]}}]})");
  a.Feed(R"({"choices":[{"delta":{"tool_calls":[)"
         R"({"index":1,"function":{"arguments":"}"}}]}}]})");

  json got = json::parse(a.Canonical());
  ASSERT_EQ(got["tool_calls"].size(), 2u);
  EXPECT_EQ(got["tool_calls"][0]["id"], "c0");
  EXPECT_EQ(got["tool_calls"][1]["id"], "c1");
  EXPECT_EQ(got["tool_calls"][1]["function"]["arguments"], "{}");
}

TEST(StreamAccumulatorTest, HandlesTextAndToolCallsInOneStream) {
  StreamAccumulator a;
  EXPECT_EQ(a.Feed(TextFrame("thinking")), "thinking");
  a.Feed(R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"c",)"
         R"("function":{"name":"n","arguments":"{}"}}]}}]})");

  json got = json::parse(a.Canonical());
  EXPECT_EQ(got["content"][0]["text"], "thinking");
  EXPECT_EQ(got["tool_calls"][0]["id"], "c");
}

TEST(StreamAccumulatorTest, IgnoresRoleOnlyAndEmptyDeltaFrames) {
  StreamAccumulator a;
  EXPECT_EQ(a.Feed(R"({"choices":[{"delta":{"role":"assistant"}}]})"), "");
  EXPECT_EQ(a.Feed(R"({"choices":[{"delta":{}}]})"), "");
  EXPECT_EQ(a.Feed(R"({"choices":[{"delta":{"content":null}}]})"), "");
  EXPECT_EQ(json::parse(a.Canonical())["content"][0]["text"], "");
}

TEST(StreamAccumulatorTest, CarriesReasoningContentForThinkingModeRoundTrip) {
  // DeepSeek v4 thinking mode: delta.reasoning_content arrives alongside
  // content; the canonical assistant message must carry it back so the next
  // request can pass it to the API (dropping it makes DeepSeek reply
  // "The reasoning_content in the thinking mode must be passed back").
  StreamAccumulator a;
  a.Feed(R"({"choices":[{"delta":{"reasoning_content":"思考一下，"}}]})");
  a.Feed(R"({"choices":[{"delta":{"reasoning_content":"直接执行"}}]})");
  a.Feed(R"({"choices":[{"delta":{"content":"我来改。"}}]})");

  json got = json::parse(a.Canonical());
  ASSERT_TRUE(got.contains("reasoning_content"));
  EXPECT_EQ(got["reasoning_content"], "思考一下，直接执行");
  EXPECT_EQ(got["content"][0]["text"], "我来改。");
}

TEST(StreamAccumulatorTest, IgnoresMalformedFramesRatherThanThrowing) {
  // A provider emitting a stray keep-alive or truncated frame must not abort
  // a half-finished answer.
  StreamAccumulator a;
  EXPECT_EQ(a.Feed("not json"), "");
  EXPECT_EQ(a.Feed(R"({"no_choices":true})"), "");
  EXPECT_EQ(a.Feed(TextFrame("ok")), "ok");
  EXPECT_EQ(json::parse(a.Canonical())["content"][0]["text"], "ok");
}

TEST(StreamAccumulatorTest, SkipsNonObjectToolCallEntriesWithoutThrowing) {
  // A malformed frame can put a scalar or null inside tool_calls.
  // tc.value("index", 0) would throw type_error.306 on those.
  StreamAccumulator a;
  a.Feed(R"({"choices":[{"delta":{"tool_calls":[null,42,)"
         R"({"index":0,"id":"c1","function":{"name":"n","arguments":"{}"}}]}}]})");

  json got = json::parse(a.Canonical());
  ASSERT_TRUE(got.contains("tool_calls"));
  // The junk entries are skipped; the real call survives intact.
  ASSERT_EQ(got["tool_calls"].size(), 1u);
  EXPECT_EQ(got["tool_calls"][0]["id"], "c1");
  EXPECT_EQ(got["tool_calls"][0]["function"]["name"], "n");
}

TEST(StreamAccumulatorTest, SkipsToolCallEntriesWithAWrongTypedIndex) {
  // A well-formed object can still carry a bad "index" — value() throws
  // type_error.302 on that, a different trigger from a non-object element
  // (is_object() alone would not catch this).
  //
  // A PRESENT but wrong-typed index must be DROPPED entirely, not defaulted
  // to 0: falling back to 0 would collide the junk entry with the genuine
  // index-0 entry that follows it in the same frame, overwriting its id and
  // name and concatenating its arguments into invalid JSON ("{}{}"). A
  // malformed frame must never corrupt a valid tool call.
  StreamAccumulator a;
  a.Feed(R"({"choices":[{"delta":{"tool_calls":[)"
         R"({"index":null,"id":"junk","function":{"name":"n","arguments":"{}"}},)"
         R"({"index":0,"id":"c1","function":{"name":"real","arguments":"{}"}}]}}]})");

  json got = json::parse(a.Canonical());
  ASSERT_TRUE(got.contains("tool_calls"));
  // Exactly one tool call — the null-index junk entry is dropped, not
  // merged into index 0.
  ASSERT_EQ(got["tool_calls"].size(), 1u);
  EXPECT_EQ(got["tool_calls"][0]["id"], "c1");
  EXPECT_EQ(got["tool_calls"][0]["function"]["name"], "real");
  // The real entry's arguments are untouched by the dropped junk entry —
  // exactly "{}", never "{}{}". This is the assertion that proves the
  // corruption is impossible: it would fail under the old fall-back-to-0
  // behavior, which concatenated the junk entry's arguments in first.
  EXPECT_EQ(got["tool_calls"][0]["function"]["arguments"], "{}");
}

// --- finish_reason ---------------------------------------------------------
//
// finish_reason lives on the CHOICE, not inside `delta`, and the frame that
// carries it normally has an empty delta. Carrying it into the canonical
// message is what lets the caller tell "the model had nothing to say" apart
// from "the model was cut off at the token limit" -- two very different
// things that otherwise both surface as an empty assistant turn.

TEST(StreamAccumulatorTest, CarriesFinishReasonFromTheChoice) {
  StreamAccumulator a;
  a.Feed(R"({"choices":[{"delta":{"content":"hi"},"finish_reason":null}]})");
  a.Feed(R"({"choices":[{"delta":{},"finish_reason":"stop"}]})");

  json got = json::parse(a.Canonical());
  EXPECT_EQ(got["finish_reason"], "stop");
}

TEST(StreamAccumulatorTest, FinishReasonLengthSurvivesAnEmptyContentTurn) {
  // The real DeepSeek thinking-mode shape: the whole token budget went to
  // reasoning, no content was ever emitted, and generation stopped at the
  // limit. Without finish_reason this is indistinguishable from a model that
  // simply had nothing to say.
  StreamAccumulator a;
  a.Feed(R"({"choices":[{"delta":{"reasoning_content":"We need answer"},)"
         R"("finish_reason":null}]})");
  a.Feed(R"({"choices":[{"delta":{},"finish_reason":"length"}]})");

  json got = json::parse(a.Canonical());
  EXPECT_EQ(got["finish_reason"], "length");
  EXPECT_EQ(got["content"][0]["text"], "");
  EXPECT_EQ(got["reasoning_content"], "We need answer");
}

TEST(StreamAccumulatorTest, NullFinishReasonIsNotRecorded) {
  // Every non-final chunk carries "finish_reason": null; that must not be
  // mistaken for a value, and must not overwrite a real one.
  StreamAccumulator a;
  a.Feed(R"({"choices":[{"delta":{"content":"a"},"finish_reason":null}]})");
  json got = json::parse(a.Canonical());
  EXPECT_FALSE(got.contains("finish_reason"));
}

TEST(StreamAccumulatorTest, FinishReasonIsReadEvenWithNoDeltaAtAll) {
  // A provider may send the terminal chunk with no `delta` key whatsoever.
  // The delta guard must not swallow finish_reason on the way past.
  StreamAccumulator a;
  a.Feed(R"({"choices":[{"delta":{"content":"x"}}]})");
  a.Feed(R"({"choices":[{"finish_reason":"stop"}]})");

  json got = json::parse(a.Canonical());
  EXPECT_EQ(got["finish_reason"], "stop");
  EXPECT_EQ(got["content"][0]["text"], "x");
}

TEST(StreamAccumulatorTest, CapturesUsageFromFinalChunk) {
  StreamAccumulator acc;
  acc.Feed(R"({"choices":[{"delta":{"content":"hi"},"finish_reason":null}]})");
  acc.Feed(R"({"choices":[{"delta":{},"finish_reason":"stop"}]})");
  // With stream_options.include_usage the last frame has an EMPTY choices
  // array and carries only usage.
  acc.Feed(
      R"({"choices":[],"usage":{"prompt_tokens":1200,"completion_tokens":300,"total_tokens":1500}})");
  json out = json::parse(acc.Canonical());
  EXPECT_EQ(out["usage"]["input_tokens"], 1200);
  EXPECT_EQ(out["usage"]["output_tokens"], 300);
  EXPECT_EQ(out["content"][0]["text"], "hi");
  EXPECT_EQ(out["finish_reason"], "stop");
}

TEST(StreamAccumulatorTest, GoogleThinkingIsIncludedInOutputTotal) {
  StreamAccumulator acc(UsageProvider::kGoogle);
  // Vertex puts usage on its final content chunk, not an empty choices frame.
  acc.Feed(R"({"choices":[{"delta":{"content":"391"},"finish_reason":"stop"}],"usage":{"prompt_tokens":26,"completion_tokens":3,"completion_tokens_details":{"reasoning_tokens":84},"total_tokens":113}})");
  const auto out = json::parse(acc.Canonical());
  EXPECT_EQ(out["usage"]["input_tokens"], 26);
  EXPECT_EQ(out["usage"]["output_tokens"], 87);
  EXPECT_EQ(out["content"][0]["text"], "391");
}

TEST(StreamAccumulatorTest, DeepSeekReasoningIsNotCountedTwice) {
  StreamAccumulator acc(UsageProvider::kDeepSeek);
  acc.Feed(R"({"choices":[],"usage":{"prompt_tokens":40,"completion_tokens":11,"completion_tokens_details":{"reasoning_tokens":9},"total_tokens":51}})");
  EXPECT_EQ(json::parse(acc.Canonical())["usage"]["output_tokens"], 11);
}

TEST(StreamAccumulatorTest, GoogleAddsThinkingWithoutInputOrTotal) {
  StreamAccumulator acc(UsageProvider::kGoogle);
  acc.Feed(R"({"choices":[],"usage":{"completion_tokens":3,"completion_tokens_details":{"reasoning_tokens":84}}})");
  EXPECT_EQ(json::parse(acc.Canonical())["usage"]["output_tokens"], 87);
}

TEST(StreamAccumulatorTest, GoogleInvalidThinkingPreservesCompletion) {
  for (const auto& thinking : {"-1", "9223372036854775808", "9223372036854775807", "null", "\"84\"", "84.5"}) {
    StreamAccumulator acc(UsageProvider::kGoogle);
    acc.Feed(std::string(R"({"choices":[],"usage":{"completion_tokens":3,"completion_tokens_details":{"reasoning_tokens":)") + thinking + "}}}");
    EXPECT_EQ(json::parse(acc.Canonical())["usage"]["output_tokens"], 3);
  }
}

TEST(StreamAccumulatorTest, InvalidOrInconsistentTotalPreservesCompletion) {
  for (const auto& total : {"-1", "9223372036854775808", "null", "\"20\"", "20.5", "10", "28"}) {
    StreamAccumulator acc;
    acc.Feed(std::string(R"({"choices":[],"usage":{"prompt_tokens":26,"completion_tokens":3,"total_tokens":)") + total + "}}");
    EXPECT_EQ(json::parse(acc.Canonical())["usage"]["output_tokens"], 3);
  }
}

TEST(StreamAccumulatorTest, NoUsageKeyWhenProviderSendsNone) {
  StreamAccumulator acc;
  acc.Feed(R"({"choices":[{"delta":{"content":"x"},"finish_reason":"stop"}]})");
  EXPECT_FALSE(json::parse(acc.Canonical()).contains("usage"));
}

TEST(StreamAccumulatorTest, InvalidTokenCountsDoNotOverwriteValidUsage) {
  StreamAccumulator accumulator;
  accumulator.Feed(R"({"choices":[],"usage":{"prompt_tokens":20,"completion_tokens":3}})");
  for (const auto& invalid : {"-5", "9223372036854775808"}) {
    accumulator.Feed(std::string(R"({"choices":[],"usage":{"prompt_tokens":)") +
        invalid + R"(,"completion_tokens":-1}})");
    const auto canonical = json::parse(accumulator.Canonical());
    ASSERT_TRUE(canonical.contains("usage"));
    EXPECT_EQ(canonical["usage"]["input_tokens"], 20);
    EXPECT_EQ(canonical["usage"]["output_tokens"], 3);
  }
}

TEST(StreamAccumulatorTest, MalformedUsageIsIgnoredNotACrash) {
  // usage: null (some providers on non-final chunks) and wrong-typed counts.
  StreamAccumulator acc;
  acc.Feed(R"({"choices":[{"delta":{"content":"x"}}],"usage":null})");
  acc.Feed(
      R"({"choices":[],"usage":{"prompt_tokens":"12","completion_tokens":null}})");
  json out = json::parse(acc.Canonical());
  EXPECT_FALSE(out.contains("usage"));
  EXPECT_EQ(out["content"][0]["text"], "x");
}

TEST(StreamAccumulatorTest, ParsesOpenAiAndGeminiCachedTokens) {
  for (UsageProvider provider :
       {UsageProvider::kOpenAi, UsageProvider::kGoogle}) {
    StreamAccumulator acc(provider);
    acc.Feed(
        R"({"choices":[],"usage":{"prompt_tokens":1200,"completion_tokens":80,)"
        R"("prompt_tokens_details":{"cached_tokens":960}}})");
    EXPECT_EQ(acc.input_tokens(), 1200);
    EXPECT_EQ(acc.output_tokens(), 80);
    EXPECT_EQ(acc.cached_input_tokens(), 960);
    EXPECT_EQ(acc.usage().cached_input_tokens, 960);

    const json out = json::parse(acc.Canonical());
    ASSERT_TRUE(out.contains("usage"));
    EXPECT_EQ(out["usage"]["input_tokens"], 1200);
    EXPECT_EQ(out["usage"]["output_tokens"], 80);
    EXPECT_EQ(out["usage"]["cached_input_tokens"], 960);
  }
}

TEST(StreamAccumulatorTest, ParsesDeepSeekPromptCacheHitTokens) {
  StreamAccumulator acc(UsageProvider::kDeepSeek);
  acc.Feed(
      R"({"choices":[],"usage":{"prompt_tokens":1000,"completion_tokens":50,)"
      R"("prompt_cache_hit_tokens":768,"prompt_cache_miss_tokens":232}})");
  EXPECT_EQ(acc.cached_input_tokens(), 768);
  const json out = json::parse(acc.Canonical());
  EXPECT_EQ(out["usage"]["cached_input_tokens"], 768);
}

TEST(StreamAccumulatorTest, DualCachedTokenFieldsPreferProviderNativeWithoutDoubleCounting) {
  {
    StreamAccumulator openai_acc(UsageProvider::kOpenAi);
    openai_acc.Feed(
        R"({"choices":[],"usage":{"prompt_tokens":500,"completion_tokens":20,)"
        R"("prompt_tokens_details":{"cached_tokens":400},)"
        R"("prompt_cache_hit_tokens":350}})");
    EXPECT_EQ(openai_acc.cached_input_tokens(), 400);
  }
  {
    StreamAccumulator deepseek_acc(UsageProvider::kDeepSeek);
    deepseek_acc.Feed(
        R"({"choices":[],"usage":{"prompt_tokens":500,"completion_tokens":20,)"
        R"("prompt_tokens_details":{"cached_tokens":400},)"
        R"("prompt_cache_hit_tokens":350}})");
    EXPECT_EQ(deepseek_acc.cached_input_tokens(), 350);
  }
  {
    // Generic OpenAI gateway fronting DeepSeek still parses prompt_cache_hit_tokens.
    StreamAccumulator fallback_acc(UsageProvider::kOpenAi);
    fallback_acc.Feed(
        R"({"choices":[],"usage":{"prompt_tokens":500,"completion_tokens":20,)"
        R"("prompt_cache_hit_tokens":350}})");
    EXPECT_EQ(fallback_acc.cached_input_tokens(), 350);
  }
}

TEST(StreamAccumulatorTest, InvalidCachedTokensIgnoredAndZeroOmittedFromCanonical) {
  StreamAccumulator acc;
  acc.Feed(
      R"({"choices":[],"usage":{"prompt_tokens":100,"completion_tokens":10,)"
      R"("prompt_tokens_details":{"cached_tokens":0}}})");
  EXPECT_EQ(acc.cached_input_tokens(), 0);
  const json out_zero = json::parse(acc.Canonical());
  EXPECT_FALSE(out_zero["usage"].contains("cached_input_tokens"));

  acc.Feed(
      R"({"choices":[],"usage":{"prompt_tokens":100,"completion_tokens":10,)"
      R"("prompt_tokens_details":{"cached_tokens":64}}})");
  EXPECT_EQ(acc.cached_input_tokens(), 64);

  for (const auto& bad : {"-1", "9223372036854775808", "\"64\"", "null", "12.5"}) {
    acc.Feed(std::string(
                 R"({"choices":[],"usage":{"prompt_tokens_details":{"cached_tokens":)") +
             bad + "}}}");
    EXPECT_EQ(acc.cached_input_tokens(), 64);
  }
}

}  // namespace
}  // namespace agentflow::openai
