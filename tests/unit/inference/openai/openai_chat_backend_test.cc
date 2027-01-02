// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/inference/openai/openai_chat_backend_test.cc
#include "agentflow/inference/openai/openai_chat_backend.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/use_future.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "agentflow/core/cancel.h"
#include "agentflow/observability/json_log.h"
#include "agentflow/observability/trace_context.h"
#include "tests/support/fake_http_client.h"

namespace agentflow::openai {
namespace {

using json = nlohmann::json;

OpenAiOptions TestOptions() {
  OpenAiOptions o;
  o.base_url = "https://api.example.com/v1";
  o.api_key = "sk-secret";
  o.model = "test-model";
  o.max_retries = 3;
  o.retry_base_delay = std::chrono::milliseconds(1);  // keep tests fast
  return o;
}

std::string TextFrame(const std::string& piece) {
  json f = {{"choices", json::array({{{"delta", {{"content", piece}}}}})}};
  return f.dump();
}

struct SendResult {
  absl::StatusOr<std::string> response;
  std::vector<std::string> deltas;
};

SendResult Send(IConversation& conv, const std::string& message_json,
                 asio::io_context& io, const CancelToken& cancel) {
  SendResult r;
  auto fut = asio::co_spawn(io,
      [&]() -> asio::awaitable<absl::StatusOr<std::string>> {
        co_return co_await conv.SendAsync(
            message_json,
            [&](std::string_view d) -> asio::awaitable<void> {
              r.deltas.emplace_back(d);
              co_return;
            },
            cancel);
      },
      asio::use_future);
  io.run();
  io.restart();
  r.response = fut.get();
  return r;
}

SendResult SendWithOptions(IConversation& conv, const std::string& message_json,
                           SendOptions send_opts, asio::io_context& io,
                           const CancelToken& cancel) {
  SendResult r;
  auto fut = asio::co_spawn(
      io,
      [&]() -> asio::awaitable<absl::StatusOr<std::string>> {
        co_return co_await conv.SendAsync(
            message_json,
            [&](std::string_view d) -> asio::awaitable<void> {
              r.deltas.emplace_back(d);
              co_return;
            },
            cancel, std::move(send_opts));
      },
      asio::use_future);
  io.run();
  io.restart();
  r.response = fut.get();
  return r;
}

TEST(OpenAiChatBackendTest, Gemini4ContinuesWithTheOriginalToolSignature) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {
          R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"first","type":"function","function":{"name":"lookup","arguments":"{"},"extra_content":{"google":{"thought_signature":"original-signature"}}},{"index":1,"id":"second","type":"function","function":{"name":"lookup","arguments":"{}"}}]}}]})",
          R"({"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"}"}}]},"finish_reason":"tool_calls"}]})"}},
      {.frames = {TextFrame("done")}},
  });
  auto opts = TestOptions();
  opts.model_family = ModelFamily::kGemini4;
  auto backend = OpenAiChatBackend::Create(opts, http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});
  CancelSource cancel;
  const auto first = Send(*conv, R"({"role":"user","content":"find both"})", io, cancel.Token());
  ASSERT_TRUE(first.response.ok()) << first.response.status();
  EXPECT_EQ(first.response->find("original-signature"), std::string::npos);
  const auto second = Send(
      *conv, R"({"role":"tool","content":[{"id":"first","response":{"value":"one"}},{"id":"second","response":{"value":"two"}}]})",
      io, cancel.Token());
  ASSERT_TRUE(second.response.ok()) << second.response.status();
  ASSERT_EQ(http.requests().size(), 2u);
  const auto messages = json::parse(http.requests()[1].body).at("messages");
  const auto calls = messages.at(1).at("tool_calls");
  ASSERT_EQ(calls.size(), 2u);
  EXPECT_EQ(calls[0].at("function").at("arguments"), "{}");
  ASSERT_TRUE(calls[0].contains("extra_content"));
  EXPECT_EQ(calls[0].at("extra_content").at("google").at("thought_signature"),
            "original-signature");
  EXPECT_FALSE(calls[1].contains("extra_content"));
  EXPECT_EQ(messages[2].at("tool_call_id"), "first");
  EXPECT_EQ(messages[2].at("content"), "one");
  EXPECT_EQ(messages[3].at("tool_call_id"), "second");
  EXPECT_EQ(messages[3].at("content"), "two");
}

std::string ToolHistoryFrame(const std::string& id,
                             const std::string& signature = "") {
  json tool{{"index", 0}, {"id", id}, {"type", "function"},
            {"function", {{"name", "lookup"}, {"arguments", "{}"}}}};
  if (!signature.empty()) {
    tool["extra_content"] = {{"google", {{"thought_signature", signature}}}};
  }
  return json{{"choices", json::array({{{"delta", {
      {"tool_calls", json::array({tool})}}}, {"finish_reason", "tool_calls"}}})}}.dump();
}

std::string ToolHistoryResult(const std::string& id) {
  return json{{"role", "tool"}, {"content", json::array({
      {{"id", id}, {"response", {{"value", "found"}}}}})}}.dump();
}

TEST(OpenAiChatBackendTest, GeminiAdaptsForeignCallsAndKeepsOriginalSignaturesAcrossSwitches) {
  asio::io_context io;
  testing::FakeHttpClient generic_http({
      {.frames = {ToolHistoryFrame("foreign")}}, {.frames = {TextFrame("ok")}}});
  testing::FakeHttpClient gemini_http({
      {.frames = {ToolHistoryFrame("native", "gemini-signature")}},
      {.frames = {TextFrame("finished")}}});
  auto generic = OpenAiChatBackend::Create(TestOptions(), generic_http);
  auto opts = TestOptions();
  opts.model = "gemini-alias";
  opts.model_family = ModelFamily::kGemini4;
  auto gemini = OpenAiChatBackend::Create(opts, gemini_http);
  auto source = generic->CreateConversation({});
  auto target = gemini->CreateConversation({});
  CancelSource cancel;
  const auto token = cancel.Token();
  const std::string continue_tools = R"({"role":"tool","content":[]})";
  ASSERT_TRUE(Send(*source, R"({"role":"user","content":"look up"})", io, token).response.ok());
  ASSERT_TRUE(source->AppendToolResults(ToolHistoryResult("foreign")).ok());
  auto history = source->ExportHistory();
  ASSERT_TRUE(history.ok()) << history.status();
  ASSERT_TRUE(target->ImportHistory(*history).ok());
  ASSERT_TRUE(Send(*target, continue_tools, io, token).response.ok());
  ASSERT_TRUE(target->AppendToolResults(ToolHistoryResult("native")).ok());

  history = target->ExportHistory();
  ASSERT_TRUE(history.ok()) << history.status();
  auto back_to_generic = generic->CreateConversation({});
  ASSERT_TRUE(back_to_generic->ImportHistory(*history).ok());
  ASSERT_TRUE(Send(*back_to_generic, continue_tools, io, token).response.ok());
  const auto generic_wire = generic_http.requests().at(1).body;
  EXPECT_EQ(generic_wire.find("gemini-signature"), std::string::npos);
  EXPECT_EQ(generic_wire.find("_agentflow_tool"), std::string::npos);

  history = back_to_generic->ExportHistory();
  ASSERT_TRUE(history.ok()) << history.status();
  auto back_to_gemini = gemini->CreateConversation({});
  ASSERT_TRUE(back_to_gemini->ImportHistory(*history).ok());
  ASSERT_TRUE(Send(*back_to_gemini, continue_tools, io, token).response.ok());

  const auto wire = json::parse(gemini_http.requests().at(1).body).at("messages");
  auto signature = [](const json& message) {
    return message.at("tool_calls").at(0).at("extra_content").at("google").at("thought_signature");
  };
  EXPECT_EQ(signature(wire.at(1)), "skip_thought_signature_validator");
  EXPECT_EQ(wire.at(2).at("tool_call_id"), "foreign");
  EXPECT_EQ(signature(wire.at(3)), "gemini-signature");
  EXPECT_EQ(wire.at(4).at("tool_call_id"), "native");
}

TEST(OpenAiChatBackendTest, DeepSeekContinuesForeignToolsWithEmptyReasoning) {
  asio::io_context io;
  testing::FakeHttpClient gemini_http({
      {.frames = {ToolHistoryFrame("foreign", "vertex-signature")}}});
  testing::FakeHttpClient deepseek_http({
      {.frames = {
          ToolHistoryFrame("native"),
          R"({"choices":[{"delta":{"reasoning_content":"native reasoning"}}]})"}},
      {.frames = {TextFrame("done")}},
      {.frames = {TextFrame("next turn")}}});
  auto gemini_opts = TestOptions();
  gemini_opts.model_family = ModelFamily::kGemini4;
  auto deepseek_opts = TestOptions();
  deepseek_opts.model_family = ModelFamily::kDeepSeek;
  auto gemini = OpenAiChatBackend::Create(gemini_opts, gemini_http);
  auto deepseek = OpenAiChatBackend::Create(deepseek_opts, deepseek_http);
  auto source = gemini->CreateConversation({});
  ChatConversationOptions options;
  options.tools_json = R"([{"type":"function","function":{"name":"lookup"}}])";
  auto target = deepseek->CreateConversation(options);
  CancelSource cancel;
  const auto token = cancel.Token();
  ASSERT_TRUE(Send(*source, R"({"role":"user","content":"look up"})", io, token).response.ok());
  ASSERT_TRUE(source->AppendToolResults(ToolHistoryResult("foreign")).ok());
  const auto history = source->ExportHistory();
  ASSERT_TRUE(history.ok());
  ASSERT_TRUE(target->ImportHistory(*history).ok());
  ASSERT_TRUE(Send(*target, R"({"role":"tool","content":[]})", io, token).response.ok());
  ASSERT_TRUE(Send(*target, ToolHistoryResult("native"), io, token).response.ok());
  ASSERT_TRUE(Send(*target, R"({"role":"user","content":"new turn"})", io, token).response.ok());

  const auto wire = json::parse(deepseek_http.requests().at(1).body).at("messages");
  const auto& foreign = wire.at(1);
  ASSERT_TRUE(foreign.contains("reasoning_content"));
  EXPECT_EQ(foreign.at("reasoning_content"), "");
  EXPECT_FALSE(foreign.at("tool_calls").at(0).contains("extra_content"));
  EXPECT_EQ(wire.at(2).at("tool_call_id"), "foreign");
  EXPECT_EQ(wire.at(3).at("reasoning_content"), "native reasoning");
  EXPECT_EQ(wire.at(4).at("tool_call_id"), "native");
  const auto later = json::parse(deepseek_http.requests().at(2).body).at("messages");
  EXPECT_FALSE(later.at(1).contains("reasoning_content"));
}

TEST(OpenAiChatBackendTest, GeminiRejectsMissingNativeSignatureWithoutDiscardingTheResult) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {ToolHistoryFrame("native")}}, {.frames = {TextFrame("next turn")}}});
  auto opts = TestOptions();
  opts.model_family = ModelFamily::kGemini3;
  auto backend = OpenAiChatBackend::Create(opts, http);
  auto conv = backend->CreateConversation({});
  CancelSource cancel;
  const auto token = cancel.Token();
  ASSERT_TRUE(Send(*conv, R"({"role":"user","content":"look up"})", io, token).response.ok());
  const auto rejected = Send(*conv, ToolHistoryResult("native"), io, token);
  EXPECT_EQ(rejected.response.status().code(), absl::StatusCode::kFailedPrecondition);
  EXPECT_EQ(http.attempts(), 1);
  ASSERT_TRUE(Send(*conv, R"({"role":"user","content":"try a new turn"})", io, token).response.ok());
  const auto wire = json::parse(http.requests().at(1).body).at("messages");
  EXPECT_FALSE(wire.at(1).at("tool_calls").at(0).contains("extra_content"));
  EXPECT_EQ(wire.at(2).at("tool_call_id"), "native");
  EXPECT_EQ(wire.at(2).at("content"), "found");
}

TEST(OpenAiChatBackendTest, VisionOverrideChoosesTheFamilyBeforeEncodingHistory) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {TextFrame("plain")}},
      {.frames = {ToolHistoryFrame("visual", "vision-signature")}},
      {.frames = {TextFrame("vision done")}}});
  auto opts = TestOptions();
  opts.vision_model = "gemini-vision";
  opts.vision_model_family = ModelFamily::kGemini4;
  auto backend = OpenAiChatBackend::Create(opts, http);
  ChatConversationOptions conversation_opts;
  conversation_opts.image_ref_resolver = [](std::vector<std::string>)
      -> asio::awaitable<absl::StatusOr<std::map<std::string, std::string>>> {
    co_return std::map<std::string, std::string>{{"photo", "https://example.com/photo.png"}};
  };
  auto conv = backend->CreateConversation(conversation_opts);
  CancelSource cancel;
  const auto token = cancel.Token();
  ASSERT_TRUE(Send(*conv, R"({"role":"user","content":"hello"})", io, token).response.ok());
  ASSERT_TRUE(Send(*conv,
      R"({"role":"user","content":[{"type":"text","text":"check photo"},{"type":"image_ref","key":"photo"}]})",
      io, token).response.ok());
  ASSERT_TRUE(Send(*conv, ToolHistoryResult("visual"), io, token).response.ok());
  EXPECT_EQ(json::parse(http.requests().at(0).body).at("model"), "test-model");
  EXPECT_EQ(json::parse(http.requests().at(1).body).at("model"), "gemini-vision");
  const auto wire = json::parse(http.requests().at(2).body);
  EXPECT_EQ(wire.at("model"), "gemini-vision");
  EXPECT_EQ(wire.at("messages").at(3).at("tool_calls").at(0).at("extra_content")
                .at("google").at("thought_signature"), "vision-signature");
}

