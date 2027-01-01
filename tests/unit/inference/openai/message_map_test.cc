// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/inference/openai/message_map_test.cc
#include "agentflow/inference/openai/message_map.h"

#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace agentflow::openai {
namespace {

using json = nlohmann::json;

TEST(SystemMessageTest, BareContentArrayBecomesAStringContent) {
  // ChatConversationOptions.system_message_json is a BARE array, not an object.
  auto m = SystemMessage(R"([{"type":"text","text":"You are helpful."}])");
  ASSERT_TRUE(m.has_value());
  EXPECT_EQ(*m, json({{"role", "system"}, {"content", "You are helpful."}}));
}

TEST(SystemMessageTest, ConcatenatesMultipleTextItems) {
  auto m = SystemMessage(
      R"([{"type":"text","text":"a"},{"type":"text","text":"b"}])");
  ASSERT_TRUE(m.has_value());
  EXPECT_EQ((*m)["content"], "ab");
}

TEST(SystemMessageTest, EmptyOrUnparseableYieldsNothing) {
  EXPECT_FALSE(SystemMessage("").has_value());
  EXPECT_FALSE(SystemMessage("not json").has_value());
}

// FlattenContent (the shared helper behind SystemMessage and
// ToOpenAiMessages' user/assistant content) was never directly tested.
// json::value() throws type_error.306 on a non-object item and
// type_error.302 when a present "type" key has the wrong type — untrusted
// model/provider JSON must degrade to a skipped item, never an uncaught
// exception.
TEST(SystemMessageTest, SkipsNonObjectContentItemsWithoutThrowing) {
  auto m = SystemMessage(R"([42, null, "bare", [1,2],)"
                          R"({"type":"text","text":"ok"}])");
  ASSERT_TRUE(m.has_value());
  EXPECT_EQ((*m)["content"], "ok");
}

TEST(SystemMessageTest, SkipsWrongTypedTypeFieldWithoutThrowing) {
  auto m = SystemMessage(R"([{"type":42,"text":"nope"},)"
                          R"({"type":null,"text":"also nope"},)"
                          R"({"type":"text","text":"ok"}])");
  ASSERT_TRUE(m.has_value());
  EXPECT_EQ((*m)["content"], "ok");
}

TEST(SystemMessageTest, AllMalformedItemsYieldsNothing) {
  EXPECT_FALSE(SystemMessage(R"([42,{"type":7,"text":"nope"}])").has_value());
}

TEST(ToOpenAiMessagesTest, UserContentArrayFlattensToAString) {
  auto r = ToOpenAiMessages(
      R"({"role":"user","content":[{"type":"text","text":"hi"}]})");
  ASSERT_TRUE(r.ok());
  ASSERT_EQ(r->size(), 1u);
  EXPECT_EQ((*r)[0], json({{"role", "user"}, {"content", "hi"}}));
}

TEST(ToOpenAiMessagesTest, AssistantWithToolCallsIsPassedThrough) {
  auto r = ToOpenAiMessages(
      R"({"role":"assistant","content":[{"type":"text","text":"let me look"}],)"
      R"("tool_calls":[{"id":"call_1","function":{"name":"s","arguments":"{}"}}]})");
  ASSERT_TRUE(r.ok());
  ASSERT_EQ(r->size(), 1u);
  const json& m = (*r)[0];
  EXPECT_EQ(m["role"], "assistant");
  EXPECT_EQ(m["content"], "let me look");
  ASSERT_EQ(m["tool_calls"].size(), 1u);
  EXPECT_EQ(m["tool_calls"][0]["id"], "call_1");
  EXPECT_EQ(m["tool_calls"][0]["type"], "function");
  // arguments must stay a JSON-encoded STRING, not be parsed into an object —
  // OpenAI sends it that way and AgentNode expects that.
  ASSERT_TRUE(m["tool_calls"][0]["function"]["arguments"].is_string());
  EXPECT_EQ(m["tool_calls"][0]["function"]["arguments"], "{}");
}

TEST(ToOpenAiMessagesTest, AssistantReasoningContentIsPassedBack) {
  // DeepSeek v4 thinking mode: the previous assistant turn's
  // reasoning_content MUST be passed back on the follow-up request, else the
  // API rejects with "The reasoning_content in the thinking mode must be
  // passed back to the API". It must survive the canonical → OpenAI round-trip.
  auto r = ToOpenAiMessages(
      R"({"role":"assistant","content":[{"type":"text","text":"改"}],)"
      R"("reasoning_content":"先看项目","tool_calls":[{"id":"c1","function":{"name":"s","arguments":"{}"}}]})");
  ASSERT_TRUE(r.ok());
  ASSERT_EQ(r->size(), 1u);
  const json& m = (*r)[0];
  EXPECT_EQ(m["role"], "assistant");
  EXPECT_EQ(m["reasoning_content"], "先看项目");
}

TEST(ToOpenAiMessagesTest, OneToolMessageExpandsToOnePerResult) {
  // THE reason ChatConversationOptions carries tool-call ids (design spec §3.2):
  // OpenAI needs one message per result, each with its own tool_call_id.
  auto r = ToOpenAiMessages(
      R"({"role":"tool","content":[)"
      R"({"id":"call_1","name":"search","response":{"value":"A"}},)"
      R"({"id":"call_2","name":"lookup","response":{"value":"B"}}]})");
  ASSERT_TRUE(r.ok());
  ASSERT_EQ(r->size(), 2u);
  EXPECT_EQ((*r)[0], json({{"role", "tool"},
                           {"tool_call_id", "call_1"},
                           {"content", "A"}}));
  EXPECT_EQ((*r)[1], json({{"role", "tool"},
                           {"tool_call_id", "call_2"},
                           {"content", "B"}}));
}

TEST(ToOpenAiMessagesTest, ToolResultWithoutAnIdIsRejected) {
  // Better a clear error than a request OpenAI rejects with an opaque 400.
  auto r = ToOpenAiMessages(
      R"({"role":"tool","content":[{"name":"search","response":{"value":"A"}}]})");
  EXPECT_FALSE(r.ok());
}

TEST(ToOpenAiMessagesTest, SkipsNonObjectToolResultEntriesWithoutThrowing) {
  auto r = ToOpenAiMessages(
      R"({"role":"tool","content":[42,)"
      R"({"id":"call_1","name":"search","response":{"value":"A"}}]})");
  ASSERT_TRUE(r.ok());
  ASSERT_EQ(r->size(), 1u);
  EXPECT_EQ((*r)[0]["tool_call_id"], "call_1");
  EXPECT_EQ((*r)[0]["content"], "A");
}

TEST(BuildRequestBodyTest, CarriesModelStreamToolsAndMessages) {
  ChatConversationOptions opts;
  opts.tools_json =
      R"([{"type":"function","function":{"name":"s","description":"d",)"
      R"("parameters":{"type":"object"}}}])";
  opts.max_output_tokens = 256;

  std::vector<json> msgs = {{{"role", "user"}, {"content", "hi"}}};
  json body = json::parse(BuildRequestBody("deepseek-chat", opts, msgs,
                                            /*stream=*/true));

  EXPECT_EQ(body["model"], "deepseek-chat");
  EXPECT_EQ(body["stream"], true);
  EXPECT_EQ(body["max_tokens"], 256);
  EXPECT_EQ(body["messages"][0]["content"], "hi");
  // BuildToolsJson already emits the OpenAI shape — passed through verbatim.
  EXPECT_EQ(body["tools"][0]["function"]["name"], "s");
}

TEST(BuildRequestBodyTest, OmitsToolsWhenThereAreNone) {
  ChatConversationOptions opts;  // tools_json defaults to "[]"
  std::vector<json> msgs = {{{"role", "user"}, {"content", "hi"}}};
  json body = json::parse(BuildRequestBody("m", opts, msgs, false));
  EXPECT_FALSE(body.contains("tools"));
  EXPECT_EQ(body["stream"], false);
}

TEST(BuildRequestBodyTest, AllowToolsFalseSuppressesConfiguredTools) {
  ChatConversationOptions opts;
  opts.tools_json =
      R"([{"type":"function","function":{"name":"lookup","description":"d",)"
      R"("parameters":{"type":"object"}}}])";
  std::vector<json> msgs = {{{"role", "user"}, {"content", "hi"}}};
  json suppressed = json::parse(
      BuildRequestBody("m", opts, msgs, /*stream=*/true,
                       /*strict_tools=*/false, /*allow_tools=*/false));
  EXPECT_FALSE(suppressed.contains("tools"));

  json allowed = json::parse(
      BuildRequestBody("m", opts, msgs, /*stream=*/true,
                       /*strict_tools=*/false, /*allow_tools=*/true));
  ASSERT_TRUE(allowed.contains("tools"));
  EXPECT_EQ(allowed["tools"][0]["function"]["name"], "lookup");
}

TEST(ResponseToCanonicalTest, PlainTextAnswer) {
  auto c = ResponseToCanonical(
      R"({"choices":[{"message":{"role":"assistant","content":"42"}}]})");
  ASSERT_TRUE(c.ok());
  EXPECT_EQ(json::parse(*c),
            json::parse(
                R"({"role":"assistant","content":[{"type":"text","text":"42"}]})"));
}

TEST(ResponseToCanonicalTest, KeepsTheModelTheProviderServed) {
  auto c = ResponseToCanonical(
      R"({"model":"deepseek-v4-flash",)"
      R"("choices":[{"message":{"role":"assistant","content":"42"}}]})");
  ASSERT_TRUE(c.ok());
  EXPECT_EQ(json::parse(*c)["model"], "deepseek-v4-flash");
}

TEST(ResponseToCanonicalTest, ToolCallsArePassedThroughVerbatim) {
  auto c = ResponseToCanonical(
      R"({"choices":[{"message":{"role":"assistant","content":null,)"
      R"("tool_calls":[{"id":"call_9","type":"function",)"
      R"("function":{"name":"s","arguments":"{\"q\":1}"}}]}}]})");
  ASSERT_TRUE(c.ok());
  json got = json::parse(*c);
  ASSERT_TRUE(got.contains("tool_calls"));
  EXPECT_EQ(got["tool_calls"][0]["id"], "call_9");
  EXPECT_EQ(got["tool_calls"][0]["function"]["name"], "s");
  // arguments must stay a JSON-encoded STRING, not be parsed into an object.
  ASSERT_TRUE(got["tool_calls"][0]["function"]["arguments"].is_string());
  EXPECT_EQ(got["tool_calls"][0]["function"]["arguments"], "{\"q\":1}");
}

