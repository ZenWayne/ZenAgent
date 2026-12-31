// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/nodes/agent_node_step_tracker_test.cc
#include "agentflow/nodes/agent_node.h"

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
#include "agentflow/core/state.h"
#include "agentflow/observability/callback_event_emitter.h"
#include "agentflow/tools/native_fn_tool.h"
#include "agentflow/tools/tool_registry.h"
#include "agentflow/workflow/step_tracker.h"
#include "test_messages.pb.h"
#include "tests/support/fake_chat_backend.h"

namespace agentflow {
namespace {

using json = nlohmann::json;

AgentNodeConfig BaseConfig(std::shared_ptr<IChatBackend> backend,
                           asio::io_context& io) {
  AgentNodeConfig cfg;
  cfg.backend = std::move(backend);
  cfg.io_ctx = &io;
  cfg.system_prompt = "You are a helpful agent.";
  cfg.input_field = "user_query";
  cfg.output_field = "assistant_reply";
  cfg.stream_tokens = false;
  return cfg;
}

std::shared_ptr<ToolRegistry> RegistryWithEcho() {
  auto reg = std::make_shared<ToolRegistry>();
  reg->Register(std::make_shared<NativeFnTool>(
      ToolSchema{.name = "echo",
                 .description = "echo tool",
                 .params_json_schema = R"({"type":"object","properties":{}})"},
      [](std::string_view args, std::string_view,
         const CancelToken&) -> asio::awaitable<std::string> {
        co_return std::string(args);
      }));
  return reg;
}

State RunNode(AgentNodeConfig cfg, const std::string& query,
              asio::io_context& io) {
  AgentNode node(std::move(cfg));
  test::TestState raw;
  raw.set_user_query(query);
  CallbackEventEmitter emitter([](const proto::TraceEvent&) {});
  CancelSource cancel;
  auto fut = asio::co_spawn(
      io,
      [&]() -> asio::awaitable<State> {
        State state = State::From(std::move(raw));
        co_return co_await node.Run(std::move(state), cancel.Token(), emitter);
      },
      asio::use_future);
  io.run();
  return fut.get();
}

TEST(AgentNodeStepTrackerTest, DisabledByDefaultDoesNotExposeUpdateSteps) {
  asio::io_context io;
  auto backend = std::make_shared<testing::FakeChatBackend>(
      std::vector<std::string>{
          R"({"role":"assistant","content":[{"type":"text","text":"done"}]})"});

  auto cfg = BaseConfig(backend, io);
  cfg.tool_registry = RegistryWithEcho();
  State out = RunNode(std::move(cfg), "hello", io);
  EXPECT_EQ(out.As<test::TestState>().assistant_reply(), "done");

  const json tools = json::parse(backend->last_options().tools_json);
  ASSERT_EQ(tools.size(), 1u);
  EXPECT_EQ(tools[0].at("function").at("name"), "echo");
}

TEST(AgentNodeStepTrackerTest,
     EnabledExposesToolAppendsStaleNudgeAndPreservesSystemPrompt) {
  asio::io_context io;
  const std::string update_args = json{
      {"steps",
       json::array({
           {{"title", "Read input"}, {"status", "in_progress"}},
           {{"title", "Transform data"}, {"status", "pending"}},
           {{"title", "Emit output"}, {"status", "pending"}},
       })}}.dump();
  const std::string round1 = json{
      {"role", "assistant"},
      {"tool_calls",
       json::array({
           {{"id", "c1"},
            {"function", {{"name", "update_steps"}, {"arguments", update_args}}}},
           {{"id", "c2"},
            {"function", {{"name", "echo"}, {"arguments", R"({"x":1})"}}}},
       })}}.dump();
  const std::string round2 = json{
      {"role", "assistant"},
      {"tool_calls",
       json::array({
           {{"id", "c3"},
            {"function", {{"name", "echo"}, {"arguments", R"({"x":2})"}}}},
       })}}.dump();
  const std::string round3 = json{
      {"role", "assistant"},
      {"tool_calls",
       json::array({
           {{"id", "c4"},
            {"function", {{"name", "echo"}, {"arguments", R"({"x":3})"}}}},
       })}}.dump();
  const std::string finish_args = json{
      {"steps",
       json::array({
           {{"title", "Read input"}, {"status", "done"}},
           {{"title", "Transform data"}, {"status", "done"}},
           {{"title", "Emit output"}, {"status", "done"}},
       })}}.dump();
  const std::string round4 = json{
      {"role", "assistant"},
      {"tool_calls",
       json::array({
           {{"id", "c5"},
            {"function", {{"name", "update_steps"}, {"arguments", finish_args}}}},
       })}}.dump();
  const std::string final_resp =
      R"({"role":"assistant","content":[{"type":"text","text":"all done"}]})";

  auto backend = std::make_shared<testing::FakeChatBackend>(
      std::vector<std::string>{round1, round2, round3, round4, final_resp});

  auto cfg = BaseConfig(backend, io);
  cfg.tool_registry = RegistryWithEcho();
  workflow::StepTrackerConfig st_cfg;
  st_cfg.enabled = true;
  st_cfg.stale_nudge_rounds = 2;
  cfg.step_tracker = st_cfg;

  State out = RunNode(std::move(cfg), "multi-step task", io);
  EXPECT_EQ(out.As<test::TestState>().assistant_reply(), "all done");

  // System prompt stays untouched (KV-Cache safe).
  EXPECT_EQ(backend->last_options().system_message_json,
            R"([{"text":"You are a helpful agent.","type":"text"}])");

  // update_steps is advertised alongside registry tools.
  const json tools = json::parse(backend->last_options().tools_json);
  ASSERT_EQ(tools.size(), 2u);
  EXPECT_EQ(tools[1].at("function").at("name"), "update_steps");

  const auto& sent = backend->last_conversation()->sent();
  ASSERT_EQ(sent.size(), 5u);

  // Round 1 updated steps -> no reminder.
  EXPECT_FALSE(absl::StrContains(sent[1], "<system-reminder>"));
  // Round 2 (1 stale round) -> no reminder yet.
  EXPECT_FALSE(absl::StrContains(sent[2], "<system-reminder>"));
  // Round 3 (2 stale rounds == threshold) -> reminder appended to tool value
  // while keeping valid tool_call_id structure.
  const json msg3 = json::parse(sent[3]);
  EXPECT_EQ(msg3.at("role"), "tool");
  ASSERT_EQ(msg3.at("content").size(), 1u);
  EXPECT_EQ(msg3.at("content")[0].at("id"), "c4");
  const std::string val3 =
      msg3.at("content")[0].at("response").at("value").get<std::string>();
  EXPECT_TRUE(absl::StrContains(val3, "<system-reminder>"));
  EXPECT_TRUE(absl::StrContains(val3, "Read input"));
}

TEST(AgentNodeStepTrackerTest, PrematureStopTriggersOneSoftContinuationThenCircuitBreaks) {
  asio::io_context io;
  const std::string update_args = json{
      {"steps",
       json::array({
           {{"title", "Step 1"}, {"status", "in_progress"}},
           {{"title", "Step 2"}, {"status", "pending"}},
           {{"title", "Step 3"}, {"status", "pending"}},
       })}}.dump();
  const std::string round1 = json{
      {"role", "assistant"},
      {"tool_calls",
       json::array({
           {{"id", "c1"},
            {"function", {{"name", "update_steps"}, {"arguments", update_args}}}},
       })}}.dump();
  const std::string premature1 =
      R"({"role":"assistant","content":[{"type":"text","text":"stopping early"}]})";
  const std::string premature2 =
      R"({"role":"assistant","content":[{"type":"text","text":"still stopping"}]})";

  auto backend = std::make_shared<testing::FakeChatBackend>(
      std::vector<std::string>{round1, premature1, premature2});

  auto cfg = BaseConfig(backend, io);
  workflow::StepTrackerConfig st_cfg;
  st_cfg.enabled = true;
  st_cfg.max_premature_stop_continuations = 1;
  cfg.step_tracker = st_cfg;

  State out = RunNode(std::move(cfg), "do 3 steps", io);
  EXPECT_EQ(out.As<test::TestState>().assistant_reply(), "still stopping");

  const auto& sent = backend->last_conversation()->sent();
  ASSERT_EQ(sent.size(), 3u);
  const json cont_msg = json::parse(sent[2]);
  EXPECT_EQ(cont_msg.at("role"), "user");
  EXPECT_TRUE(absl::StrContains(sent[2], "<system-reminder>"));
  EXPECT_TRUE(absl::StrContains(sent[2], "Step 1"));
}

TEST(AgentNodeStepTrackerTest, PrematureStopRecoveryCompletesCleanly) {
  asio::io_context io;
  const std::string start_args = json{
      {"steps",
       json::array({
           {{"title", "Step 1"}, {"status", "in_progress"}},
           {{"title", "Step 2"}, {"status", "pending"}},
           {{"title", "Step 3"}, {"status", "pending"}},
       })}}.dump();
  const std::string done_args = json{
      {"steps",
       json::array({
           {{"title", "Step 1"}, {"status", "done"}},
           {{"title", "Step 2"}, {"status", "done"}},
           {{"title", "Step 3"}, {"status", "done"}},
       })}}.dump();

  auto backend = std::make_shared<testing::FakeChatBackend>(
      std::vector<std::string>{
          json{{"role", "assistant"},
               {"tool_calls",
                json::array({{{"id", "c1"},
                              {"function",
                               {{"name", "update_steps"},
                                {"arguments", start_args}}}}})}}
              .dump(),
          R"({"role":"assistant","content":[{"type":"text","text":"oops early"}]})",
          json{{"role", "assistant"},
               {"tool_calls",
                json::array({{{"id", "c2"},
                              {"function",
                               {{"name", "update_steps"},
                                {"arguments", done_args}}}}})}}
              .dump(),
          R"({"role":"assistant","content":[{"type":"text","text":"completed all"}]})",
      });

  auto cfg = BaseConfig(backend, io);
  workflow::StepTrackerConfig st_cfg;
  st_cfg.enabled = true;
  cfg.step_tracker = st_cfg;

  State out = RunNode(std::move(cfg), "finish all", io);
  EXPECT_EQ(out.As<test::TestState>().assistant_reply(), "completed all");
  EXPECT_EQ(backend->last_conversation()->sent().size(), 4u);
}

TEST(AgentNodeStepTrackerTest,
     PrematureStopAtMaxIterPreservesFinalAnswerWithoutContinuation) {
  asio::io_context io;
  const std::string start_args = json{
      {"steps",
       json::array({
           {{"title", "Step 1"}, {"status", "in_progress"}},
           {{"title", "Step 2"}, {"status", "pending"}},
           {{"title", "Step 3"}, {"status", "pending"}},
       })}}.dump();

  auto backend = std::make_shared<testing::FakeChatBackend>(
      std::vector<std::string>{
          json{{"role", "assistant"},
               {"tool_calls",
                json::array({{{"id", "c1"},
                              {"function",
                               {{"name", "update_steps"},
                                {"arguments", start_args}}}}})}}
              .dump(),
          R"({"role":"assistant","content":[{"type":"text","text":"partial answer at limit"}]})",
      });

  auto cfg = BaseConfig(backend, io);
  cfg.max_iter = 2;
  workflow::StepTrackerConfig st_cfg;
  st_cfg.enabled = true;
  st_cfg.max_premature_stop_continuations = 1;
  cfg.step_tracker = st_cfg;

  State out = RunNode(std::move(cfg), "bounded run", io);
  EXPECT_EQ(out.As<test::TestState>().assistant_reply(),
            "partial answer at limit");
  EXPECT_EQ(backend->last_conversation()->sent().size(), 2u);
}

}  // namespace
}  // namespace agentflow