TEST(OpenAiChatBackendTest, VisionAliasKeepsDeepSeekStrictToolSchemas) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("vision done")}}});
  auto opts = TestOptions();
  opts.model = "deepseek-v4-pro";
  opts.vision_model = "custom-vision-deployment";
  opts.strict_tools = true;
  auto backend = OpenAiChatBackend::Create(opts, http);
  ChatConversationOptions conversation_opts;
  conversation_opts.tools_json = R"([{"type":"function","function":{"name":"lookup","parameters":{"type":"object","properties":{"query":{"type":"string"}}}}}])";
  conversation_opts.image_ref_resolver = [](std::vector<std::string>)
      -> asio::awaitable<absl::StatusOr<std::map<std::string, std::string>>> {
    co_return std::map<std::string, std::string>{{"photo", "https://example.com/photo.png"}};
  };
  auto conv = backend->CreateConversation(conversation_opts);
  CancelSource cancel;
  ASSERT_TRUE(Send(*conv,
      R"({"role":"user","content":[{"type":"text","text":"check photo"},{"type":"image_ref","key":"photo"}]})",
      io, cancel.Token()).response.ok());
  const auto wire = json::parse(http.requests().at(0).body);
  EXPECT_EQ(wire.at("model"), "custom-vision-deployment");
  const auto& tool = wire.at("tools").at(0).at("function");
  EXPECT_EQ(tool.value("strict", false), true);
  EXPECT_EQ(tool.at("parameters").at("required"), json::array({"query"}));
}

TEST(OpenAiChatBackendTest, SetModelPreservesHistoryAndToolsAndIsolatesConversations) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("first")}},
                               {.frames = {TextFrame("second")}},
                               {.frames = {TextFrame("sibling")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});
  auto sibling = backend->CreateConversation(ChatConversationOptions{});
  CancelSource cancel;
  ASSERT_TRUE(Send(*conv, R"({"role":"user","content":"remember amber"})", io,
                   cancel.Token()).response.ok());
  const std::string tools = R"([{"type":"function","function":{"name":"lookup","description":"Lookup","parameters":{"type":"object","properties":{}}}}])";
  ASSERT_TRUE(conv->UpdateTools(tools).ok());
  ASSERT_TRUE(conv->SetModel("second-model").ok());
  ASSERT_TRUE(Send(*conv, R"({"role":"user","content":"recall"})", io,
                   cancel.Token()).response.ok());
  ASSERT_TRUE(Send(*sibling, R"({"role":"user","content":"hello"})", io,
                   cancel.Token()).response.ok());
  ASSERT_EQ(http.requests().size(), 3u);
  const auto second = json::parse(http.requests()[1].body);
  EXPECT_EQ(json::parse(http.requests()[0].body)["model"], "test-model");
  EXPECT_EQ(second["model"], "second-model");
  EXPECT_EQ(second["messages"][0]["content"], "remember amber");
  EXPECT_EQ(second["messages"][1]["content"], "first");
  EXPECT_EQ(second["tools"], json::parse(tools));
  EXPECT_EQ(json::parse(http.requests()[2].body)["model"], "test-model");
}

TEST(OpenAiChatBackendTest, SetModelRejectsInvalidNamesWithoutChangingBinding) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("ok")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});
  for (const auto& name : {std::string(), std::string("  "), std::string(129, 'x'),
                           std::string("bad\nmodel")}) {
    EXPECT_EQ(conv->SetModel(name).code(), absl::StatusCode::kInvalidArgument);
  }
  ASSERT_TRUE(conv->SetModel("test-model").ok());
  CancelSource cancel;
  ASSERT_TRUE(Send(*conv, R"({"role":"user","content":"hello"})", io,
                   cancel.Token()).response.ok());
  EXPECT_EQ(json::parse(http.requests()[0].body)["model"], "test-model");
}

TEST(OpenAiChatBackendTest, ProviderControlsWhetherReasoningIsAdded) {
  for (const auto provider : {UsageProvider::kGoogle, UsageProvider::kDeepSeek, UsageProvider::kOpenAi}) {
    asio::io_context io;
    testing::FakeHttpClient http({{.frames = {
        R"({"choices":[],"usage":{"prompt_tokens":26,"completion_tokens":3,"completion_tokens_details":{"reasoning_tokens":84}}})"}}});
    auto options = TestOptions();
    // Identical model and URL for every provider: no model-name inference.
    options.provider = provider;
    auto backend = OpenAiChatBackend::Create(options, http);
    auto conv = backend->CreateConversation(ChatConversationOptions{});
    CancelSource cancel;
    auto result = Send(*conv, R"({"role":"user","content":[{"type":"text","text":"hi"}]})", io, cancel.Token());
    ASSERT_TRUE(result.response.ok());
    EXPECT_EQ(json::parse(*result.response)["usage"]["output_tokens"], provider == UsageProvider::kGoogle ? 87 : 3);
  }
}

TEST(OpenAiChatBackendTest, DescribeNamesTheModelAndHidesTheKey) {
  asio::io_context io;
  testing::FakeHttpClient http({});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  EXPECT_EQ(backend->Describe(), "openai:test-model");
  EXPECT_EQ(std::string(backend->Describe()).find("sk-secret"),
            std::string::npos);
}

TEST(OpenAiChatBackendTest, StreamsDeltasAndReturnsCanonicalJson) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("He"), TextFrame("llo")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});

  CancelSource cancel;
  auto r = Send(*conv, R"({"role":"user","content":[{"type":"text","text":"hi"}]})",
                 io, cancel.Token());

  ASSERT_TRUE(r.response.ok()) << r.response.status().message();
  EXPECT_EQ(r.deltas, (std::vector<std::string>{"He", "llo"}));
  EXPECT_EQ(json::parse(*r.response)["content"][0]["text"], "Hello");
}

TEST(OpenAiChatBackendTest, ApiKeyTravelsInTheHeaderNeverTheBody) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("ok")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});

  CancelSource cancel;
  Send(*conv, R"({"role":"user","content":[{"type":"text","text":"hi"}]})", io,
       cancel.Token());

  ASSERT_EQ(http.requests().size(), 1u);
  const auto& req = http.requests()[0];
  EXPECT_EQ(req.url, "https://api.example.com/v1/chat/completions");
  EXPECT_EQ(req.body.find("sk-secret"), std::string::npos);
  bool found = false;
  for (const auto& [k, v] : req.headers) {
    if (k == "Authorization") {
      EXPECT_EQ(v, "Bearer sk-secret");
      found = true;
    }
  }
  EXPECT_TRUE(found);
}

TEST(OpenAiChatBackendTest, EmptyApiKeyOmitsTheAuthorizationHeaderEntirely) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("ok")}}});
  auto opts = TestOptions();
  opts.api_key = "";               // keyless endpoint, e.g. a local Ollama
  auto backend = OpenAiChatBackend::Create(opts, http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});

  CancelSource cancel;
  Send(*conv, R"({"role":"user","content":[{"type":"text","text":"hi"}]})", io,
       cancel.Token());

  ASSERT_EQ(http.requests().size(), 1u);
  for (const auto& [k, v] : http.requests()[0].headers) {
    EXPECT_NE(k, "Authorization")
        << "an empty key must send NO Authorization header, not an empty one";
  }
}

TEST(OpenAiChatBackendTest, HistoryIsOwnedSoTurnTwoCarriesTurnOne) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("first")}},
                                {.frames = {TextFrame("second")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});

  CancelSource cancel;
  Send(*conv, R"({"role":"user","content":[{"type":"text","text":"one"}]})", io,
       cancel.Token());
  Send(*conv, R"({"role":"user","content":[{"type":"text","text":"two"}]})", io,
       cancel.Token());

  ASSERT_EQ(http.requests().size(), 2u);
  json body2 = json::parse(http.requests()[1].body);
  // user "one", assistant "first", user "two"
  ASSERT_EQ(body2["messages"].size(), 3u);
  EXPECT_EQ(body2["messages"][0]["content"], "one");
  EXPECT_EQ(body2["messages"][1]["role"], "assistant");
  EXPECT_EQ(body2["messages"][1]["content"], "first");
  EXPECT_EQ(body2["messages"][2]["content"], "two");
}

TEST(OpenAiChatBackendTest, RetriesUnavailableBeforeAnyTokenIsEmitted) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.status = absl::UnavailableError("503")},
      {.status = absl::UnavailableError("503")},
      {.frames = {TextFrame("ok")}},
  });
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});

  CancelSource cancel;
  auto r = Send(*conv, R"({"role":"user","content":[{"type":"text","text":"x"}]})",
                 io, cancel.Token());

  ASSERT_TRUE(r.response.ok());
  EXPECT_EQ(http.attempts(), 3);
  EXPECT_EQ(r.deltas, (std::vector<std::string>{"ok"}));
}

TEST(OpenAiChatBackendTest, DoesNotRetryOnceATokenHasBeenEmitted) {
  // THE UI-protecting rule (design spec §6): retrying after the user has
  // already seen partial output would duplicate it on screen.
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {TextFrame("par")}, .status = absl::UnavailableError("dropped")},
      {.frames = {TextFrame("whole answer")}},  // must never be reached
  });
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});

  CancelSource cancel;
  auto r = Send(*conv, R"({"role":"user","content":[{"type":"text","text":"x"}]})",
                 io, cancel.Token());

  EXPECT_FALSE(r.response.ok());
  EXPECT_EQ(http.attempts(), 1);
  EXPECT_EQ(r.deltas, (std::vector<std::string>{"par"}));
}

TEST(OpenAiChatBackendTest, DoesNotRetryClientErrors) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.status = absl::PermissionDeniedError("401 bad key")},
      {.frames = {TextFrame("never")}},
  });
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});

  CancelSource cancel;
  auto r = Send(*conv, R"({"role":"user","content":[{"type":"text","text":"x"}]})",
                 io, cancel.Token());

  EXPECT_FALSE(r.response.ok());
  EXPECT_EQ(r.response.status().code(), absl::StatusCode::kPermissionDenied);
  EXPECT_EQ(http.attempts(), 1);
}

TEST(OpenAiChatBackendTest, GivesUpAfterMaxRetries) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.status = absl::UnavailableError("1")},
      {.status = absl::UnavailableError("2")},
      {.status = absl::UnavailableError("3")},
  });
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});

  CancelSource cancel;
  auto r = Send(*conv, R"({"role":"user","content":[{"type":"text","text":"x"}]})",
                 io, cancel.Token());

  EXPECT_FALSE(r.response.ok());
  EXPECT_EQ(http.attempts(), 3);
}

TEST(OpenAiChatBackendTest, CancelDuringStreamingReturnsCancelledAndDoesNotRetry) {
  asio::io_context io;
  // Two frames scripted; the sink cancels on the first, so the second
  // must never be delivered.
  testing::FakeHttpClient http({{.frames = {TextFrame("a"), TextFrame("b")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});

  CancelSource cancel;
  std::vector<std::string> deltas;
  auto fut = asio::co_spawn(io,
      [&]() -> asio::awaitable<absl::StatusOr<std::string>> {
        co_return co_await conv->SendAsync(
            R"({"role":"user","content":[{"type":"text","text":"x"}]})",
            [&](std::string_view d) -> asio::awaitable<void> {
              deltas.emplace_back(d);
              cancel.Cancel();
              co_return;
            },
            cancel.Token());
      },
      asio::use_future);
  io.run();
  io.restart();

  auto resp = fut.get();
  EXPECT_FALSE(resp.ok());
  EXPECT_EQ(resp.status().code(), absl::StatusCode::kCancelled);
  EXPECT_EQ(deltas.size(), 1u);      // second frame never delivered
  EXPECT_EQ(http.attempts(), 1);     // and no retry after cancellation
}

TEST(OpenAiChatBackendTest, AlreadyCancelledTokenIssuesNoRequestAtAll) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("never")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});

  CancelSource cancel;
  cancel.Cancel();
  auto r = Send(*conv, R"({"role":"user","content":[{"type":"text","text":"x"}]})",
                 io, cancel.Token());

  EXPECT_FALSE(r.response.ok());
  EXPECT_EQ(r.response.status().code(), absl::StatusCode::kCancelled);
  EXPECT_EQ(http.attempts(), 0);     // never hit the network at all
}

TEST(OpenAiChatBackendTest, ToolResultMessageBecomesOneOpenAiMessagePerResult) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("done")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});

  CancelSource cancel;
  Send(*conv,
       R"({"role":"tool","content":[)"
       R"({"id":"c1","name":"a","response":{"value":"A"}},)"
       R"({"id":"c2","name":"b","response":{"value":"B"}}]})",
       io, cancel.Token());

  json body = json::parse(http.requests()[0].body);
  ASSERT_EQ(body["messages"].size(), 2u);
  EXPECT_EQ(body["messages"][0]["tool_call_id"], "c1");
  EXPECT_EQ(body["messages"][1]["tool_call_id"], "c2");
}