TEST(ResponseToCanonicalTest, MalformedOrEmptyChoicesIsAnError) {
  EXPECT_FALSE(ResponseToCanonical("not json").ok());
  EXPECT_FALSE(ResponseToCanonical(R"({"choices":[]})").ok());
}

TEST(ResponseToCanonicalTest, NonObjectChoiceIsAnErrorNotACrash) {
  EXPECT_FALSE(ResponseToCanonical(R"({"choices":[42]})").ok());
  EXPECT_FALSE(ResponseToCanonical(R"({"choices":["x"]})").ok());
  EXPECT_FALSE(ResponseToCanonical(R"({"choices":[[1,2]]})").ok());
}

TEST(ResponseToCanonicalTest, ChoiceWithoutAMessageObjectIsAnError) {
  EXPECT_FALSE(ResponseToCanonical(R"({"choices":[{}]})").ok());
  EXPECT_FALSE(ResponseToCanonical(R"({"choices":[{"message":7}]})").ok());
}

TEST(BuildRequestBodyTest, StrictToolsUsesExplicitSettingForDeploymentAlias) {
  ChatConversationOptions opts;
  opts.tools_json =
      R"([{"type":"function","function":{"name":"update_dialogue","description":"d","parameters":{"type":"object","properties":{"project_id":{"type":"string"},"updates":{"type":"array","items":{"type":"object","properties":{"shot_id":{"type":"integer"}}}}},"required":["project_id","updates"]}}}])";

  const auto strict = json::parse(BuildRequestBody("prod-reasoner", opts, {}, true, true));
  EXPECT_EQ(strict.at("model"), "prod-reasoner");
  const auto& function = strict.at("tools").at(0).at("function");
  EXPECT_EQ(function.at("strict"), true);
  EXPECT_EQ(function.at("parameters").at("additionalProperties"), false);
  EXPECT_EQ(function.at("parameters").at("required"), json::array({"project_id", "updates"}));

  const auto plain = json::parse(BuildRequestBody("prod-reasoner", opts, {}, true, false));
  EXPECT_EQ(plain.at("tools"), json::parse(opts.tools_json));
}