TEST(OpenAiChatBackendTest, ConstrainedToolCallsIsReportedNotSilentlyDropped) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("ok")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);

  ChatConversationOptions opts;
  opts.constrained_tool_calls = true;
  auto conv = backend->CreateConversation(std::move(opts));
  ASSERT_NE(conv, nullptr);  // still usable — it runs unconstrained

  CancelSource cancel;
  auto r = Send(*conv, R"({"role":"user","content":[{"type":"text","text":"x"}]})",
                 io, cancel.Token());
  EXPECT_TRUE(r.response.ok());
  EXPECT_TRUE(backend->last_warning().find("constrained") != std::string::npos);
}

// --- Orphaned tool_calls in conversation history -------------------------
//
// Reproduces the "insufficient tool messages following tool_calls message"
// 400 seen against DeepSeek. A turn can end right after the model asked for
// tool calls but before their results are fed back -- the ReAct loop hits
// max_iter, the client aborts, or building the tool message throws. The
// assistant message carrying tool_calls is ALREADY in history at that point
// (SendAsync records it the moment the stream completes), so the NEXT user
// turn resends a history where an assistant tool_calls message is followed
// directly by a user message. OpenAI-compatible providers reject that:
//   400 An assistant message with 'tool_calls' must be followed by tool
//       messages responding to each 'tool_call_id'.
// The conversation must never emit such a history, however the previous turn
// ended.
std::string ToolCallFrame(const std::string& id, const std::string& name) {
  json f = {{"choices", json::array({{{"delta",
      {{"tool_calls", json::array({{{"index", 0}, {"id", id}, {"type", "function"},
        {"function", {{"name", name}, {"arguments", "{}"}}}}})}}}}})}};
  return f.dump();
}

TEST(OpenAiChatBackendTest, AbandonedToolCallTurnDoesNotPoisonNextRequest) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {ToolCallFrame("call_0", "get_project")}},  // turn 1: tool call
      {.frames = {TextFrame("done")}},                        // turn 2: next user msg
  });
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});
  CancelSource cancel;

  // Turn 1: the model asks for a tool call. The caller then abandons the turn
  // (max_iter reached / user aborted) and never feeds a tool result back.
  auto r1 = Send(*conv, R"({"role":"user","content":[{"type":"text","text":"a"}]})",
                 io, cancel.Token());
  ASSERT_TRUE(r1.response.ok());
  ASSERT_TRUE(json::parse(*r1.response).contains("tool_calls"));

  // Turn 2: a fresh user message on the SAME conversation.
  auto r2 = Send(*conv, R"({"role":"user","content":[{"type":"text","text":"b"}]})",
                 io, cancel.Token());
  ASSERT_TRUE(r2.response.ok());

  // Every assistant tool_call in the sent history must be answered by a tool
  // message before any non-tool message follows it.
  ASSERT_EQ(http.requests().size(), 2u);
  json msgs = json::parse(http.requests()[1].body)["messages"];
  for (size_t i = 0; i < msgs.size(); ++i) {
    if (msgs[i].value("role", "") != "assistant" ||
        !msgs[i].contains("tool_calls")) {
      continue;
    }
    std::vector<std::string> want;
    for (const auto& tc : msgs[i]["tool_calls"]) {
      want.push_back(tc.value("id", ""));
    }
    std::vector<std::string> got;
    for (size_t j = i + 1; j < msgs.size(); ++j) {
      if (msgs[j].value("role", "") != "tool") break;
      got.push_back(msgs[j].value("tool_call_id", ""));
    }
    EXPECT_EQ(got, want)
        << "assistant message [" << i << "] has " << want.size()
        << " tool_calls but is followed by " << got.size()
        << " tool messages; provider rejects this with 400";
  }
}

constexpr char kImageMsg[] =
    R"({"role":"user","content":[{"type":"text","text":"看图"},{"type":"image_ref","key":"k1"}]})";

ChatConversationOptions WithResolver(int* calls, std::map<std::string, std::string> urls) {
  ChatConversationOptions o;
  o.image_ref_resolver = [calls, urls](std::vector<std::string> keys)
      -> asio::awaitable<absl::StatusOr<std::map<std::string, std::string>>> {
    ++*calls;
    std::map<std::string, std::string> out;
    for (const auto& k : keys) {
      if (auto it = urls.find(k); it != urls.end()) out[k] = it->second + "#" + std::to_string(*calls);
    }
    co_return out;
  };
  return o;
}

TEST(OpenAiChatBackendTest, ImageRefIsResolvedFreshOnEveryCall) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("a")}}, {.frames = {TextFrame("b")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  int calls = 0;
  auto conv = backend->CreateConversation(WithResolver(&calls, {{"k1", "https://cos/k1"}}));
  CancelSource cancel;

  ASSERT_TRUE(Send(*conv, kImageMsg, io, cancel.Token()).response.ok());
  ASSERT_TRUE(Send(*conv, R"({"role":"user","content":[{"type":"text","text":"再说说"}]})",
                   io, cancel.Token()).response.ok());

  ASSERT_EQ(http.requests().size(), 2u);
  json first = json::parse(http.requests()[0].body)["messages"].back()["content"][1];
  json second = json::parse(http.requests()[1].body)["messages"][0]["content"][1];
  EXPECT_EQ(first["image_url"]["url"], "https://cos/k1#1");
  EXPECT_EQ(second["image_url"]["url"], "https://cos/k1#2");  // 第二次调用重新签
  EXPECT_EQ(calls, 2);
}

TEST(OpenAiChatBackendTest, MissingImageFailsWithoutPoisoningHistory) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("ok")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  int calls = 0;
  auto conv = backend->CreateConversation(WithResolver(&calls, {}));  // k1 解析不到
  CancelSource cancel;

  auto r1 = Send(*conv, kImageMsg, io, cancel.Token());
  ASSERT_FALSE(r1.response.ok());
  EXPECT_EQ(r1.response.status().code(), absl::StatusCode::kFailedPrecondition);
  EXPECT_NE(r1.response.status().message().find("attachment_invalid: k1"), std::string::npos);
  EXPECT_TRUE(http.requests().empty());  // 没有发给模型

  // 下一轮纯文本必须正常发出，且历史里没有那条失败的带图消息
  auto r2 = Send(*conv, R"({"role":"user","content":[{"type":"text","text":"hi"}]})",
                 io, cancel.Token());
  ASSERT_TRUE(r2.response.ok());
  json msgs = json::parse(http.requests()[0].body)["messages"];
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_EQ(msgs[0]["content"], "hi");
}

TEST(OpenAiChatBackendTest, ImageWithoutResolverIsRejected) {
  asio::io_context io;
  testing::FakeHttpClient http({});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});
  CancelSource cancel;
  auto r = Send(*conv, kImageMsg, io, cancel.Token());
  ASSERT_FALSE(r.response.ok());
  EXPECT_NE(r.response.status().message().find("attachment_invalid"), std::string::npos);
}


TEST(OpenAiChatBackendTest, ImageUrlsAreRefreshedForToolResultRound) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {ToolCallFrame("call_1", "inspect")}},
      {.frames = {TextFrame("done")}},
  });
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  int calls = 0;
  auto conv = backend->CreateConversation(
      WithResolver(&calls, {{"k1", "https://cos/k1"}}));
  CancelSource cancel;
  ASSERT_TRUE(Send(*conv, kImageMsg, io, cancel.Token()).response.ok());
  ASSERT_TRUE(Send(*conv,
      R"({"role":"tool","content":[{"id":"call_1","name":"inspect","response":{"value":"ok"}}]})",
      io, cancel.Token()).response.ok());
  ASSERT_EQ(http.requests().size(), 2u);
  EXPECT_EQ(calls, 2);
  EXPECT_EQ(json::parse(http.requests()[1].body)["messages"][0]
                ["content"][1]["image_url"]["url"],
            "https://cos/k1#2");
}

TEST(OpenAiChatBackendTest, ImageUrlsAreRefreshedOnRetry) {
  asio::io_context io;
  testing::FakeHttpClient http({{.status = absl::UnavailableError("retry")}, {.frames = {TextFrame("ok")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  int calls = 0;
  auto conv = backend->CreateConversation(WithResolver(&calls, {{"k1", "https://cos/k1"}}));
  CancelSource cancel;
  ASSERT_TRUE(Send(*conv, kImageMsg, io, cancel.Token()).response.ok());
  ASSERT_EQ(http.requests().size(), 2u);
  EXPECT_EQ(json::parse(http.requests()[1].body)["messages"][0]["content"][1]["image_url"]["url"], "https://cos/k1#2");
}

TEST(OpenAiChatBackendTest, ExpiredHistoricalImageBecomesTextForFollowingTurn) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("ok")}}, {.frames = {TextFrame("next")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  int calls = 0;
  ChatConversationOptions options;
  options.image_ref_resolver = [&calls](std::vector<std::string>) -> asio::awaitable<absl::StatusOr<std::map<std::string, std::string>>> {
    if (++calls == 1) co_return std::map<std::string, std::string>{{"k1", "https://cos/k1"}};
    co_return std::map<std::string, std::string>{};
  };
  auto conv = backend->CreateConversation(options);
  CancelSource cancel;
  ASSERT_TRUE(Send(*conv, kImageMsg, io, cancel.Token()).response.ok());
  EXPECT_FALSE(Send(*conv, R"({"role":"user","content":"second"})", io, cancel.Token()).response.ok());
  ASSERT_TRUE(Send(*conv, R"({"role":"user","content":"third"})", io, cancel.Token()).response.ok());
  const auto messages = json::parse(http.requests().back().body)["messages"];
  ASSERT_EQ(messages.size(), 3u);  // first user, its answer, accepted third user
  EXPECT_EQ(messages[0]["content"][1]["text"], "[图片已失效]");
  EXPECT_EQ(messages.back()["content"], "third");
  for (const auto& message : messages) {
    EXPECT_NE(message["content"], "second")
        << "a rejected text turn must never be replayed to the model";
  }
  EXPECT_EQ(calls, 2);
}

TEST(OpenAiChatBackendTest, ResolverTransportFailureDoesNotRetainPlainTurn) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("first")}},
                                {.frames = {TextFrame("third")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  int calls = 0;
  ChatConversationOptions options;
  options.image_ref_resolver = [&calls](std::vector<std::string>)
      -> asio::awaitable<absl::StatusOr<std::map<std::string, std::string>>> {
    if (++calls == 2) co_return absl::UnavailableError("backend offline");
    co_return std::map<std::string, std::string>{{"k1", "https://cos/k1"}};
  };
  auto conv = backend->CreateConversation(options);
  CancelSource cancel;
  ASSERT_TRUE(Send(*conv, kImageMsg, io, cancel.Token()).response.ok());
  auto rejected = Send(*conv, R"({"role":"user","content":"second"})",
                       io, cancel.Token());
  EXPECT_EQ(rejected.response.status().code(), absl::StatusCode::kUnavailable);
  ASSERT_TRUE(Send(*conv, R"({"role":"user","content":"third"})",
                   io, cancel.Token()).response.ok());
  const auto messages = json::parse(http.requests().back().body)["messages"];
  ASSERT_EQ(messages.size(), 3u);
  EXPECT_EQ(messages.back()["content"], "third");
  EXPECT_EQ(messages[0]["content"][1]["image_url"]["url"], "https://cos/k1");
  EXPECT_EQ(calls, 3);
}

TEST(OpenAiChatBackendTest, ResolverTransportFailureDoesNotRetainIncomingImage) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("ok")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  ChatConversationOptions options;
  options.image_ref_resolver = [](std::vector<std::string>) -> asio::awaitable<absl::StatusOr<std::map<std::string, std::string>>> {
    co_return absl::UnavailableError("backend offline");
  };
  auto conv = backend->CreateConversation(options);
  CancelSource cancel;
  auto first = Send(*conv, kImageMsg, io, cancel.Token());
  EXPECT_EQ(first.response.status().code(), absl::StatusCode::kUnavailable);
  ASSERT_TRUE(Send(*conv, R"({"role":"user","content":"retry text"})", io, cancel.Token()).response.ok());
  EXPECT_EQ(json::parse(http.requests()[0].body)["messages"].size(), 1u);
}

TEST(OpenAiChatBackendTest, SessionImageLimitRejectsTwentyFirstAndRollsBack) {
  asio::io_context io;
  std::vector<testing::FakeHttpTurn> turns(22);
  testing::FakeHttpClient http(turns);
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  int calls = 0;
  ChatConversationOptions options;
  options.image_ref_resolver = [&calls](std::vector<std::string> keys) -> asio::awaitable<absl::StatusOr<std::map<std::string, std::string>>> {
    ++calls;
    std::map<std::string, std::string> urls;
    for (const auto& key : keys) urls[key] = "https://cos/" + key;
    co_return urls;
  };
  auto conv = backend->CreateConversation(options);
  CancelSource cancel;
  for (int i = 0; i < 20; ++i) {
    auto message = json{{"role", "user"}, {"content", json::array({{{"type", "image_ref"}, {"key", std::to_string(i)}}})}}.dump();
    ASSERT_TRUE(Send(*conv, message, io, cancel.Token()).response.ok());
  }
  auto overflow = Send(*conv, kImageMsg, io, cancel.Token());
  EXPECT_FALSE(overflow.response.ok());
  EXPECT_EQ(calls, 20);
  ASSERT_TRUE(Send(*conv, R"({"role":"user","content":"still works"})", io, cancel.Token()).response.ok());
  EXPECT_EQ(http.requests().size(), 21u);
}
ChatConversationOptions WithSystem(std::string_view text) {
  ChatConversationOptions o;
  o.system_message_json =
      std::string(R"([{"type":"text","text":")") + std::string(text) + R"("}])";
  return o;
}

constexpr char kUserMessage[] =
    R"({"role":"user","content":[{"type":"text","text":"hi"}]})";

TEST(OpenAiToolExchangeTest, AppendsOnePairedExchangeToTheNextRequest) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("next")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(WithSystem("be brief"));
  ASSERT_TRUE(conv->SupportsToolExchange());
  const char* args = R"({"source":3})";
  const char* result = R"({"queued":true})";
  ASSERT_TRUE(conv->AppendToolExchange("card_1", "run_action", args, result).ok());
  ASSERT_TRUE(conv->AppendToolExchange("card_1", "run_action", args, result).ok());
  EXPECT_TRUE(absl::IsAlreadyExists(
      conv->AppendToolExchange("card_1", "run_action", args, "{}")));
  EXPECT_TRUE(http.requests().empty());
  CancelSource cancel;
  ASSERT_TRUE(Send(*conv, kUserMessage, io, cancel.Token()).response.ok());
  auto messages = json::parse(http.requests().front().body)["messages"];
  ASSERT_EQ(messages.size(), 4u);
  EXPECT_EQ(messages[1]["tool_calls"][0]["function"]["arguments"], args);
  EXPECT_EQ(messages[1]["tool_calls"][0]["function"]["name"], "run_action");
  EXPECT_EQ(messages[2]["content"], result);
  EXPECT_EQ(messages[2]["tool_call_id"], messages[1]["tool_calls"][0]["id"]);
}

TEST(OpenAiForkHistoryTest, SupportsHistoryFork) {
  asio::io_context io;
  testing::FakeHttpClient http({});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});
  EXPECT_TRUE(conv->SupportsHistoryFork());
}

TEST(OpenAiForkHistoryTest, ExportHistoryOmitsTheSystemMessage) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("Hello")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(WithSystem("be brief"));
  CancelSource cancel;
  ASSERT_TRUE(
      Send(*conv, kUserMessage, io, cancel.Token()).response.ok());

  auto history = conv->ExportHistory();
  ASSERT_TRUE(history.ok()) << history.status();
  auto msgs = json::parse(*history);
  ASSERT_TRUE(msgs.is_array());
  ASSERT_EQ(msgs.size(), 2u);
  EXPECT_EQ(msgs[0]["role"], "user");
  EXPECT_EQ(msgs[1]["role"], "assistant");
}

TEST(OpenAiForkHistoryTest, ImportHistoryInsertsAfterTheSystemMessage) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("next")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(WithSystem("be brief"));
  ASSERT_TRUE(conv->ImportHistory(
      R"([{"role":"user","content":"old"},)"
      R"({"role":"assistant","content":"yes"}])")
                  .ok());

  CancelSource cancel;
  ASSERT_TRUE(
      Send(*conv, kUserMessage, io, cancel.Token()).response.ok());

  ASSERT_EQ(http.requests().size(), 1u);
  const auto body = json::parse(http.requests()[0].body);
  const auto& msgs = body["messages"];
  ASSERT_EQ(msgs.size(), 4u);
  EXPECT_EQ(msgs[0]["role"], "system");
  EXPECT_EQ(msgs[1]["content"], "old");
  EXPECT_EQ(msgs[2]["role"], "assistant");
  EXPECT_EQ(msgs[3]["content"], "hi");
}

TEST(OpenAiForkHistoryTest, ExportThenImportRoundTripsTheSettledTurns) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("one")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto parent = backend->CreateConversation(WithSystem("be brief"));
  CancelSource cancel;
  ASSERT_TRUE(Send(*parent, kUserMessage, io, cancel.Token()).response.ok());

  auto exported = parent->ExportHistory();
  ASSERT_TRUE(exported.ok()) << exported.status();

  testing::FakeHttpClient child_http({{.frames = {TextFrame("two")}}});
  auto child_backend = OpenAiChatBackend::Create(TestOptions(), child_http);
  auto child = child_backend->CreateConversation(WithSystem("be brief"));
  ASSERT_TRUE(child->ImportHistory(*exported).ok());
  ASSERT_TRUE(Send(*child, kUserMessage, io, cancel.Token()).response.ok());

  const auto body = json::parse(child_http.requests()[0].body);
  const auto& msgs = body["messages"];
  ASSERT_EQ(msgs.size(), 4u);
  EXPECT_EQ(msgs[0]["role"], "system");
  EXPECT_EQ(msgs[1]["content"], "hi");
  EXPECT_EQ(msgs[2]["content"], "one");
  EXPECT_EQ(msgs[3]["content"], "hi");
}

TEST(OpenAiForkHistoryTest, ImportHistoryRejectsNonArraysAndIllegalMessages) {
  asio::io_context io;
  testing::FakeHttpClient http({});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});

  auto object = conv->ImportHistory(R"({"role":"user","content":"x"})");
  EXPECT_TRUE(absl::IsInvalidArgument(object));
  auto no_role = conv->ImportHistory(R"([{"content":"x"}])");
  EXPECT_TRUE(absl::IsInvalidArgument(no_role));
  auto not_object = conv->ImportHistory(R"(["x"])");
  EXPECT_TRUE(absl::IsInvalidArgument(not_object));
  // An empty array is a no-op, not an error.
  EXPECT_TRUE(conv->ImportHistory("[]").ok());
}

TEST(OpenAiForkHistoryTest, ImportHistoryIsRejectedAfterTheFirstSend) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("Hello")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});
  CancelSource cancel;
  ASSERT_TRUE(Send(*conv, kUserMessage, io, cancel.Token()).response.ok());

  auto late =
      conv->ImportHistory(R"([{"role":"user","content":"old"}])");
  EXPECT_TRUE(absl::IsFailedPrecondition(late));
}

TEST(OpenAiForkHistoryTest, ExportRejectsAnUnpairedHistoryItCannotClean) {
  asio::io_context io;
  testing::FakeHttpClient http({});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});
  // An orphan tool result in the middle of the history is not a dangling
  // tail, so it must be reported rather than silently exported.
  ASSERT_TRUE(conv->ImportHistory(
      R"([{"role":"user","content":"hi"},)"
      R"({"role":"tool","tool_call_id":"ghost","content":"{}"},)"
      R"({"role":"assistant","content":"x"}])")
                  .ok());
  auto history = conv->ExportHistory();
  EXPECT_TRUE(absl::IsInvalidArgument(history.status()));
}

}  // namespace
}  // namespace agentflow::openai
namespace agentflow::openai {
namespace {

class StubConversation : public IConversation {
 public:
  using IConversation::SendAsync;

  asio::awaitable<absl::StatusOr<std::string>> SendAsync(
      std::string, const TokenSink&, const CancelToken&) override {
    co_return absl::StatusOr<std::string>(std::string("{}"));
  }
  void Cancel() override {}
};

TEST(IConversationTest, UpdateToolsDefaultsToUnimplemented) {
  StubConversation conv;
  const absl::Status status = conv.UpdateTools("[]");
  EXPECT_EQ(status.code(), absl::StatusCode::kUnimplemented);
  EXPECT_NE(std::string(status.message()).find("tool update unsupported"),
            std::string::npos);
}

TEST(IConversationTest,
     DefaultSendOptionsDelegatesAndNonDefaultOverridesOrSyntheticInjectFailCleanly) {
  asio::io_context io;
  StubConversation conv;
  CancelSource cancel;

  // Default SendOptions delegates transparently to 3-arg SendAsync.
  EXPECT_TRUE(
      SendWithOptions(conv, kUserMessage, SendOptions{}, io, cancel.Token())
          .response.ok());

  // Invalid model_override fails validation with InvalidArgument.
  EXPECT_TRUE(absl::IsInvalidArgument(
      SendWithOptions(conv, kUserMessage,
                      SendOptions{.model_override = "bad model"}, io,
                      cancel.Token())
          .response.status()));

  // Valid non-empty model_override or allow_tools=false is rejected with
  // Unimplemented rather than silently ignored.
  EXPECT_TRUE(absl::IsUnimplemented(
      SendWithOptions(conv, kUserMessage,
                      SendOptions{.model_override = "other-model"}, io,
                      cancel.Token())
          .response.status()));
  EXPECT_TRUE(absl::IsUnimplemented(
      SendWithOptions(conv, kUserMessage, SendOptions{.allow_tools = false}, io,
                      cancel.Token())
          .response.status()));

  EXPECT_FALSE(conv.SupportsSyntheticToolExchange());
  EXPECT_TRUE(absl::IsUnimplemented(
      conv.InjectSyntheticToolExchange("c1", "fn", "{}", "{}")));
}

TEST(OpenAiChatBackendTest, UpdateToolsAppliesToTheNextRequest) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {TextFrame("one")}},
      {.frames = {TextFrame("two")}},
  });
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  ChatConversationOptions opts;
  opts.tools_json =
      R"([{"type":"function","function":{"name":"old","description":"",)"
      R"("parameters":{"type":"object","properties":{}}}}])";
  auto conv = backend->CreateConversation(std::move(opts));
  CancelSource cancel;

  ASSERT_TRUE(Send(*conv,
                   R"({"role":"user","content":[{"type":"text","text":"hi"}]})",
                   io, cancel.Token())
                  .response.ok());
  const json first = json::parse(http.requests()[0].body);
  ASSERT_TRUE(first.contains("tools"));
  EXPECT_EQ(first["tools"][0]["function"]["name"], "old");

  EXPECT_TRUE(conv->UpdateTools(
                  R"([{"type":"function","function":{"name":"new",)"
                  R"("description":"","parameters":{"type":"object","properties":{}}}}])")
                  .ok());

  ASSERT_TRUE(Send(*conv,
                   R"({"role":"user","content":[{"type":"text","text":"again"}]})",
                   io, cancel.Token())
                  .response.ok());
  const json second = json::parse(http.requests()[1].body);
  ASSERT_TRUE(second.contains("tools"));
  EXPECT_EQ(second["tools"][0]["function"]["name"], "new");
}

TEST(OpenAiChatBackendTest, UpdateToolsRejectsInvalidJsonAndKeepsTheOldTools) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("ok")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  ChatConversationOptions opts;
  opts.tools_json =
      R"([{"type":"function","function":{"name":"keep","description":"",)"
      R"("parameters":{"type":"object","properties":{}}}}])";
  auto conv = backend->CreateConversation(std::move(opts));

  EXPECT_EQ(conv->UpdateTools("not json").code(),
            absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(conv->UpdateTools(R"({"tools":[]})").code(),
            absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(conv->UpdateTools(R"([1])").code(),
            absl::StatusCode::kInvalidArgument);

  CancelSource cancel;
  ASSERT_TRUE(Send(*conv,
                   R"({"role":"user","content":[{"type":"text","text":"hi"}]})",
                   io, cancel.Token())
                  .response.ok());
  const json body = json::parse(http.requests()[0].body);
  ASSERT_TRUE(body.contains("tools"));
  EXPECT_EQ(body["tools"][0]["function"]["name"], "keep");

  // An empty array is a valid update: it advertises no tools.
  EXPECT_TRUE(conv->UpdateTools("[]").ok());
}

TEST(OpenAiChatBackendTest,
     SendOptionsSingleTurnModelAndToolOverridesDoNotMutateStickyState) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {TextFrame("turn1")}},
      {.frames = {TextFrame("turn2")}},
      {.frames = {TextFrame("turn3")}},
  });
  auto opts = TestOptions();
  opts.model = "deepseek-chat";
  opts.strict_tools = true;
  auto backend = OpenAiChatBackend::Create(opts, http);

  ChatConversationOptions conv_opts = WithSystem("Static Prefix Prompt v1");
  conv_opts.tools_json =
      R"([{"type":"function","function":{"name":"lookup","description":"Lookup",)"
      R"("parameters":{"type":"object","properties":{"id":{"type":"string"}}}}}])";
  auto conv = backend->CreateConversation(std::move(conv_opts));
  CancelSource cancel;

  // Invalid per-turn model_override is rejected before touching HTTP or history.
  auto bad = SendWithOptions(
      *conv, kUserMessage, SendOptions{.model_override = "bad\nmodel"}, io,
      cancel.Token());
  EXPECT_TRUE(absl::IsInvalidArgument(bad.response.status()));
  EXPECT_EQ(http.attempts(), 0);
  // ImportHistory still works because the rejected call did not start the session.
  EXPECT_TRUE(conv->ImportHistory("[]").ok());

  // Turn 1: single-turn model_override to non-DeepSeek model WITH tools allowed.
  ASSERT_TRUE(SendWithOptions(*conv, kUserMessage,
                              SendOptions{.model_override = "gemini-2.5-pro",
                                          .allow_tools = true},
                              io, cancel.Token())
                  .response.ok());

  // Turn 2: single-turn allow_tools=false (text-only triage turn).
  ASSERT_TRUE(SendWithOptions(
                  *conv,
                  R"({"role":"user","content":[{"type":"text","text":"quiet"}]})",
                  SendOptions{.allow_tools = false}, io, cancel.Token())
                  .response.ok());

  // Turn 3: default SendOptions reverts to sticky model ("deepseek-chat") and
  // sticky tools_json.
  ASSERT_TRUE(
      Send(*conv,
           R"({"role":"user","content":[{"type":"text","text":"normal"}]})", io,
           cancel.Token())
          .response.ok());

  ASSERT_EQ(http.requests().size(), 3u);
  const json req1 = json::parse(http.requests()[0].body);
  const json req2 = json::parse(http.requests()[1].body);
  const json req3 = json::parse(http.requests()[2].body);

  EXPECT_EQ(req1["model"], "gemini-2.5-pro");
  ASSERT_TRUE(req1.contains("tools"));
  // Non-DeepSeek override must not normalize DeepSeek strict schema.
  EXPECT_FALSE(req1["tools"][0]["function"].contains("strict"));

  EXPECT_EQ(req2["model"], "deepseek-chat");
  EXPECT_FALSE(req2.contains("tools"));

  EXPECT_EQ(req3["model"], "deepseek-chat");
  ASSERT_TRUE(req3.contains("tools"));
  EXPECT_EQ(req3["tools"][0]["function"]["strict"], true);

  // System prompt stays byte-for-byte identical across all 3 turns.
  EXPECT_EQ(req1["messages"][0].dump(), req2["messages"][0].dump());
  EXPECT_EQ(req2["messages"][0].dump(), req3["messages"][0].dump());
}