TEST(BuildRequestBodyTest, EmptyObjectFallsBackNonStrict) {
  // batch_update_shots.updates[] is {"type":"object","additionalProperties":
  // true} — DeepSeek strict rejects ANY object with no properties
  // ("An object with no properties is not allowed"), even when nested. The
  // accepted strategy (verified against /beta): leave the WHOLE function
  // non-strict, schema verbatim.
  ChatConversationOptions opts;
  opts.tools_json =
      R"([{"type":"function","function":{"name":"batch_update_shots","description":"d","parameters":{"type":"object","properties":{"project_id":{"type":"string"},"updates":{"type":"array","items":{"type":"object","additionalProperties":true}}},"required":["project_id","updates"]}}}])";
  std::string body = BuildRequestBody("deepseek-v4-flash", opts, {}, true, true);
  // No strict:true anywhere; original schema passed through verbatim — the
  // empty items object keeps its original additionalProperties:true.
  EXPECT_EQ(body.find(R"("strict":true)"), std::string::npos);
  EXPECT_NE(body.find(R"("items":{"additionalProperties":true,"type":"object"})"),
            std::string::npos);
}

// --- RepairToolCallPairing ------------------------------------------------

// Builds an assistant message asking for the given tool_call ids.
json Asst(const std::vector<std::string>& ids) {
  json calls = json::array();
  for (const auto& id : ids) {
    calls.push_back({{"id", id},
                     {"type", "function"},
                     {"function", {{"name", "t"}, {"arguments", "{}"}}}});
  }
  return {{"role", "assistant"}, {"content", ""}, {"tool_calls", calls}};
}

json ToolMsg(const std::string& id) {
  return {{"role", "tool"}, {"tool_call_id", id}, {"content", "result"}};
}