TEST(OpenAiChatBackendTest,
     InjectSyntheticToolExchangePreservesStaticSystemPromptAndPairsCleanly) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {TextFrame("baseline")}},
      {.frames = {TextFrame("after_warmup")}},
  });

  const std::string kStaticPrompt =
      "You are ZenAgent System 2. Static prefix cache anchor: [0xCAFEBABE].";
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto baseline_conv =
      backend->CreateConversation(WithSystem(kStaticPrompt));
  auto warmup_conv =
      backend->CreateConversation(WithSystem(kStaticPrompt));

  ASSERT_TRUE(warmup_conv->SupportsSyntheticToolExchange());

  // Input validation rejects malformed identifiers or non-object args_json.
  EXPECT_TRUE(absl::IsInvalidArgument(
      warmup_conv->InjectSyntheticToolExchange("", "load_skill", "{}", "ok")));
  EXPECT_TRUE(absl::IsInvalidArgument(warmup_conv->InjectSyntheticToolExchange(
      "bad id", "load_skill", "{}", "ok")));
  EXPECT_TRUE(absl::IsInvalidArgument(
      warmup_conv->InjectSyntheticToolExchange("c1", "", "{}", "ok")));
  EXPECT_TRUE(absl::IsInvalidArgument(warmup_conv->InjectSyntheticToolExchange(
      "c1", "load_skill", "not-json", "ok")));
  EXPECT_TRUE(absl::IsInvalidArgument(warmup_conv->InjectSyntheticToolExchange(
      "c1", "load_skill", "[1,2]", "ok")));

  // Pre-Turn warmup: inject both a plain-text skill body and a JSON data lookup.
  const char* skill_args = R"({"name":"git-workflow"})";
  const char* skill_body = "Skill directory: git-workflow/\n\n# Git Rules";
  ASSERT_TRUE(warmup_conv
                  ->InjectSyntheticToolExchange("warmup_skill_1", "load_skill",
                                                skill_args, skill_body)
                  .ok());
  // Exact replay with identical call_id + payload is idempotent.
  ASSERT_TRUE(warmup_conv
                  ->InjectSyntheticToolExchange("warmup_skill_1", "load_skill",
                                                skill_args, skill_body)
                  .ok());
  // Conflicting payload on the same call_id fails with AlreadyExists.
  EXPECT_TRUE(absl::IsAlreadyExists(warmup_conv->InjectSyntheticToolExchange(
      "warmup_skill_1", "load_skill", skill_args, "different result")));

  const char* data_args = R"({"user_id":"u42"})";
  const char* data_result = R"({"tier":"pro","quota":100})";
  ASSERT_TRUE(warmup_conv
                  ->InjectSyntheticToolExchange("warmup_data_2", "fetch_profile",
                                                data_args, data_result)
                  .ok());
  EXPECT_EQ(http.attempts(), 0);

  CancelSource cancel;
  ASSERT_TRUE(
      Send(*baseline_conv, kUserMessage, io, cancel.Token()).response.ok());
  ASSERT_TRUE(
      Send(*warmup_conv, kUserMessage, io, cancel.Token()).response.ok());

  ASSERT_EQ(http.requests().size(), 2u);
  const json baseline_msgs = json::parse(http.requests()[0].body)["messages"];
  const json warmup_msgs = json::parse(http.requests()[1].body)["messages"];

  // Byte-level Prefix KV Cache check: messages[0] is identical to a non-warmed
  // conversation.
  // Wire request for warmup_conv Turn 1 carries:
  //   [0] system, [1] assistant(warmup_skill_1), [2] tool(warmup_skill_1),
  //   [3] assistant(warmup_data_2), [4] tool(warmup_data_2), [5] user("hi").
  ASSERT_GE(baseline_msgs.size(), 1u);
  ASSERT_EQ(warmup_msgs.size(), 6u);
  EXPECT_EQ(baseline_msgs[0].dump(), warmup_msgs[0].dump());
  EXPECT_EQ(warmup_msgs[0]["role"], "system");
  EXPECT_EQ(warmup_msgs[0]["content"], kStaticPrompt);

  EXPECT_EQ(warmup_msgs[1]["role"], "assistant");
  EXPECT_TRUE(warmup_msgs[1]["content"].is_null());
  EXPECT_EQ(warmup_msgs[1]["tool_calls"][0]["id"], "warmup_skill_1");
  EXPECT_EQ(warmup_msgs[1]["tool_calls"][0]["type"], "function");
  EXPECT_EQ(warmup_msgs[1]["tool_calls"][0]["function"]["name"], "load_skill");
  EXPECT_EQ(warmup_msgs[1]["tool_calls"][0]["function"]["arguments"],
            skill_args);
  EXPECT_EQ(warmup_msgs[2]["role"], "tool");
  EXPECT_EQ(warmup_msgs[2]["tool_call_id"], "warmup_skill_1");
  EXPECT_EQ(warmup_msgs[2]["content"], skill_body);

  EXPECT_EQ(warmup_msgs[3]["role"], "assistant");
  EXPECT_EQ(warmup_msgs[3]["tool_calls"][0]["id"], "warmup_data_2");
  EXPECT_EQ(warmup_msgs[3]["tool_calls"][0]["function"]["name"],
            "fetch_profile");
  EXPECT_EQ(warmup_msgs[4]["role"], "tool");
  EXPECT_EQ(warmup_msgs[4]["tool_call_id"], "warmup_data_2");
  EXPECT_EQ(warmup_msgs[4]["content"], data_result);

  EXPECT_EQ(warmup_msgs[5]["role"], "user");
  EXPECT_EQ(warmup_msgs[5]["content"], "hi");

  // Forking history with synthetic exchanges exports a valid conversation prefix.
  auto exported = warmup_conv->ExportHistory();
  ASSERT_TRUE(exported.ok()) << exported.status();
  const json forked = json::parse(*exported);
  // 2*(assistant+tool) + user + assistant("after_warmup") = 6 settled messages.
  EXPECT_EQ(forked.size(), 6u);
}

TEST(OpenAiChatBackendTest,
     InjectSyntheticToolExchangeBetweenTurnsRepairsDanglingCalls) {
  asio::io_context io;
  // Turn 1 assistant emits an unanswered tool_call (e.g. turn aborted at max_iter).
  const std::string tool_call_frame =
      R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"dangling_1",)"
      R"("type":"function","function":{"name":"search","arguments":"{}"}}]}}]})";
  testing::FakeHttpClient http({
      {.frames = {tool_call_frame}},
      {.frames = {TextFrame("turn2_answer")}},
  });

  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(WithSystem("System Anchor"));
  CancelSource cancel;

  ASSERT_TRUE(Send(*conv, kUserMessage, io, cancel.Token()).response.ok());

  // Before Turn 2, Pre-Turn accelerator injects a synthetic warmup exchange.
  ASSERT_TRUE(conv->InjectSyntheticToolExchange(
                      "warmup_turn2", "read_context", R"({"k":"v"})",
                      R"({"found":true})")
                  .ok());

  ASSERT_TRUE(
      Send(*conv,
           R"({"role":"user","content":[{"type":"text","text":"turn 2"}]})", io,
           cancel.Token())
          .response.ok());

  ASSERT_EQ(http.requests().size(), 2u);
  const json msgs = json::parse(http.requests()[1].body)["messages"];
  // [0] system, [1] user("hi"), [2] assistant(dangling_1),
  // [3] tool(dangling_1 placeholder), [4] assistant(warmup_turn2),
  // [5] tool(warmup_turn2), [6] user("turn 2")
  ASSERT_EQ(msgs.size(), 7u);
  EXPECT_EQ(msgs[0]["role"], "system");
  EXPECT_EQ(msgs[0]["content"], "System Anchor");
  EXPECT_EQ(msgs[3]["role"], "tool");
  EXPECT_EQ(msgs[3]["tool_call_id"], "dangling_1");
  EXPECT_EQ(msgs[4]["tool_calls"][0]["id"], "warmup_turn2");
  EXPECT_EQ(msgs[5]["tool_call_id"], "warmup_turn2");
  EXPECT_EQ(msgs[6]["content"], "turn 2");
}

TEST(OpenAiChatBackendTest,
     InjectSyntheticToolExchangeSanitizesInvalidUtf8ResultWithoutPoisoningSession) {
  asio::io_context io;
  testing::FakeHttpClient http({{.frames = {TextFrame("recovered")}}});
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(WithSystem("Static Prompt"));

  // Truncated UTF-8 multi-byte sequence + stray 0xFF byte.
  const std::string bad_utf8 = std::string("prefix \xE4\xBD\xFF suffix");
  ASSERT_TRUE(conv->InjectSyntheticToolExchange("warmup_utf8", "read_file",
                                                R"({"path":"a.txt"})", bad_utf8)
                  .ok());

  CancelSource cancel;
  ASSERT_TRUE(Send(*conv, kUserMessage, io, cancel.Token()).response.ok());

  ASSERT_EQ(http.requests().size(), 1u);
  const json body = json::parse(http.requests()[0].body, nullptr, false);
  ASSERT_FALSE(body.is_discarded());
  ASSERT_EQ(body["messages"].size(), 4u);
  EXPECT_EQ(body["messages"][2]["role"], "tool");
  EXPECT_NE(body["messages"][2]["content"].get<std::string>().find("prefix "),
            std::string::npos);
  EXPECT_NE(body["messages"][2]["content"].get<std::string>().find(" suffix"),
            std::string::npos);

  auto exported = conv->ExportHistory();
  ASSERT_TRUE(exported.ok()) << exported.status();
  EXPECT_FALSE(json::parse(*exported, nullptr, false).is_discarded());
}

TEST(OpenAiChatBackendTest, PropagatesTraceHeadersAndEmitsTtftAndUsageTelemetry) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {
           R"({"model":"served-vision-v1","choices":[{"delta":{"content":"hi"}}]})",
           R"({"choices":[{"delta":{},"finish_reason":"stop"}]})",
           R"({"choices":[],"usage":{"prompt_tokens":120,"completion_tokens":15}})",
       }},
  });

  std::vector<json> logs;
  observability::ScopedLogSink sink([&](std::string_view line) {
    logs.push_back(json::parse(line));
  });

  auto opts = TestOptions();
  opts.model = "base-text-model";
  opts.vision_model = "vision-fallback-model";
  auto backend = OpenAiChatBackend::Create(opts, http);

  ChatConversationOptions conv_opts;
  conv_opts.trace_context.session_id = "sess_chat_1";
  conv_opts.trace_context.user_id = "user_42";
  conv_opts.image_ref_resolver =
      [](std::vector<std::string> keys)
      -> asio::awaitable<absl::StatusOr<std::map<std::string, std::string>>> {
    std::map<std::string, std::string> out;
    for (const auto& k : keys) out[k] = "https://cdn.example.com/" + k;
    co_return out;
  };
  auto conv = backend->CreateConversation(std::move(conv_opts));

  SendOptions send_opts;
  send_opts.trace_context.trace_id = "0123456789abcdef0123456789abcdef";
  send_opts.trace_context.traceparent =
      "00-0123456789abcdef0123456789abcdef-1122334455667788-01";
  send_opts.trace_context.req_id = "req_llm_1";
  send_opts.trace_context.turn_id = "turn_llm_1";

  CancelSource cancel;
  const auto res = SendWithOptions(
      *conv,
      R"({"role":"user","content":[{"type":"text","text":"look"},{"type":"image_ref","key":"img1"}]})",
      send_opts, io, cancel.Token());
  ASSERT_TRUE(res.response.ok()) << res.response.status();

  ASSERT_EQ(http.requests().size(), 1u);
  auto find_header = [&](std::string_view name) -> std::string {
    for (const auto& [k, v] : http.requests()[0].headers) {
      if (k == name) return v;
    }
    return {};
  };
  EXPECT_EQ(find_header("X-Request-Id"), "req_llm_1");
  EXPECT_EQ(find_header("traceparent"),
            "00-0123456789abcdef0123456789abcdef-1122334455667788-01");
  EXPECT_EQ(find_header("X-Turn-Id"), "turn_llm_1");

  ASSERT_FALSE(logs.empty());
  const auto it = std::find_if(logs.begin(), logs.end(), [](const json& j) {
    return j.value("event", "") == "llm.complete";
  });
  ASSERT_NE(it, logs.end());
  EXPECT_EQ(it->at("level"), "info");
  EXPECT_EQ(it->at("trace_id"), "0123456789abcdef0123456789abcdef");
  EXPECT_EQ(it->at("req_id"), "req_llm_1");
  EXPECT_EQ(it->at("turn_id"), "turn_llm_1");
  EXPECT_EQ(it->at("session_id"), "sess_chat_1");
  EXPECT_EQ(it->at("user_id"), "user_42");
  EXPECT_EQ(it->at("model"), "vision-fallback-model");
  EXPECT_EQ(it->at("configured_model"), "base-text-model");
  EXPECT_EQ(it->at("served_model"), "served-vision-v1");
  EXPECT_EQ(it->at("model_route"), "vision_fallback");
  EXPECT_EQ(it->at("prompt_tokens"), 120);
  EXPECT_EQ(it->at("completion_tokens"), 15);
  EXPECT_EQ(it->at("finish_reason"), "stop");
  EXPECT_EQ(it->at("retries"), 0);
  EXPECT_TRUE(it->contains("ttft_ms"));
  EXPECT_TRUE(it->contains("duration_ms"));
}