// Collects, per assistant tool_calls message, the ids answered by the run of
// tool messages directly following it -- exactly what the provider checks.
std::vector<std::pair<std::vector<std::string>, std::vector<std::string>>>
Pairing(const std::vector<json>& msgs) {
  std::vector<std::pair<std::vector<std::string>, std::vector<std::string>>> out;
  for (size_t i = 0; i < msgs.size(); ++i) {
    if (msgs[i].value("role", "") != "assistant" ||
        !msgs[i].contains("tool_calls")) {
      continue;
    }
    std::vector<std::string> want, got;
    for (const auto& c : msgs[i]["tool_calls"]) want.push_back(c.value("id", ""));
    for (size_t j = i + 1; j < msgs.size(); ++j) {
      if (msgs[j].value("role", "") != "tool") break;
      got.push_back(msgs[j].value("tool_call_id", ""));
    }
    out.push_back({want, got});
  }
  return out;
}

TEST(RepairToolCallPairingTest, FillsAnUnansweredToolCall) {
  // The poisoned-session shape: the turn ended after the model asked for a
  // tool call but before the result came back, then a new user turn followed.
  std::vector<json> msgs = {
      {{"role", "user"}, {"content", "a"}},
      Asst({"c1"}),
      {{"role", "user"}, {"content", "b"}},
  };
  RepairToolCallPairing(&msgs);

  ASSERT_EQ(msgs.size(), 4u);
  EXPECT_EQ(msgs[2]["role"], "tool");
  EXPECT_EQ(msgs[2]["tool_call_id"], "c1");
  // The placeholder must say the call did NOT run — a blank/success-looking
  // result would have the model act on data it never received.
  EXPECT_NE(msgs[2]["content"].get<std::string>().find("not executed"),
            std::string::npos);
  // The following user turn is preserved, after the inserted result.
  EXPECT_EQ(msgs[3]["role"], "user");
  EXPECT_EQ(Pairing(msgs)[0].first, Pairing(msgs)[0].second);
}

TEST(RepairToolCallPairingTest, FillsOnlyTheMissingHalfOfAPartialAnswer) {
  // "insufficient tool messages" literally: some ids answered, some not.
  std::vector<json> msgs = {Asst({"c1", "c2", "c3"}), ToolMsg("c2")};
  RepairToolCallPairing(&msgs);

  auto p = Pairing(msgs);
  ASSERT_EQ(p.size(), 1u);
  EXPECT_EQ(p[0].second, (std::vector<std::string>{"c2", "c1", "c3"}));
  // The real result is untouched; only the two absent ones are synthesized.
  EXPECT_EQ(msgs[1]["content"], "result");
}

TEST(RepairToolCallPairingTest, LeavesAFullyAnsweredHistoryAloneAndIsIdempotent) {
  const std::vector<json> original = {
      {{"role", "user"}, {"content", "a"}},
      Asst({"c1", "c2"}),
      ToolMsg("c1"),
      ToolMsg("c2"),
      {{"role", "assistant"}, {"content", "done"}},
  };
  std::vector<json> msgs = original;
  RepairToolCallPairing(&msgs);
  EXPECT_EQ(msgs, original);
  // Running it again must not start stacking placeholders.
  RepairToolCallPairing(&msgs);
  EXPECT_EQ(msgs, original);
}

TEST(RepairToolCallPairingTest, RepairsEveryAssistantTurnNotJustTheFirst) {
  std::vector<json> msgs = {
      Asst({"c1"}),
      {{"role", "user"}, {"content", "b"}},
      Asst({"c2"}),
  };
  RepairToolCallPairing(&msgs);

  auto p = Pairing(msgs);
  ASSERT_EQ(p.size(), 2u);
  EXPECT_EQ(p[0].second, (std::vector<std::string>{"c1"}));
  EXPECT_EQ(p[1].second, (std::vector<std::string>{"c2"}));
}

TEST(RepairToolCallPairingTest, IgnoresAssistantMessagesWithoutToolCalls) {
  const std::vector<json> original = {
      {{"role", "assistant"}, {"content", "just text"}},
      {{"role", "user"}, {"content", "b"}},
  };
  std::vector<json> msgs = original;
  RepairToolCallPairing(&msgs);
  EXPECT_EQ(msgs, original);
}

TEST(ToOpenAiMessagesTest, FinishReasonIsNotSentBackToTheProvider) {
  // StreamAccumulator now records finish_reason on the canonical assistant
  // message, and that message is replayed as history on every later turn.
  // finish_reason is a RESPONSE field -- echoing it back on a request message
  // is not something the API defines. ToOpenAiMessages builds its outgoing
  // object field by field, and this pins that finish_reason is not among them.
  auto out = ToOpenAiMessages(
      R"({"role":"assistant","content":[{"type":"text","text":"hi"}],)"
      R"("finish_reason":"length","reasoning_content":"think"})");
  ASSERT_TRUE(out.ok());
  ASSERT_EQ(out->size(), 1u);
  EXPECT_FALSE((*out)[0].contains("finish_reason"));
  // reasoning_content, by contrast, MUST be echoed back (DeepSeek thinking
  // mode rejects a follow-up request that drops it).
  EXPECT_EQ((*out)[0]["reasoning_content"], "think");
  EXPECT_EQ((*out)[0]["content"], "hi");
}