TEST(OpenAiChatBackendTest, LogsWarnLlmRetryOn429And5xxThenCompletes) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.status = absl::ResourceExhaustedError("HTTP 429: rate limited")},
      {.status = absl::UnavailableError("HTTP 503: upstream unavailable")},
      {.frames = {TextFrame("recovered")}},
  });

  std::vector<json> logs;
  observability::ScopedLogSink sink([&](std::string_view line) {
    logs.push_back(json::parse(line));
  });

  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});
  SendOptions send_opts;
  send_opts.trace_context.trace_id = "abcdef0123456789abcdef0123456789";
  send_opts.trace_context.req_id = "req_retry_1";
  send_opts.trace_context.turn_id = "turn_retry_1";

  CancelSource cancel;
  const auto res =
      SendWithOptions(*conv, R"({"role":"user","content":"retry me"})",
                      send_opts, io, cancel.Token());
  ASSERT_TRUE(res.response.ok()) << res.response.status();

  std::vector<json> retries;
  std::optional<json> complete;
  for (const auto& j : logs) {
    if (j.value("event", "") == "llm.retry") retries.push_back(j);
    if (j.value("event", "") == "llm.complete") complete = j;
  }
  ASSERT_EQ(retries.size(), 2u);
  EXPECT_EQ(retries[0].at("level"), "warn");
  EXPECT_EQ(retries[0].at("attempt"), 1);
  EXPECT_EQ(retries[0].at("status_code"), "RESOURCE_EXHAUSTED");
  EXPECT_EQ(retries[0].at("req_id"), "req_retry_1");
  EXPECT_EQ(retries[1].at("level"), "warn");
  EXPECT_EQ(retries[1].at("attempt"), 2);
  EXPECT_EQ(retries[1].at("status_code"), "UNAVAILABLE");
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->at("retries"), 2);
}

TEST(OpenAiChatBackendTest, PromptCacheAffinityHeaderAndKeySwitchesRespectDefaultsAndPrefixStability) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {TextFrame("off")}},
      {.frames = {TextFrame("on_header_and_key")}},
      {.frames = {TextFrame("custom_explicit_key")}},
  });

  auto find_header = [](const net::HttpRequest& req,
                        std::string_view name) -> std::string {
    for (const auto& [k, v] : req.headers) {
      if (k == name) return v;
    }
    return {};
  };

  // 1. Default off: neither x-session-affinity nor prompt_cache_key is sent.
  {
    auto backend = OpenAiChatBackend::Create(TestOptions(), http);
    ChatConversationOptions conv_opts;
    conv_opts.system_message_json =
        R"([{"type":"text","text":"Static system prompt."}])";
    conv_opts.trace_context.session_id = "sess_default_off";
    auto conv = backend->CreateConversation(std::move(conv_opts));

    CancelSource cancel;
    const auto res = Send(*conv, kUserMessage, io, cancel.Token());
    ASSERT_TRUE(res.response.ok()) << res.response.status();
    ASSERT_EQ(http.requests().size(), 1u);
    EXPECT_TRUE(find_header(http.requests()[0], "x-session-affinity").empty());
    const json body = json::parse(http.requests()[0].body);
    EXPECT_FALSE(body.contains("prompt_cache_key"));
    EXPECT_EQ(body["messages"][0]["content"], "Static system prompt.");
  }

  // 2. Both switches enabled: falls back to trace_context.session_id and keeps
  // prefix messages byte-for-byte unchanged.
  {
    auto opts = TestOptions();
    opts.prompt_cache.send_affinity_header = true;
    opts.prompt_cache.send_prompt_cache_key = true;
    auto backend = OpenAiChatBackend::Create(opts, http);

    ChatConversationOptions conv_opts;
    conv_opts.system_message_json =
        R"([{"type":"text","text":"Static system prompt."}])";
    conv_opts.trace_context.session_id = "sess_affinity_42";
    auto conv = backend->CreateConversation(std::move(conv_opts));

    CancelSource cancel;
    const auto res = Send(*conv, kUserMessage, io, cancel.Token());
    ASSERT_TRUE(res.response.ok()) << res.response.status();
    ASSERT_EQ(http.requests().size(), 2u);
    EXPECT_EQ(find_header(http.requests()[1], "x-session-affinity"),
              "sess_affinity_42");
    const json body = json::parse(http.requests()[1].body);
    EXPECT_EQ(body["prompt_cache_key"], "sess_affinity_42");
    EXPECT_EQ(body["messages"][0]["content"], "Static system prompt.");
  }

  // 3. Explicit prompt_cache_key and custom header name; unsafe CRLF value is
  // rejected for headers by RequestTraceContext::IsSafeHeaderValue.
  {
    auto opts = TestOptions();
    opts.prompt_cache.send_affinity_header = true;
    opts.prompt_cache.affinity_header_name = "X-Custom-Cache-Key";
    opts.prompt_cache.send_prompt_cache_key = true;
    auto backend = OpenAiChatBackend::Create(opts, http);

    ChatConversationOptions conv_opts;
    conv_opts.trace_context.session_id = "sess_ignored";
    conv_opts.prompt_cache_key = "explicit_cache_key_99";
    auto conv = backend->CreateConversation(std::move(conv_opts));

    CancelSource cancel;
    const auto res = Send(*conv, kUserMessage, io, cancel.Token());
    ASSERT_TRUE(res.response.ok()) << res.response.status();
    ASSERT_EQ(http.requests().size(), 3u);
    EXPECT_EQ(find_header(http.requests()[2], "X-Custom-Cache-Key"),
              "explicit_cache_key_99");
    const json body = json::parse(http.requests()[2].body);
    EXPECT_EQ(body["prompt_cache_key"], "explicit_cache_key_99");
  }
}

TEST(OpenAiChatBackendTest, EmitsCachedInputTokensInCanonicalAndTelemetryForBothFormats) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {
           TextFrame("openai_ok"),
           R"({"choices":[],"usage":{"prompt_tokens":400,"completion_tokens":20,"prompt_tokens_details":{"cached_tokens":320}}})",
       }},
      {.frames = {
           TextFrame("deepseek_ok"),
           R"({"choices":[],"usage":{"prompt_tokens":500,"completion_tokens":30,"prompt_cache_hit_tokens":450,"prompt_cache_miss_tokens":50}})",
       }},
  });

  std::vector<json> logs;
  observability::ScopedLogSink sink([&](std::string_view line) {
    logs.push_back(json::parse(line));
  });

  {
    auto opts = TestOptions();
    opts.provider = UsageProvider::kOpenAi;
    auto backend = OpenAiChatBackend::Create(opts, http);
    auto conv = backend->CreateConversation(ChatConversationOptions{});
    CancelSource cancel;
    const auto res = Send(*conv, kUserMessage, io, cancel.Token());
    ASSERT_TRUE(res.response.ok()) << res.response.status();
    const json canonical = json::parse(*res.response);
    EXPECT_EQ(canonical["usage"]["cached_input_tokens"], 320);
  }
  {
    auto opts = TestOptions();
    opts.provider = UsageProvider::kDeepSeek;
    auto backend = OpenAiChatBackend::Create(opts, http);
    auto conv = backend->CreateConversation(ChatConversationOptions{});
    CancelSource cancel;
    const auto res = Send(*conv, kUserMessage, io, cancel.Token());
    ASSERT_TRUE(res.response.ok()) << res.response.status();
    const json canonical = json::parse(*res.response);
    EXPECT_EQ(canonical["usage"]["cached_input_tokens"], 450);
  }

  std::vector<json> completes;
  for (const auto& j : logs) {
    if (j.value("event", "") == "llm.complete") completes.push_back(j);
  }
  ASSERT_EQ(completes.size(), 2u);
  EXPECT_EQ(completes[0].at("cached_input_tokens"), 320);
  EXPECT_EQ(completes[1].at("cached_input_tokens"), 450);
}

TEST(OpenAiChatBackendTest, SoftThresholdCompactionPreservesPrefixArchivesOldTurnsAndKeepsHistoryForkable) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {TextFrame(std::string(200, 'r'))}},
      {.frames = {TextFrame(std::string(200, 's'))}},
      {.frames = {TextFrame("final_after_compaction")}},
  });

  std::vector<json> logs;
  observability::ScopedLogSink sink([&](std::string_view line) {
    logs.push_back(json::parse(line));
  });

  std::vector<std::vector<json>> archived_batches;
  auto opts = TestOptions();
  opts.context_compaction.max_context_tokens = 250;  // soft threshold = 150
  opts.context_compaction.soft_threshold_ratio = 0.6;
  opts.context_compaction.keep_recent_turns = 1;
  opts.context_compaction.key_constraints = {"Preserve API compatibility"};
  opts.history_archive_callback = [&](const std::vector<json>& archived) {
    archived_batches.push_back(archived);
    return "archive://batch-" + std::to_string(archived_batches.size());
  };

  auto backend = OpenAiChatBackend::Create(opts, http);
  ChatConversationOptions conv_opts;
  conv_opts.system_message_json =
      R"([{"type":"text","text":"Immutable system prompt."}])";
  auto conv = backend->CreateConversation(std::move(conv_opts));

  CancelSource cancel;
  const std::string long_user_1 =
      R"({"role":"user","content":[{"type":"text","text":")" +
      std::string(240, 'x') + R"("}]})";
  const std::string long_user_2 =
      R"({"role":"user","content":[{"type":"text","text":")" +
      std::string(240, 'y') + R"("}]})";
  const std::string user_3 =
      R"({"role":"user","content":[{"type":"text","text":"turn 3 question"}]})";

  ASSERT_TRUE(Send(*conv, long_user_1, io, cancel.Token()).response.ok());
  ASSERT_TRUE(Send(*conv, long_user_2, io, cancel.Token()).response.ok());
  ASSERT_TRUE(Send(*conv, user_3, io, cancel.Token()).response.ok());

  ASSERT_FALSE(archived_batches.empty());

  // The 3rd request should carry the untouched system prompt at index 0,
  // followed by the compacted summary containing key constraints & archive ref,
  // followed by the recent turn.
  ASSERT_EQ(http.requests().size(), 3u);
  const json req3 = json::parse(http.requests()[2].body);
  ASSERT_GE(req3["messages"].size(), 3u);
  EXPECT_EQ(req3["messages"][0]["role"], "system");
  EXPECT_EQ(req3["messages"][0]["content"], "Immutable system prompt.");
  EXPECT_EQ(req3["messages"][1]["role"], "user");
  const std::string summary = req3["messages"][1]["content"].get<std::string>();
  EXPECT_NE(summary.find("[Compacted Conversation Summary]"), std::string::npos);
  EXPECT_NE(summary.find("Preserve API compatibility"), std::string::npos);
  EXPECT_NE(summary.find("Archive Ref: archive://batch-"), std::string::npos);
  EXPECT_EQ(req3["messages"].back()["content"], "turn 3 question");

  // ExportHistory runs ValidateForkableHistory internally and must succeed.
  const auto exported = conv->ExportHistory();
  ASSERT_TRUE(exported.ok()) << exported.status();

  const bool logged_compaction = std::any_of(
      logs.begin(), logs.end(), [](const json& j) {
        return j.value("event", "") == "llm.context_compacted";
      });
  EXPECT_TRUE(logged_compaction);
}