TEST(BuildRequestBodyTest, StreamingRequestAsksForUsage) {
  // Billing needs per-call token usage; providers only send it on a stream
  // when stream_options.include_usage is set.
  ChatConversationOptions opts;
  std::vector<json> msgs = {{{"role", "user"}, {"content", "hi"}}};
  json body = json::parse(BuildRequestBody("m", opts, msgs, /*stream=*/true));
  EXPECT_EQ(body["stream_options"]["include_usage"], true);
}

TEST(BuildRequestBodyTest, NonStreamingRequestHasNoStreamOptions) {
  ChatConversationOptions opts;
  std::vector<json> msgs = {{{"role", "user"}, {"content", "hi"}}};
  json body = json::parse(BuildRequestBody("m", opts, msgs, /*stream=*/false));
  EXPECT_FALSE(body.contains("stream_options"));
}

TEST(ResponseToCanonicalTest, CarriesUsageWhenPresent) {
  auto r = ResponseToCanonical(
      R"({"choices":[{"message":{"content":"ok"}}],)"
      R"("usage":{"prompt_tokens":7,"completion_tokens":3,"total_tokens":10}})");
  ASSERT_TRUE(r.ok());
  json got = json::parse(*r);
  EXPECT_EQ(got["usage"]["input_tokens"], 7);
  EXPECT_EQ(got["usage"]["output_tokens"], 3);
}

TEST(ResponseToCanonicalTest, GoogleThinkingIsIncludedInOutputTotal) {
  // Recorded Vertex AI response: completion excludes 84 reasoning tokens.
  const auto r = ResponseToCanonical(
      R"({"choices":[{"message":{"content":"391"}}],"usage":{"prompt_tokens":26,"completion_tokens":3,"completion_tokens_details":{"reasoning_tokens":84},"total_tokens":113}})", UsageProvider::kGoogle);
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(json::parse(*r)["usage"]["output_tokens"], 87);
}

TEST(ResponseToCanonicalTest, DeepSeekReasoningIsNotCountedTwice) {
  const auto r = ResponseToCanonical(
      R"({"choices":[{"message":{"content":"OK"}}],"usage":{"prompt_tokens":40,"completion_tokens":11,"completion_tokens_details":{"reasoning_tokens":9},"total_tokens":51}})", UsageProvider::kDeepSeek);
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(json::parse(*r)["usage"]["output_tokens"], 11);
}

TEST(ResponseToCanonicalTest, GoogleAddsThinkingWithoutInputOrTotal) {
  const auto r = ResponseToCanonical(
      R"({"choices":[{"message":{"content":"391"}}],"usage":{"completion_tokens":3,"completion_tokens_details":{"reasoning_tokens":84}}})", UsageProvider::kGoogle);
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(json::parse(*r)["usage"]["output_tokens"], 87);
}

TEST(ResponseToCanonicalTest, GoogleInvalidThinkingPreservesCompletion) {
  for (const auto& thinking : {"-1", "9223372036854775808", "9223372036854775807", "null", "\"84\"", "84.5"}) {
    const auto r = ResponseToCanonical(
        std::string(R"({"choices":[{"message":{"content":"391"}}],"usage":{"completion_tokens":3,"completion_tokens_details":{"reasoning_tokens":)") + thinking + "}}}", UsageProvider::kGoogle);
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(json::parse(*r)["usage"]["output_tokens"], 3);
  }
}

TEST(ResponseToCanonicalTest, InvalidOrInconsistentTotalPreservesCompletion) {
  for (const auto& total : {"-1", "9223372036854775808", "null", "\"20\"", "20.5", "10", "28"}) {
    const auto r = ResponseToCanonical(
        std::string(R"({"choices":[{"message":{"content":"391"}}],"usage":{"prompt_tokens":26,"completion_tokens":3,"total_tokens":)") + total + "}}");
    ASSERT_TRUE(r.ok());
    EXPECT_EQ(json::parse(*r)["usage"]["output_tokens"], 3);
  }
}

TEST(ResponseToCanonicalTest, InvalidTokenCountDoesNotDiscardTheValidField) {
  for (const auto& input : {"-5", "9223372036854775808"}) {
    const auto response = ResponseToCanonical(
        std::string(R"({"choices":[{"message":{"content":"ok"}}],"usage":{"prompt_tokens":)") +
        input + R"(,"completion_tokens":3}})");
    ASSERT_TRUE(response.ok());
    const auto canonical = json::parse(*response);
    EXPECT_EQ(canonical["usage"]["input_tokens"], 0);
    EXPECT_EQ(canonical["usage"]["output_tokens"], 3);
    EXPECT_EQ(canonical["content"][0]["text"], "ok");
  }
}

TEST(ToOpenAiMessagesTest, UsageIsNotSentBackToTheProvider) {
  // usage rides on the canonical assistant message (for billing) and that
  // message is replayed as history; it is a RESPONSE field and must never be
  // echoed on a request.
  auto out = ToOpenAiMessages(
      R"({"role":"assistant","content":[{"type":"text","text":"hi"}],)"
      R"("usage":{"input_tokens":5,"output_tokens":2}})");
  ASSERT_TRUE(out.ok());
  ASSERT_EQ(out->size(), 1u);
  EXPECT_FALSE((*out)[0].contains("usage"));
}

TEST(ImageRefTest, UserImageRefsSurviveAsContentArray) {
  auto out = ToOpenAiMessages(R"({"role":"user","content":[
      {"type":"text","text":"看图"},{"type":"image_ref","key":"chat-tmp/u/s/a.png"}]})");
  ASSERT_TRUE(out.ok());
  ASSERT_EQ(out->size(), 1u);
  EXPECT_EQ((*out)[0]["content"], json::parse(R"([
      {"type":"text","text":"看图"},{"type":"image_ref","key":"chat-tmp/u/s/a.png"}])"));
}

TEST(ImageRefTest, TextOnlyUserStillFlattensToString) {
  auto out = ToOpenAiMessages(R"({"role":"user","content":[{"type":"text","text":"hi"}]})");
  ASSERT_TRUE(out.ok());
  EXPECT_EQ((*out)[0]["content"], "hi");
}

TEST(ImageRefTest, CollectDedupesInOrder) {
  std::vector<json> msgs = {
      json::parse(R"({"role":"user","content":[{"type":"image_ref","key":"k1"},{"type":"image_ref","key":"k2"}]})"),
      json::parse(R"({"role":"assistant","content":"ok"})"),
      json::parse(R"({"role":"user","content":[{"type":"image_ref","key":"k1"}]})")};
  EXPECT_EQ(CollectImageRefKeys(msgs), (std::vector<std::string>{"k1", "k2"}));
}