TEST(OpenAiChatBackendTest, CompactionClampsKeepRecentTurnsToPreserveActiveTurn) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {TextFrame(std::string(200, 'a'))}},
      {.frames = {TextFrame("ok_turn_2")}},
  });

  auto opts = TestOptions();
  opts.context_compaction.max_context_tokens = 150;
  opts.context_compaction.soft_threshold_ratio = 0.6;
  opts.context_compaction.keep_recent_turns = 0;  // Must be clamped to >= 1.

  auto backend = OpenAiChatBackend::Create(opts, http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});

  CancelSource cancel;
  const std::string user_1 =
      R"({"role":"user","content":[{"type":"text","text":")" +
      std::string(240, 'u') + R"("}]})";
  const std::string active_turn_text = "active turn must survive compaction";
  const std::string user_2 =
      R"({"role":"user","content":[{"type":"text","text":")" +
      active_turn_text + R"("}]})";

  ASSERT_TRUE(Send(*conv, user_1, io, cancel.Token()).response.ok());
  ASSERT_TRUE(Send(*conv, user_2, io, cancel.Token()).response.ok());

  ASSERT_EQ(http.requests().size(), 2u);
  const json req2 = json::parse(http.requests()[1].body);
  ASSERT_GE(req2["messages"].size(), 2u);
  EXPECT_EQ(req2["messages"].back()["role"], "user");
  EXPECT_EQ(req2["messages"].back()["content"], active_turn_text);
}

TEST(OpenAiChatBackendTest, CancelledOrImageRefRejectedSendDoesNotInvokeArchiveOrCompaction) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {TextFrame(std::string(200, 'a'))}},
  });

  std::vector<json> logs;
  observability::ScopedLogSink sink([&](std::string_view line) {
    logs.push_back(json::parse(line));
  });

  int archive_calls = 0;
  auto opts = TestOptions();
  opts.context_compaction.max_context_tokens = 150;
  opts.context_compaction.soft_threshold_ratio = 0.6;
  opts.context_compaction.keep_recent_turns = 1;
  opts.history_archive_callback = [&](const std::vector<json>&) {
    ++archive_calls;
    return std::string("archive://should-not-run");
  };

  auto backend = OpenAiChatBackend::Create(opts, http);
  ChatConversationOptions conv_opts;
  conv_opts.image_ref_resolver =
      [](std::vector<std::string>)
      -> asio::awaitable<absl::StatusOr<std::map<std::string, std::string>>> {
    co_return absl::UnavailableError("storage down");
  };
  auto conv = backend->CreateConversation(std::move(conv_opts));

  // Turn 1 succeeds and fills context past soft threshold.
  CancelSource active_cancel;
  const std::string long_user_1 =
      R"({"role":"user","content":[{"type":"text","text":")" +
      std::string(240, 'x') + R"("}]})";
  ASSERT_TRUE(Send(*conv, long_user_1, io, active_cancel.Token()).response.ok());
  EXPECT_EQ(archive_calls, 0);

  // Pre-cancelled turn 2 must NOT archive or mutate history.
  CancelSource pre_cancelled;
  pre_cancelled.Cancel();
  const auto cancelled_res =
      Send(*conv, kUserMessage, io, pre_cancelled.Token());
  EXPECT_EQ(cancelled_res.response.status().code(), absl::StatusCode::kCancelled);
  EXPECT_EQ(archive_calls, 0);

  // Turn 2 with failing image_ref_resolver must NOT archive or log compaction.
  const auto rejected_res = Send(
      *conv,
      R"({"role":"user","content":[{"type":"text","text":"see"},{"type":"image_ref","key":"missing_img"}]})",
      io, active_cancel.Token());
  EXPECT_FALSE(rejected_res.response.ok());
  EXPECT_EQ(archive_calls, 0);

  const bool logged_compaction = std::any_of(
      logs.begin(), logs.end(), [](const json& j) {
        return j.value("event", "") == "llm.context_compacted";
      });
  EXPECT_FALSE(logged_compaction);
}

TEST(OpenAiChatBackendTest,
     ObservationMaskingInSingleTurnToolLoopEmitsMetricsAndPreservesPrefix) {
  auto tool_call_frame = [](const std::string& id, const std::string& name,
                            const std::string& args) {
    json f = {
        {"choices",
         json::array({{{"delta",
                        {{"tool_calls",
                          json::array({{{"index", 0},
                                        {"id", id},
                                        {"type", "function"},
                                        {"function",
                                         {{"name", name},
                                          {"arguments", args}}}}})}}},
                       {"finish_reason", "tool_calls"}}})}};
    return f.dump();
  };

  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {tool_call_frame("c1", "read_file", R"({"path":"SKILL.md"})")}},
      {.frames = {tool_call_frame("c2", "run_sandbox", R"({"step":2})")}},
      {.frames = {tool_call_frame("c3", "run_sandbox", R"({"step":3})")}},
      {.frames = {TextFrame("all done")}},
  });

  std::vector<json> logs;
  observability::ScopedLogSink sink([&](std::string_view line) {
    logs.push_back(json::parse(line));
  });

  auto opts = TestOptions();
  opts.context_compaction.max_context_tokens = 1200;  // soft threshold = 720
  opts.context_compaction.soft_threshold_ratio = 0.6;
  opts.context_compaction.keep_recent_turns = 4;  // single turn only
  opts.context_compaction.enable_observation_masking = true;
  opts.context_compaction.protect_recent_tool_batches = 1;
  opts.context_compaction.protect_recent_tool_tokens = 100;
  opts.context_compaction.min_tool_prune_tokens = 400;
  opts.context_compaction.min_maskable_tool_chars = 512;

  auto backend = OpenAiChatBackend::Create(opts, http);
  ChatConversationOptions conv_opts;
  conv_opts.system_message_json =
      R"([{"type":"text","text":"Immutable system prefix."}])";
  auto conv = backend->CreateConversation(std::move(conv_opts));

  CancelSource cancel;
  ASSERT_TRUE(Send(*conv,
                   R"({"role":"user","content":[{"type":"text","text":"run pipeline"}]})",
                   io, cancel.Token())
                  .response.ok());

  auto make_tool_send = [](const std::string& id, const std::string& payload) {
    json msg = {
        {"role", "tool"},
        {"content",
         json::array({{{"id", id}, {"response", {{"value", payload}}}}})},
    };
    return msg.dump();
  };

  const std::string payload1 = "skill header\n" + std::string(2000, 'a');
  const std::string payload2 = "step 2 log\n" + std::string(2000, 'b');
  const std::string payload3 = "step 3 log\n" + std::string(1000, 'c');

  ASSERT_TRUE(Send(*conv, make_tool_send("c1", payload1), io, cancel.Token())
                  .response.ok());
  ASSERT_TRUE(Send(*conv, make_tool_send("c2", payload2), io, cancel.Token())
                  .response.ok());
  ASSERT_TRUE(Send(*conv, make_tool_send("c3", payload3), io, cancel.Token())
                  .response.ok());

  // Final request must preserve system prompt verbatim, mask c1 & c2, and
  // keep protected recent tool result c3 verbatim.
  ASSERT_EQ(http.requests().size(), 4u);
  const json req4 = json::parse(http.requests()[3].body);
  ASSERT_GE(req4["messages"].size(), 2u);
  EXPECT_EQ(req4["messages"][0]["role"], "system");
  EXPECT_EQ(req4["messages"][0]["content"], "Immutable system prefix.");

  auto find_tool = [&](const std::string& id) -> std::string {
    for (const auto& m : req4["messages"]) {
      if (m.value("role", "") == "tool" && m.value("tool_call_id", "") == id) {
        return m.at("content").get<std::string>();
      }
    }
    return {};
  };
  EXPECT_EQ(find_tool("c1").rfind("[Tool Output Masked", 0), 0u);
  EXPECT_EQ(find_tool("c2").rfind("[Tool Output Masked", 0), 0u);
  EXPECT_EQ(find_tool("c3"), payload3);

  // ExportHistory runs ValidateForkableHistory internally and must pass.
  const auto exported = conv->ExportHistory();
  ASSERT_TRUE(exported.ok()) << exported.status();

  // Structured compaction log includes masked_tool_messages & masked_tokens_saved.
  bool found_masked_log = false;
  for (const auto& j : logs) {
    if (j.value("event", "") == "llm.context_compacted" &&
        j.value("masked_tool_messages", 0) > 0 &&
        j.value("masked_tokens_saved", 0) > 0) {
      found_masked_log = true;
    }
  }
  EXPECT_TRUE(found_masked_log);
}

TEST(OpenAiChatBackendTest,
     CompactionPreservesHumanInstructionsIsolatesAsyncEventsAndLogsMetrics) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {TextFrame("ack turn 1")}},
      {.frames = {TextFrame("ack event 1")}},
      {.frames = {TextFrame("ack event 2")}},
      {.frames = {TextFrame("ack turn 2")}},
      {.frames = {TextFrame("final after compaction")}},
  });

  std::vector<json> logs;
  observability::ScopedLogSink sink([&](std::string_view line) {
    logs.push_back(json::parse(line));
  });

  auto opts = TestOptions();
  opts.context_compaction.max_context_tokens = 2000;  // soft threshold = 1200
  opts.context_compaction.soft_threshold_ratio = 0.6;
  opts.context_compaction.keep_recent_turns = 1;
  opts.context_compaction.max_snippet_chars = 80;
  opts.context_compaction.preserve_user_message_tokens = 16000;
  opts.history_archive_callback = [](const std::vector<json>&) {
    return std::string("archive://backend-zen-18");
  };

  auto backend = OpenAiChatBackend::Create(opts, http);
  ChatConversationOptions conv_opts;
  conv_opts.system_message_json =
      R"([{"type":"text","text":"Immutable system prefix ZEN-18."}])";
  auto conv = backend->CreateConversation(std::move(conv_opts));

  CancelSource cancel;
  const std::string long_human_rule =
      "核心创作规则：请全程保持暗黑赛博朋克色调，绝对不要出现白色背景，"
      "绝对不要在视频画面中叠加字幕，所有镜头维持2.5秒节奏并保留3秒黑场收尾。";
  auto make_user_send = [](const std::string& text) {
    return json{{"role", "user"},
                {"content", json::array({{{"type", "text"}, {"text", text}}})}}
        .dump();
  };

  ASSERT_TRUE(Send(*conv, make_user_send(long_human_rule), io, cancel.Token())
                  .response.ok());
  ASSERT_TRUE(
      Send(*conv,
           make_user_send("[async_event] shot 1 finished " +
                          std::string(2400, 'e')),
           io, cancel.Token())
          .response.ok());
  ASSERT_TRUE(
      Send(*conv,
           make_user_send("[async_event] shot 2 finished " +
                          std::string(2400, 'f')),
           io, cancel.Token())
          .response.ok());
  // Turn 2 (human) pushes human_turn_starts to 2 > keep_recent_turns(1) while
  // history exceeds soft threshold -> triggers Stage 2 compaction.
  ASSERT_TRUE(Send(*conv, make_user_send("真人第2轮：开始合成最终视频"), io,
                   cancel.Token())
                  .response.ok());

  ASSERT_GE(http.requests().size(), 4u);
  const json req4 = json::parse(http.requests()[3].body);
  ASSERT_GE(req4["messages"].size(), 3u);
  // Leading system prompt remains byte-for-byte identical.
  EXPECT_EQ(req4["messages"][0]["role"], "system");
  EXPECT_EQ(req4["messages"][0]["content"], "Immutable system prefix ZEN-18.");
  // Summary preserves full long_human_rule verbatim & includes gap annotation.
  const std::string summary = req4["messages"][1]["content"].get<std::string>();
  EXPECT_NE(summary.find("[Compacted Conversation Summary]"), std::string::npos);
  EXPECT_NE(summary.find(long_human_rule), std::string::npos);
  EXPECT_NE(summary.find("Omitted Range:"), std::string::npos);
  EXPECT_NE(summary.find("Archive Ref: archive://backend-zen-18"),
            std::string::npos);

  const auto exported = conv->ExportHistory();
  ASSERT_TRUE(exported.ok()) << exported.status();

  bool found_zen18_log = false;
  for (const auto& j : logs) {
    if (j.value("event", "") == "llm.context_compacted" &&
        j.value("preserved_user_messages", 0) >= 1 &&
        j.value("preserved_user_tokens", 0) > 0 &&
        j.value("isolated_synthetic_turns", 0) >= 2) {
      found_zen18_log = true;
    }
  }
  EXPECT_TRUE(found_zen18_log);
}