TEST(ImageRefTest, SubstituteBuildsWireCopyAndReportsMissing) {
  std::vector<json> msgs = {json::parse(
      R"({"role":"user","content":[{"type":"text","text":"x"},{"type":"image_ref","key":"k1"},{"type":"image_ref","key":"k2"}]})")};
  std::vector<std::string> missing;
  auto wire = SubstituteImageRefs(msgs, {{"k1", "https://cos/k1?sig"}}, &missing);
  EXPECT_EQ(wire[0]["content"][1],
            json::parse(R"({"type":"image_url","image_url":{"url":"https://cos/k1?sig"}})"));
  EXPECT_EQ(missing, (std::vector<std::string>{"k2"}));
  // 原历史不被修改：只存 key
  EXPECT_EQ(msgs[0]["content"][1]["type"], "image_ref");
}

TEST(ImageRefTest, MarkExpiredReplacesOnlyNamedKeys) {
  std::vector<json> msgs = {json::parse(
      R"({"role":"user","content":[{"type":"image_ref","key":"k1"},{"type":"image_ref","key":"k2"}]})")};
  MarkImageRefsExpired(&msgs, {"k2"});
  EXPECT_EQ(msgs[0]["content"][0]["type"], "image_ref");
  EXPECT_EQ(msgs[0]["content"][1], json::parse(R"({"type":"text","text":"[图片已失效]"})"));
}

TEST(DropDanglingToolCallsTest, KeepsACompletePair) {
  std::vector<json> messages = {
      json::parse(R"({"role":"user","content":"hi"})"),
      json::parse(
          R"({"role":"assistant","content":"","tool_calls":[)"
          R"({"id":"a","type":"function","function":{"name":"t",)"
          R"("arguments":"{}"}}]})"),
      json::parse(R"({"role":"tool","tool_call_id":"a","content":"{}"})"),
  };
  auto got = messages;
  DropDanglingToolCalls(&got);
  EXPECT_EQ(got, messages);
}

TEST(DropDanglingToolCallsTest, DropsAnUnansweredAssistantToolCall) {
  std::vector<json> messages = {
      json::parse(R"({"role":"user","content":"hi"})"),
      json::parse(
          R"({"role":"assistant","content":"working","tool_calls":[)"
          R"({"id":"a","type":"function","function":{"name":"t",)"
          R"("arguments":"{}"}}]})"),
  };
  DropDanglingToolCalls(&messages);
  ASSERT_EQ(messages.size(), 1u);
  EXPECT_EQ(messages[0]["role"], "user");
}

TEST(DropDanglingToolCallsTest, DropsATrailingToolResultThatAnswersNothing) {
  // The complete pair stays; the extra tail answer belongs to no call.
  std::vector<json> messages = {
      json::parse(R"({"role":"user","content":"hi"})"),
      json::parse(
          R"({"role":"assistant","content":"","tool_calls":[)"
          R"({"id":"a","type":"function","function":{"name":"t",)"
          R"("arguments":"{}"}}]})"),
      json::parse(R"({"role":"tool","tool_call_id":"a","content":"{}"})"),
      json::parse(R"({"role":"tool","tool_call_id":"z","content":"{}"})"),
  };
  DropDanglingToolCalls(&messages);
  ASSERT_EQ(messages.size(), 3u);
  EXPECT_EQ(messages[2]["tool_call_id"], "a");
}

TEST(DropDanglingToolCallsTest, DropsATrailingToolResultWithNoCallAtAll) {
  std::vector<json> messages = {
      json::parse(R"({"role":"user","content":"hi"})"),
      json::parse(R"({"role":"tool","tool_call_id":"a","content":"{}"})"),
  };
  DropDanglingToolCalls(&messages);
  ASSERT_EQ(messages.size(), 1u);
  EXPECT_EQ(messages[0]["role"], "user");
}

TEST(BuildRequestBodyTest, IncludesPromptCacheKeyWithoutMutatingMessages) {
  ChatConversationOptions opts;
  const std::vector<json> msgs = {
      {{"role", "system"}, {"content", "Static prefix."}},
      {{"role", "user"}, {"content", "hello"}},
  };

  const json without_key = json::parse(
      BuildRequestBody("m", opts, msgs, /*stream=*/true));
  EXPECT_FALSE(without_key.contains("prompt_cache_key"));
  EXPECT_EQ(without_key["messages"], json(msgs));

  const json with_key = json::parse(
      BuildRequestBody("m", opts, msgs, /*stream=*/true,
                       /*strict_tools=*/false, /*allow_tools=*/true,
                       /*prompt_cache_key=*/"sess_cache_1"));
  EXPECT_EQ(with_key["prompt_cache_key"], "sess_cache_1");
  EXPECT_EQ(with_key["messages"], json(msgs));
}

TEST(ResponseToCanonicalTest, ParsesCachedInputTokensForOpenAiAndDeepSeek) {
  {
    const auto r = ResponseToCanonical(
        R"({"choices":[{"message":{"content":"ok"}}],)"
        R"("usage":{"prompt_tokens":200,"completion_tokens":15,)"
        R"("prompt_tokens_details":{"cached_tokens":150}}})",
        UsageProvider::kOpenAi);
    ASSERT_TRUE(r.ok()) << r.status();
    const json got = json::parse(*r);
    EXPECT_EQ(got["usage"]["input_tokens"], 200);
    EXPECT_EQ(got["usage"]["output_tokens"], 15);
    EXPECT_EQ(got["usage"]["cached_input_tokens"], 150);
  }
  {
    const auto r = ResponseToCanonical(
        R"({"choices":[{"message":{"content":"ok"}}],)"
        R"("usage":{"prompt_tokens":200,"completion_tokens":15,)"
        R"("prompt_cache_hit_tokens":180,"prompt_cache_miss_tokens":20}})",
        UsageProvider::kDeepSeek);
    ASSERT_TRUE(r.ok()) << r.status();
    const json got = json::parse(*r);
    EXPECT_EQ(got["usage"]["cached_input_tokens"], 180);
  }
}

TEST(ToolAttachedImagesTest, EmitsTrailingUserMessageAfterAllToolMessages) {
  auto out = ToOpenAiMessages(R"({
    "role": "tool",
    "content": [
      {"id": "c1", "name": "read", "response": {"value": "{\"ok\":1}"}},
      {"id": "c2", "name": "read", "response": {"value": "{\"ok\":2}"}}
    ],
    "attached_images": [
      {"key": "assets/u/frame_1.png", "label": " frame_1.png "},
      {"key": "assets/u/frame_2.png"}
    ]
  })");
  ASSERT_TRUE(out.ok()) << out.status();
  ASSERT_EQ(out->size(), 3u);
  EXPECT_EQ((*out)[0]["role"], "tool");
  EXPECT_EQ((*out)[0]["tool_call_id"], "c1");
  EXPECT_EQ((*out)[1]["role"], "tool");
  EXPECT_EQ((*out)[1]["tool_call_id"], "c2");
  EXPECT_EQ((*out)[2]["role"], "user");
  EXPECT_EQ((*out)[2]["content"], json::parse(R"([
    {"type": "text", "text": "[Tool image attachment: frame_1.png]"},
    {"type": "image_ref", "key": "assets/u/frame_1.png"},
    {"type": "text", "text": "[Tool image attachment]"},
    {"type": "image_ref", "key": "assets/u/frame_2.png"}
  ])"));

  // Pairing & validation invariants hold with the trailing user message.
  std::vector<json> history = {
      json::parse(R"({"role":"user","content":"inspect files"})"),
      json::parse(R"({"role":"assistant","content":"","tool_calls":[
        {"id":"c1","type":"function","function":{"name":"read","arguments":"{}"}},
        {"id":"c2","type":"function","function":{"name":"read","arguments":"{}"}}
      ]})"),
  };
  history.insert(history.end(), out->begin(), out->end());
  EXPECT_TRUE(ValidateForkableHistory(history).ok());

  auto repaired = history;
  RepairToolCallPairing(&repaired);
  EXPECT_EQ(repaired, history);

  auto dropped = history;
  DropDanglingToolCalls(&dropped);
  EXPECT_EQ(dropped, history);
}