TEST(OpenAiChatBackendTest, ToolAttachedImagesSendsImageUrlAndTriggersVisionFallback) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {ToolCallFrame("call_read", "read")}},
      {.frames = {TextFrame("I see the chart.")}},
  });
  std::vector<json> logs;
  observability::ScopedLogSink sink([&](std::string_view line) {
    logs.push_back(json::parse(line));
  });

  auto opts = TestOptions();
  opts.model = "deepseek-chat";
  opts.model_family = ModelFamily::kDeepSeek;
  opts.vision_model = "gemini-vision-fallback";
  opts.vision_model_family = ModelFamily::kGemini4;
  auto backend = OpenAiChatBackend::Create(opts, http);

  std::vector<std::string> resolved_keys;
  ChatConversationOptions conv_opts;
  conv_opts.image_ref_resolver =
      [&resolved_keys](std::vector<std::string> keys)
      -> asio::awaitable<absl::StatusOr<std::map<std::string, std::string>>> {
    resolved_keys = keys;
    std::map<std::string, std::string> out;
    for (const auto& k : keys) out[k] = "https://cdn.example.com/" + k + "?sig=1";
    co_return out;
  };
  auto conv = backend->CreateConversation(std::move(conv_opts));
  CancelSource cancel;

  ASSERT_TRUE(Send(*conv, kUserMessage, io, cancel.Token()).response.ok());

  const std::string tool_msg = R"({
    "role": "tool",
    "content": [{"id": "call_read", "name": "read", "response": {"value": "{\"ok\":true}"}}],
    "attached_images": [{"key": "sandbox/chart.png", "label": "chart.png"}]
  })";
  auto turn2 = Send(*conv, tool_msg, io, cancel.Token());
  ASSERT_TRUE(turn2.response.ok()) << turn2.response.status();
  EXPECT_EQ(resolved_keys, (std::vector<std::string>{"sandbox/chart.png"}));

  ASSERT_EQ(http.requests().size(), 2u);
  const json req2 = json::parse(http.requests()[1].body);
  EXPECT_EQ(req2["model"], "gemini-vision-fallback");
  ASSERT_EQ(req2["messages"].size(), 4u);
  EXPECT_EQ(req2["messages"][0]["role"], "user");
  EXPECT_EQ(req2["messages"][1]["role"], "assistant");
  EXPECT_EQ(req2["messages"][2]["role"], "tool");
  EXPECT_EQ(req2["messages"][2]["tool_call_id"], "call_read");
  EXPECT_EQ(req2["messages"][3]["role"], "user");
  EXPECT_EQ(req2["messages"][3]["content"], json::parse(R"([
    {"type": "text", "text": "[Tool image attachment: chart.png]"},
    {"type": "image_url", "image_url": {"url": "https://cdn.example.com/sandbox/chart.png?sig=1"}}
  ])"));

  const bool logged_vision_fallback = std::any_of(
      logs.begin(), logs.end(), [](const json& j) {
        return j.value("event", "") == "llm.complete" &&
               j.value("model", "") == "gemini-vision-fallback" &&
               j.value("model_route", "") == "vision_fallback";
      });
  EXPECT_TRUE(logged_vision_fallback);
}

TEST(OpenAiChatBackendTest,
     ToolAttachedImagesSessionLimitRollbackPreservesPairedToolMessages) {
  asio::io_context io;
  std::vector<testing::FakeHttpTurn> turns(19);
  turns.push_back({.frames = {ToolCallFrame("call_img", "read")}});
  turns.push_back({.frames = {TextFrame("recovered")}});
  testing::FakeHttpClient http(turns);

  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  ChatConversationOptions options;
  options.image_ref_resolver =
      [](std::vector<std::string> keys)
      -> asio::awaitable<absl::StatusOr<std::map<std::string, std::string>>> {
    std::map<std::string, std::string> urls;
    for (const auto& k : keys) urls[k] = "https://cos/" + k;
    co_return urls;
  };
  auto conv = backend->CreateConversation(std::move(options));
  CancelSource cancel;

  // Fill session to 19 images.
  for (int i = 0; i < 19; ++i) {
    auto msg = json{
        {"role", "user"},
        {"content",
         json::array({{{"type", "image_ref"}, {"key", std::to_string(i)}}})}}
                   .dump();
    ASSERT_TRUE(Send(*conv, msg, io, cancel.Token()).response.ok());
  }
  // Turn 20: assistant requests a tool call.
  ASSERT_TRUE(Send(*conv, kUserMessage, io, cancel.Token()).response.ok());

  // Tool returns 2 attached images -> 19 + 2 = 21 > 20 -> rejected, but the
  // paired tool message MUST remain intact (only the trailing user image
  // attachment is rolled back).
  const std::string overflow_tool = R"({
    "role": "tool",
    "content": [{"id": "call_img", "name": "read", "response": {"value": "{\"real\":true}"}}],
    "attached_images": [
      {"key": "overflow_1", "label": "o1.png"},
      {"key": "overflow_2", "label": "o2.png"}
    ]
  })";
  auto overflow = Send(*conv, overflow_tool, io, cancel.Token());
  EXPECT_EQ(overflow.response.status().code(),
            absl::StatusCode::kInvalidArgument);

  // History must remain validly paired and forkable.
  auto exported = conv->ExportHistory();
  ASSERT_TRUE(exported.ok()) << exported.status();
  const json exported_msgs = json::parse(*exported);
  ASSERT_FALSE(exported_msgs.empty());
  EXPECT_EQ(exported_msgs.back()["role"], "tool");
  EXPECT_EQ(exported_msgs.back()["tool_call_id"], "call_img");
  EXPECT_EQ(exported_msgs.back()["content"], R"({"real":true})");

  // Follow-up plain text turn succeeds with real tool result preserved.
  auto next = Send(*conv, R"({"role":"user","content":"continue"})", io,
                   cancel.Token());
  ASSERT_TRUE(next.response.ok()) << next.response.status();
  const json last_req = json::parse(http.requests().back().body);
  const auto& msgs = last_req["messages"];
  ASSERT_GE(msgs.size(), 3u);
  EXPECT_EQ(msgs[msgs.size() - 2]["role"], "tool");
  EXPECT_EQ(msgs[msgs.size() - 2]["tool_call_id"], "call_img");
  EXPECT_EQ(msgs[msgs.size() - 2]["content"], R"({"real":true})");
  EXPECT_EQ(msgs.back()["role"], "user");
  EXPECT_EQ(msgs.back()["content"], "continue");
}

TEST(OpenAiChatBackendTest,
     ToolAttachedImagesResolverFailurePreservesPairedToolMessages) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {ToolCallFrame("call_img", "read")}},
      {.frames = {TextFrame("recovered")}},
  });
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  ChatConversationOptions options;
  options.image_ref_resolver =
      [](std::vector<std::string>)
      -> asio::awaitable<absl::StatusOr<std::map<std::string, std::string>>> {
    co_return absl::UnavailableError("signer offline");
  };
  auto conv = backend->CreateConversation(std::move(options));
  CancelSource cancel;

  ASSERT_TRUE(Send(*conv, kUserMessage, io, cancel.Token()).response.ok());

  const std::string tool_msg = R"({
    "role": "tool",
    "content": [{"id": "call_img", "name": "read", "response": {"value": "{\"real\":true}"}}],
    "attached_images": [{"key": "broken_img", "label": "b.png"}]
  })";
  auto fail = Send(*conv, tool_msg, io, cancel.Token());
  EXPECT_EQ(fail.response.status().code(), absl::StatusCode::kUnavailable);

  auto next = Send(*conv, R"({"role":"user","content":"continue"})", io,
                   cancel.Token());
  ASSERT_TRUE(next.response.ok()) << next.response.status();
  const json last_req = json::parse(http.requests().back().body);
  const auto& msgs = last_req["messages"];
  ASSERT_EQ(msgs.size(), 4u);
  EXPECT_EQ(msgs[2]["role"], "tool");
  EXPECT_EQ(msgs[2]["tool_call_id"], "call_img");
  EXPECT_EQ(msgs[2]["content"], R"({"real":true})");
  EXPECT_EQ(msgs[3]["role"], "user");
  EXPECT_EQ(msgs[3]["content"], "continue");
}

TEST(OpenAiChatBackendTest, AppendToolResultsAcceptsTrailingAttachedImages) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.frames = {ToolCallFrame("call_read", "read")}},
  });
  auto backend = OpenAiChatBackend::Create(TestOptions(), http);
  auto conv = backend->CreateConversation(ChatConversationOptions{});
  CancelSource cancel;

  ASSERT_TRUE(Send(*conv, kUserMessage, io, cancel.Token()).response.ok());

  const std::string tool_msg = R"({
    "role": "tool",
    "content": [{"id": "call_read", "name": "read", "response": {"value": "ok"}}],
    "attached_images": [{"key": "assets/a.png", "label": "a.png"}]
  })";
  ASSERT_TRUE(conv->AppendToolResults(tool_msg).ok());
  auto exported = conv->ExportHistory();
  ASSERT_TRUE(exported.ok()) << exported.status();
  const json msgs = json::parse(*exported);
  ASSERT_EQ(msgs.size(), 4u);
  EXPECT_EQ(msgs[2]["role"], "tool");
  EXPECT_EQ(msgs[3]["role"], "user");
  EXPECT_EQ(msgs[3]["content"][1]["type"], "image_ref");
  EXPECT_EQ(msgs[3]["content"][1]["key"], "assets/a.png");
}

TEST(OpenAiChatBackendTest,
     ObservationMaskingExitsVisionFallbackAfterToolAndUserImagesAgeOut) {
  asio::io_context io;
  testing::FakeHttpClient http({
      // Turn 1: user uploads image -> model calls read()
      {.frames = {ToolCallFrame("call_r0", "read")}},
      // Turn 1 tool result with attached image -> vision response
      {.frames = {TextFrame("Saw both images.")}},
      // Turn 2: text-only user turn -> model calls read() (text-only result)
      {.frames = {ToolCallFrame("call_r1", "read")}},
      // Turn 2 tool result (text-only) -> user/u1 still in recent 2 turns
      {.frames = {TextFrame("Read text file.")}},
      // Turn 3: text-only user turn -> triggers compaction; both old tool image
      // and Turn 1 user image age out -> exits vision_fallback to default model
      {.frames = {TextFrame("Pure text reply on default model.")}},
  });

  auto opts = TestOptions();
  opts.model = "deepseek-chat";
  opts.model_family = ModelFamily::kDeepSeek;
  opts.vision_model = "gemini-vision-fallback";
  opts.vision_model_family = ModelFamily::kGeneric;
  opts.context_compaction.max_context_tokens = 200;  // soft threshold = 120
  opts.context_compaction.soft_threshold_ratio = 0.6;
  opts.context_compaction.keep_recent_turns = 4;  // Stage 1 only
  opts.context_compaction.enable_observation_masking = true;
  opts.context_compaction.protect_recent_tool_batches = 1;
  opts.context_compaction.protect_recent_user_image_turns = 2;
  opts.context_compaction.min_tool_prune_tokens = 16000;
  auto backend = OpenAiChatBackend::Create(opts, http);

  ChatConversationOptions conv_opts;
  conv_opts.image_ref_resolver =
      [](std::vector<std::string> keys)
      -> asio::awaitable<absl::StatusOr<std::map<std::string, std::string>>> {
    std::map<std::string, std::string> out;
    for (const auto& k : keys) out[k] = "https://cdn.example.com/" + k;
    co_return out;
  };
  auto conv = backend->CreateConversation(std::move(conv_opts));
  CancelSource cancel;

  // Turn 1: user uploads image -> vision_fallback.
  const std::string turn1_user = R"({
    "role": "user",
    "content": [
      {"type": "text", "text": "Inspect this user frame"},
      {"type": "image_ref", "key": "user/u1.png"}
    ]
  })";
  ASSERT_TRUE(Send(*conv, turn1_user, io, cancel.Token()).response.ok());
  EXPECT_EQ(json::parse(http.requests()[0].body)["model"],
            "gemini-vision-fallback");

  // Turn 1 tool batch 0 returns an attached image -> vision_fallback.
  const std::string tool0 = R"({
    "role": "tool",
    "content": [{"id": "call_r0", "name": "read", "response": {"value": "{\"ok\":true}"}}],
    "attached_images": [{"key": "tool/t0.png", "label": "t0.png"}]
  })";
  ASSERT_TRUE(Send(*conv, tool0, io, cancel.Token()).response.ok());
  EXPECT_EQ(json::parse(http.requests()[1].body)["model"],
            "gemini-vision-fallback");

  // Turn 2: text-only user turn + text-only tool batch 1.
  // Turn 1's user/u1.png is still within protect_recent_user_image_turns = 2,
  // so Turn 2 stays on vision_fallback.
  ASSERT_TRUE(
      Send(*conv, R"({"role":"user","content":"Now read the config file"})", io,
           cancel.Token())
          .response.ok());
  const std::string tool1 = R"({
    "role": "tool",
    "content": [{"id": "call_r1", "name": "read", "response": {"value": "{\"ok\":true,\"note\":\"short\"}"}}]
  })";
  ASSERT_TRUE(Send(*conv, tool1, io, cancel.Token()).response.ok());
  EXPECT_EQ(json::parse(http.requests()[3].body)["model"],
            "gemini-vision-fallback");

  // Turn 3: text-only user turn pushes Turn 1 outside recent 2 human turns and
  // exceeds soft threshold (120 tokens). Both tool/t0.png and user/u1.png are
  // masked/archived to text placeholders, so request 5 exits vision_fallback.
  const std::string turn3_user =
      json{{"role", "user"},
           {"content", "Summarize all findings clearly in plain text. " +
                           std::string(200, 'x')}}
          .dump();
  ASSERT_TRUE(Send(*conv, turn3_user, io, cancel.Token()).response.ok());
  ASSERT_EQ(http.requests().size(), 5u);

  const json req5 = json::parse(http.requests()[4].body);
  EXPECT_EQ(req5["model"], "deepseek-chat");
  for (const auto& m : req5["messages"]) {
    EXPECT_TRUE(m["content"].is_string());
  }
  EXPECT_NE(req5["messages"][0]["content"].get<std::string>().find(
                "[User image archived: user/u1.png"),
            std::string::npos);
  EXPECT_NE(req5["messages"][3]["content"].get<std::string>().find(
                "[Tool image masked: tool/t0.png, call read() again if needed]"),
            std::string::npos);
}

}  // namespace
}  // namespace agentflow::openai