TEST(ToolAttachedImagesTest, DeduplicatesInOrderAndCapsAtFour) {
  auto out = ToOpenAiMessages(R"({
    "role": "tool",
    "content": [{"id": "c1", "name": "read", "response": {"value": "ok"}}],
    "attached_images": [
      {"key": "k1", "label": "first"},
      {"key": "k2", "label": "second"},
      {"key": "k1", "label": "duplicate-ignored"},
      {"key": "k3"},
      {"key": "k4", "label": "fourth"},
      {"key": "k5", "label": "fifth-dropped"}
    ]
  })");
  ASSERT_TRUE(out.ok()) << out.status();
  ASSERT_EQ(out->size(), 2u);
  EXPECT_EQ(CollectImageRefKeys(*out),
            (std::vector<std::string>{"k1", "k2", "k3", "k4"}));
  EXPECT_EQ((*out)[1]["content"].size(), 8u);
  EXPECT_EQ((*out)[1]["content"][0]["text"], "[Tool image attachment: first]");
}

TEST(ToolAttachedImagesTest, ToleratesMalformedAndEmptyEntries) {
  // Non-array attached_images.
  {
    auto out = ToOpenAiMessages(R"({
      "role": "tool",
      "content": [{"id": "c1", "name": "read", "response": {"value": "ok"}}],
      "attached_images": "not-an-array"
    })");
    ASSERT_TRUE(out.ok()) << out.status();
    ASSERT_EQ(out->size(), 1u);
    EXPECT_EQ((*out)[0]["role"], "tool");
  }
  // Empty array or only invalid entries produces no trailing user message.
  {
    auto out = ToOpenAiMessages(R"({
      "role": "tool",
      "content": [{"id": "c1", "name": "read", "response": {"value": "ok"}}],
      "attached_images": [
        null,
        42,
        {},
        {"key": ""},
        {"key": "   \t\n "},
        {"key": 123, "label": "bad-key"}
      ]
    })");
    ASSERT_TRUE(out.ok()) << out.status();
    ASSERT_EQ(out->size(), 1u);
    EXPECT_EQ((*out)[0]["role"], "tool");
  }
  // Mixed valid + invalid entries, including non-string / whitespace label.
  {
    auto out = ToOpenAiMessages(R"({
      "role": "tool",
      "content": [{"id": "c1", "name": "read", "response": {"value": "ok"}}],
      "attached_images": [
        "bad",
        {"key": "valid_k1", "label": 99},
        {"key": "valid_k2", "label": "   "}
      ]
    })");
    ASSERT_TRUE(out.ok()) << out.status();
    ASSERT_EQ(out->size(), 2u);
    EXPECT_EQ((*out)[1]["content"], json::parse(R"([
      {"type": "text", "text": "[Tool image attachment]"},
      {"type": "image_ref", "key": "valid_k1"},
      {"type": "text", "text": "[Tool image attachment]"},
      {"type": "image_ref", "key": "valid_k2"}
    ])"));
  }
}

TEST(ToolAttachedImagesTest, IntegratesWithCollectSubstituteAndMarkExpired) {
  auto out = ToOpenAiMessages(R"({
    "role": "tool",
    "content": [{"id": "c1", "name": "read", "response": {"value": "ok"}}],
    "attached_images": [
      {"key": "k1", "label": "a.png"},
      {"key": "k2", "label": "b.png"}
    ]
  })");
  ASSERT_TRUE(out.ok()) << out.status();
  std::vector<json> msgs = *std::move(out);

  EXPECT_EQ(CollectImageRefKeys(msgs), (std::vector<std::string>{"k1", "k2"}));

  std::vector<std::string> missing;
  auto wire =
      SubstituteImageRefs(msgs, {{"k1", "https://cos/k1?sig=1"}}, &missing);
  EXPECT_EQ(missing, (std::vector<std::string>{"k2"}));
  EXPECT_EQ(wire[0]["role"], "tool");
  EXPECT_EQ(wire[1]["content"][1],
            json::parse(
                R"({"type":"image_url","image_url":{"url":"https://cos/k1?sig=1"}})"));
  // History still stores image_ref, not signed URL.
  EXPECT_EQ(msgs[1]["content"][1]["type"], "image_ref");

  MarkImageRefsExpired(&msgs, {"k2"});
  EXPECT_EQ(msgs[0]["role"], "tool");
  EXPECT_EQ(msgs[1]["content"][1]["type"], "image_ref");
  EXPECT_EQ(msgs[1]["content"][3],
            json::parse(R"({"type":"text","text":"[图片已失效]"})"));
}

}  // namespace
}  // namespace agentflow::openai
