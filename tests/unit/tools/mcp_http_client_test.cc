// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/as_tuple.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "agentflow/net/http_client.h"
#include "agentflow/net/http_parse.h"
#include "agentflow/observability/json_log.h"
#include "agentflow/observability/trace_context.h"
#include "agentflow/tools/mcp_client.h"
#include "agentflow/tools/mcp_tool_adapter.h"
#include "mcp_spec.pb.h"

namespace agentflow::mcp {
namespace {

using json = nlohmann::json;

// Records every request and replays canned responses in order.
class FakeHttpClient : public net::IHttpClient {
 public:
  struct Canned {
    int status;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
  };

  std::vector<net::HttpRequest> seen;
  std::vector<Canned> canned;
  std::size_t next = 0;
  std::chrono::milliseconds post_delay{0};
  std::size_t delay_on_request_index = static_cast<std::size_t>(-1);
  std::vector<net::HttpRequest> gets;
  std::function<asio::awaitable<absl::Status>(const net::SseEventHandler&,
      const CancelToken&, net::HttpResponseHead*)> on_get;
  asio::awaitable<absl::Status> GetSse(net::HttpRequest req,
      const net::SseEventHandler& handler, const CancelToken& cancel,
      net::HttpResponseHead* head) override {
    gets.push_back(std::move(req));
    if (on_get) co_return co_await on_get(handler, cancel, head);
    co_return absl::UnimplementedError("no stream configured");
  }

  asio::awaitable<absl::Status> PostSse(net::HttpRequest, const net::SseHandler&,
                                        const CancelToken&) override {
    co_return absl::UnimplementedError("not used");
  }

  asio::awaitable<absl::StatusOr<std::string>> Post(
      net::HttpRequest req, const CancelToken& cancel,
      net::HttpResponseHead* out_head) override {
    const std::size_t req_index = seen.size();
    seen.push_back(req);
    if (post_delay.count() > 0 && req_index == delay_on_request_index) {
      asio::steady_timer timer(co_await asio::this_coro::executor, post_delay);
      auto [ec] = co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
      if (ec) co_return absl::UnavailableError("fake: post aborted");
    }
    if (cancel.IsCancelled()) co_return absl::CancelledError("cancelled");
    if (next >= canned.size()) {
      co_return absl::InternalError("fake: no canned response left");
    }
    const Canned& c = canned[next++];
    if (out_head != nullptr) {
      out_head->status_code = c.status;
      out_head->headers = c.headers;
    }
    // Mirror agentflow/net/https_client.cc: the head is published before the
    // non-2xx bail-out, and a non-2xx status fails the whole Post() call
    // rather than being handed back as an ok body for the codec to reject.
    if (c.status < 200 || c.status >= 300) {
      co_return absl::UnavailableError("fake: HTTP " +
                                        std::to_string(c.status));
    }
    co_return c.body;
  }
};

proto::McpServerSpec HttpSpec() {
  proto::McpServerSpec spec;
  spec.set_transport(proto::McpServerSpec::HTTP_SSE);
  spec.set_command_or_url("http://mcp.test:8765/mcp");
  return spec;
}

std::string SseFrame(const json& payload) {
  return "event: message\ndata: " + payload.dump() + "\n\n";
}

std::string HeaderOf(const net::HttpRequest& req, std::string_view name) {
  for (const auto& [k, v] : req.headers) {
    if (k == name) return v;
  }
  return {};
}

TEST(McpHttpClient, PostSseCorrelatesResponseAndDeliversTrailingNotification) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned = {
      {200, {{"mcp-session-id", "S1"}}, json{{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}}.dump()},
      {202, {}, ""},
      {200, {{"content-type", "text/event-stream"}},
       SseFrame({{"jsonrpc", "2.0"}, {"id", 2}, {"result", {{"ok", true}}}}) +
       SseFrame({{"jsonrpc", "2.0"}, {"method", "notifications/message"},
                 {"params", {{"level", "info"}, {"data", {{"event_id", "late"}}}}}})},
  };
  auto client = McpClient::Create(HttpSpec(), io, fake);
  std::vector<std::string> messages;
  client->SetInboundEventHandler([&](std::string_view method, std::string_view params) {
    messages.push_back(std::string(method) + std::string(params));
  });
  absl::Status status;
  asio::co_spawn(io, [&]() -> asio::awaitable<void> {
    auto result = co_await client->CallTool("echo", "{}", CancelToken{});
    status = result.status();
    if (result.ok()) EXPECT_TRUE(json::parse(*result)["ok"].get<bool>());
    client->Shutdown();
  }, asio::detached);
  io.run();
  EXPECT_TRUE(status.ok()) << status.message();
  ASSERT_EQ(messages.size(), 1u);
  EXPECT_NE(messages[0].find("late"), std::string::npos);
}

TEST(McpHttpClient, GetReaderReconnectsWithoutRetryingCancelledToolRpc) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned = {
      {200, {{"mcp-session-id", "S1"}}, json{{"id", 1}, {"result", json::object()}}.dump()},
      {202, {}, ""},
  };
  auto client = McpClient::Create(HttpSpec(), io, fake);
  int messages = 0;
  fake->on_get = [&](const net::SseEventHandler& receive, const CancelToken& cancel,
                     net::HttpResponseHead* head) -> asio::awaitable<absl::Status> {
    head->status_code = 200;
    EXPECT_FALSE(cancel.IsCancelled());
    net::SseEvent event;
    event.id = "one";
    event.data = R"({"jsonrpc":"2.0","method":"notifications/message","params":{"data":{"event_id":"one"}}})";
    co_await receive(event);
    if (fake->gets.size() == 1) co_return absl::UnavailableError("disconnect");
    EXPECT_EQ(HeaderOf(fake->gets.back(), "Last-Event-ID"), "one");
    event.id = "two";
    event.data = R"({"jsonrpc":"2.0","method":"notifications/message","params":{"data":{"event_id":"two"}}})";
    co_await receive(event);
    co_return absl::OkStatus();
  };
  asio::co_spawn(io, [&]() -> asio::awaitable<void> {
    EXPECT_TRUE((co_await client->Connect()).ok());
    EXPECT_TRUE(fake->gets.empty());
    client->SetInboundEventHandler([&](std::string_view, std::string_view) {
      if (++messages == 2) client->Shutdown();
    });
    CancelSource tool_cancel; tool_cancel.Cancel();
    auto result = co_await client->CallTool("echo", "{}", tool_cancel.Token());
    EXPECT_TRUE(absl::IsCancelled(result.status()));
  }, asio::detached);
  io.run();
  EXPECT_EQ(messages, 2);  // replay of id=one was deduplicated
  EXPECT_EQ(fake->gets.size(), 2u);
  EXPECT_EQ(fake->seen.size(), 3u);  // initialize, initialized, one cancelled call
}

TEST(McpHttpClient, UnsupportedGetDoesNotRetryOrBreakOrdinaryCalls) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned = {
      {200, {{"mcp-session-id", "S1"}}, json{{"id", 1}, {"result", json::object()}}.dump()},
      {202, {}, ""},
  };
  fake->on_get = [](const net::SseEventHandler&, const CancelToken&,
                    net::HttpResponseHead* head) -> asio::awaitable<absl::Status> {
    head->status_code = 405;
    co_return absl::InvalidArgumentError("HTTP 405");
  };
  auto client = McpClient::Create(HttpSpec(), io, fake);
  client->SetInboundEventHandler([](std::string_view, std::string_view) {});
  asio::co_spawn(io, [&]() -> asio::awaitable<void> {
    EXPECT_TRUE((co_await client->Connect()).ok());
  }, asio::detached);
  io.run();
  ASSERT_EQ(fake->gets.size(), 1u);
  io.restart();
  asio::co_spawn(io, [&]() -> asio::awaitable<void> {
    EXPECT_TRUE((co_await client->Connect()).ok());
    client->Shutdown();
  }, asio::detached);
  io.run();
  EXPECT_EQ(fake->seen.size(), 2u);
}

TEST(McpHttpClient, RemovingHandlerCancelsLiveGet) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned = {
      {200, {{"mcp-session-id", "S1"}}, json{{"id", 1}, {"result", json::object()}}.dump()},
      {202, {}, ""},
  };
  bool cancelled = false;
  fake->on_get = [&](const net::SseEventHandler&, const CancelToken& cancel,
                    net::HttpResponseHead*) -> asio::awaitable<absl::Status> {
    auto timer = std::make_shared<asio::steady_timer>(io);
    timer->expires_after(std::chrono::seconds(5));
    cancel.OnCancel([timer] { timer->cancel(); });
    co_await timer->async_wait(asio::as_tuple(asio::use_awaitable));
    cancelled = cancel.IsCancelled();
    co_return absl::CancelledError("stopped");
  };
  auto client = McpClient::Create(HttpSpec(), io, fake);
  client->SetInboundEventHandler([](std::string_view, std::string_view) {});
  asio::co_spawn(io, [&]() -> asio::awaitable<void> {
    EXPECT_TRUE((co_await client->Connect()).ok());
  }, asio::detached);
  io.run_for(std::chrono::milliseconds(10));
  client->SetInboundEventHandler({});
  io.restart(); io.run();
  EXPECT_TRUE(cancelled);
  EXPECT_EQ(fake->gets.size(), 1u);
  client->Shutdown();
}

TEST(McpHttpClient, HandshakeThenListTools) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();

  // 1) initialize -> assigns a session id
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}, {"mcp-session-id", "S1"}},
       SseFrame({{"jsonrpc", "2.0"},
                 {"id", 1},
                 {"result", {{"protocolVersion", "2024-11-05"}}}})});
  // 2) notifications/initialized -> 202 empty
  fake->canned.push_back({202, {{"content-type", "application/json"}}, ""});
  // 3) tools/list
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}},
       SseFrame({{"jsonrpc", "2.0"},
                 {"id", 2},
                 {"result",
                  {{"tools",
                    json::array({{{"name", "get_shot"},
                                  {"description", "read one shot"},
                                  {"inputSchema", {{"type", "object"}}}}})}}}})});

  auto client = McpClient::Create(HttpSpec(), io, fake);

  std::vector<ToolSchema> tools;
  absl::Status status;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        auto got = co_await client->ListTools();
        status = got.status();
        if (got.ok()) tools = *got;
        co_return;
      },
      asio::detached);
  io.run();

  ASSERT_TRUE(status.ok()) << status.message();
  ASSERT_EQ(tools.size(), 1u);
  EXPECT_EQ(tools[0].name, "get_shot");

  // initialize must NOT carry a session id; everything after it must.
  ASSERT_EQ(fake->seen.size(), 3u);
  EXPECT_EQ(HeaderOf(fake->seen[0], "Mcp-Session-Id"), "");
  EXPECT_EQ(HeaderOf(fake->seen[1], "Mcp-Session-Id"), "S1");
  EXPECT_EQ(HeaderOf(fake->seen[2], "Mcp-Session-Id"), "S1");
  EXPECT_EQ(json::parse(fake->seen[1].body)["method"],
            "notifications/initialized");
}

TEST(McpHttpClient, CallToolReturnsResultJson) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}, {"mcp-session-id", "S2"}},
       SseFrame({{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}})});
  fake->canned.push_back({202, {{"content-type", "application/json"}}, ""});
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}},
       SseFrame({{"jsonrpc", "2.0"},
                 {"id", 2},
                 {"result", {{"content", json::array()}, {"isError", false}}}})});

  auto client = McpClient::Create(HttpSpec(), io, fake);

  std::string result;
  absl::Status status;
  CancelToken no_cancel;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        auto got = co_await client->CallTool("get_shot", R"({"shot_id":5})",
                                             no_cancel);
        status = got.status();
        if (got.ok()) result = *got;
        co_return;
      },
      asio::detached);
  io.run();

  ASSERT_TRUE(status.ok()) << status.message();
  EXPECT_NE(result.find("isError"), std::string::npos);

  const auto call = json::parse(fake->seen[2].body);
  EXPECT_EQ(call["method"], "tools/call");
  EXPECT_EQ(call["params"]["name"], "get_shot");
  EXPECT_EQ(call["params"]["arguments"]["shot_id"], 5);
}

TEST(McpHttpClient, ServerErrorSurfacesAsNonOkStatus) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}, {"mcp-session-id", "S3"}},
       SseFrame({{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}})});
  fake->canned.push_back({202, {{"content-type", "application/json"}}, ""});
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}},
       SseFrame({{"jsonrpc", "2.0"},
                 {"id", 2},
                 {"error", {{"code", -32602}, {"message", "bad params"}}}})});

  auto client = McpClient::Create(HttpSpec(), io, fake);

  absl::Status status;
  CancelToken no_cancel;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        auto got = co_await client->CallTool("get_shot", "{}", no_cancel);
        status = got.status();
        co_return;
      },
      asio::detached);
  io.run();

  ASSERT_FALSE(status.ok());
  EXPECT_NE(status.message().find("bad params"), std::string::npos);
}

TEST(McpHttpClient, StaticSpecHeadersAreSentOnEveryRequest) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}, {"mcp-session-id", "S4"}},
       SseFrame({{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}})});
  fake->canned.push_back({202, {{"content-type", "application/json"}}, ""});
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}},
       SseFrame({{"jsonrpc", "2.0"},
                 {"id", 2},
                 {"result", {{"tools", json::array()}}}})});

  auto spec = HttpSpec();
  (*spec.mutable_headers())["Authorization"] = "Bearer tok123";
  auto client = McpClient::Create(spec, io, fake);

  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        (void)co_await client->ListTools();
        co_return;
      },
      asio::detached);
  io.run();

  ASSERT_EQ(fake->seen.size(), 3u);
  for (const auto& req : fake->seen) {
    EXPECT_EQ(HeaderOf(req, "Authorization"), "Bearer tok123");
  }
}

std::string LowerAscii(std::string_view s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return out;
}

TEST(McpHttpClient, SpecHeaderOverridesDefaultCaseInsensitively) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}, {"mcp-session-id", "S5"}},
       SseFrame({{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}})});
  fake->canned.push_back({202, {{"content-type", "application/json"}}, ""});
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}},
       SseFrame({{"jsonrpc", "2.0"},
                 {"id", 2},
                 {"result", {{"tools", json::array()}}}})});

  auto spec = HttpSpec();
  // Differently-cased than BuildMcpHttpHeaders's "Content-Type" default --
  // must override it in place, never append a second Content-Type header.
  (*spec.mutable_headers())["content-type"] = "application/vnd.custom+json";
  auto client = McpClient::Create(spec, io, fake);

  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        (void)co_await client->ListTools();
        co_return;
      },
      asio::detached);
  io.run();

  ASSERT_EQ(fake->seen.size(), 3u);
  for (const auto& req : fake->seen) {
    int count = 0;
    std::string value;
    for (const auto& [k, v] : req.headers) {
      if (LowerAscii(k) == "content-type") {
        ++count;
        value = v;
      }
    }
    EXPECT_EQ(count, 1) << "expected exactly one Content-Type header";
    EXPECT_EQ(value, "application/vnd.custom+json");
  }
}

TEST(McpHttpClient, ResponseIdMismatchIsError) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}, {"mcp-session-id", "S6"}},
       SseFrame({{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}})});
  fake->canned.push_back({202, {{"content-type", "application/json"}}, ""});
  // tools/call is request id=2, but the response claims id=99 -- e.g. a
  // trailing progress/notification frame the codec's last-frame heuristic
  // picked up instead of the real response. Must not be accepted as success.
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}},
       SseFrame({{"jsonrpc", "2.0"},
                 {"id", 99},
                 {"result", {{"content", json::array()}, {"isError", false}}}})});

  auto client = McpClient::Create(HttpSpec(), io, fake);

  absl::Status status;
  CancelToken no_cancel;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        auto got = co_await client->CallTool("get_shot", "{}", no_cancel);
        status = got.status();
        co_return;
      },
      asio::detached);
  io.run();

  ASSERT_FALSE(status.ok());
  EXPECT_NE(status.message().find("does not match request id"),
            std::string::npos);
}

TEST(McpHttpClient, ResponseWithNeitherResultNorErrorIsError) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}, {"mcp-session-id", "S7"}},
       SseFrame({{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}})});
  fake->canned.push_back({202, {{"content-type", "application/json"}}, ""});
  // Well-formed id, but the payload has neither "result" nor "error" -- a
  // JSON-RPC protocol violation that must not be silently treated as an
  // empty success.
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}},
       SseFrame({{"jsonrpc", "2.0"}, {"id", 2}})});

  auto client = McpClient::Create(HttpSpec(), io, fake);

  absl::Status status;
  CancelToken no_cancel;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        auto got = co_await client->CallTool("get_shot", "{}", no_cancel);
        status = got.status();
        co_return;
      },
      asio::detached);
  io.run();

  ASSERT_FALSE(status.ok());
  EXPECT_NE(status.message().find("neither result nor error"),
            std::string::npos);
}

// F#1: a non-object JSON-RPC payload (e.g. a bare `null` or `[1,2]` SSE data
// frame) must surface as a non-ok status, not throw nlohmann::json::type_error
// out of the coroutine (which would otherwise propagate through
// asio::detached and be rethrown by io_context::run(), very likely killing
// the process).
TEST(McpHttpClient, NonObjectPayloadIsErrorNotThrow) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}, {"mcp-session-id", "S8"}},
       SseFrame({{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}})});
  fake->canned.push_back({202, {{"content-type", "application/json"}}, ""});
  // Malformed server: the "response" is valid JSON but not an object.
  fake->canned.push_back(
      {200, {{"content-type", "text/event-stream"}}, SseFrame(json(nullptr))});

  auto client = McpClient::Create(HttpSpec(), io, fake);

  absl::Status status;
  CancelToken no_cancel;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        auto got = co_await client->CallTool("get_shot", "{}", no_cancel);
        status = got.status();
        co_return;
      },
      asio::detached);
  // io.run() would rethrow an uncaught exception escaping the coroutine --
  // reaching the assertions below at all is part of what this test checks.
  io.run();

  ASSERT_FALSE(status.ok());
  EXPECT_NE(status.message().find("not an object"), std::string::npos);
}

// F#2: an empty 2xx body for a real request (not a notification) must not be
// handed to the caller as an empty-but-successful tool result -- that's the
// same swallowed-protocol-violation class the F4 fix closed for the
// last-frame path, arriving through the empty-body door instead.
TEST(McpHttpClient, EmptyBodyForRealRequestIsError) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}, {"mcp-session-id", "S9"}},
       SseFrame({{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}})});
  // notifications/initialized: empty 202 body on the notification path must
  // still succeed (this is not a regression target of the F#2 fix).
  fake->canned.push_back({202, {{"content-type", "application/json"}}, ""});
  // tools/call is a real request (is_notification=false) but the server
  // answers 200 with an empty body.
  fake->canned.push_back({200, {{"content-type", "application/json"}}, ""});

  auto client = McpClient::Create(HttpSpec(), io, fake);

  absl::Status status;
  CancelToken no_cancel;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        auto got = co_await client->CallTool("get_shot", "{}", no_cancel);
        status = got.status();
        co_return;
      },
      asio::detached);
  io.run();

  // The handshake's own notifications/initialized (empty 202) had to succeed
  // for CallTool to even reach the tools/call POST -- so reaching this
  // non-ok assertion already confirms the notification path is unaffected.
  ASSERT_FALSE(status.ok());
  EXPECT_NE(status.message().find("empty body"), std::string::npos);
}

// F#3: a failed HTTP POST (transport error / non-2xx, as FakeHttpClient now
// mirrors https_client.cc's non-2xx-fails-Post() behavior) must flip the
// client out of kReady so the NEXT call re-handshakes instead of reusing a
// session the server may have already discarded. There is no public
// state_ accessor, so the state transition is observed indirectly: the next
// ListTools() call must re-send "initialize" (a fresh handshake), visible as
// new entries in fake->seen.
TEST(McpHttpClient, FailedPostBreaksClientAndForcesRehandshake) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  // First connect: succeeds and assigns session S10.
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}, {"mcp-session-id", "S10"}},
       SseFrame({{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}})});
  fake->canned.push_back({202, {{"content-type", "application/json"}}, ""});
  // First tools/list: the session has expired server-side -- 404.
  fake->canned.push_back({404, {}, "session not found"});
  // Second connect (re-handshake after kBroken): succeeds with a new session.
  // Request ids are a monotonic counter that is NOT reset across reconnects:
  // id=1 was the first initialize, id=2 the first (failed) tools/list, so
  // this second initialize is id=3 and the second tools/list is id=4.
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}, {"mcp-session-id", "S11"}},
       SseFrame({{"jsonrpc", "2.0"}, {"id", 3}, {"result", json::object()}})});
  fake->canned.push_back({202, {{"content-type", "application/json"}}, ""});
  // Second tools/list: succeeds for real.
  fake->canned.push_back(
      {200,
       {{"content-type", "text/event-stream"}},
       SseFrame({{"jsonrpc", "2.0"},
                 {"id", 4},
                 {"result",
                  {{"tools",
                    json::array({{{"name", "get_shot"},
                                  {"description", "read one shot"},
                                  {"inputSchema", {{"type", "object"}}}}})}}}})});

  auto client = McpClient::Create(HttpSpec(), io, fake);

  absl::Status first_status;
  absl::Status second_status;
  std::vector<ToolSchema> tools;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        auto first = co_await client->ListTools();
        first_status = first.status();

        auto second = co_await client->ListTools();
        second_status = second.status();
        if (second.ok()) tools = *second;
        co_return;
      },
      asio::detached);
  io.run();

  ASSERT_FALSE(first_status.ok());

  // If the client had stayed kReady after the broken POST, the second
  // ListTools() would go straight to a 4th canned response (another
  // tools/list) instead of re-running the handshake -- and since only 6
  // responses are canned, that would either consume the wrong canned entry
  // or exhaust `canned` and fail with "no canned response left". Observing
  // a SUCCESSFUL second call, whose request sequence replays a fresh
  // initialize + notifications/initialized + tools/list, is the only way
  // through this canned sequence -- so it demonstrates the client left
  // kReady and re-handshook.
  ASSERT_TRUE(second_status.ok()) << second_status.message();
  ASSERT_EQ(tools.size(), 1u);
  EXPECT_EQ(tools[0].name, "get_shot");

  ASSERT_EQ(fake->seen.size(), 6u);
  EXPECT_EQ(json::parse(fake->seen[3].body)["method"], "initialize");
  EXPECT_EQ(HeaderOf(fake->seen[3], "Mcp-Session-Id"), "")
      << "re-handshake's initialize must not carry the discarded session id";
  EXPECT_EQ(json::parse(fake->seen[4].body)["method"],
            "notifications/initialized");
  EXPECT_EQ(HeaderOf(fake->seen[5], "Mcp-Session-Id"), "S11");
}

TEST(McpHttpClient, ToolsCallPropagatesTraceHeadersAndLogsFailure) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned = {
      {200,
       {{"mcp-session-id", "S_TRACE"}},
       json{{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}}.dump()},
      {202, {}, ""},
      {200,
       {{"content-type", "application/json"}},
       json{{"jsonrpc", "2.0"},
            {"id", 2},
            {"result", {{"content", json::array()}}}}
           .dump()},
      {503, {}, "upstream down"},
  };

  std::vector<json> logs;
  observability::ScopedLogSink sink([&](std::string_view line) {
    logs.push_back(json::parse(line));
  });

  auto client = McpClient::Create(HttpSpec(), io, fake);
  McpCallContext base_ctx;
  base_ctx.session_id = "sess_mcp_1";
  base_ctx.trace_context.trace_id = "0123456789abcdef0123456789abcdef";
  base_ctx.trace_context.traceparent =
      "00-0123456789abcdef0123456789abcdef-fedcba9876543210-01";
  base_ctx.trace_context.req_id = "req_mcp_1";
  base_ctx.trace_context.turn_id = "turn_mcp_1";
  base_ctx.trace_context.user_id = "user_mcp_1";

  ToolSchema schema{.name = "render", .description = "d", .params_json_schema = "{}"};
  auto adapter = std::make_shared<McpToolAdapter>(client, "render", schema)
                     ->WithCallContext(base_ctx);

  std::string ok_res;
  std::string fail_res;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        ok_res = co_await adapter->Invoke("{}", "call_abc_1", CancelToken{});
        fail_res = co_await adapter->Invoke("{}", "call_abc_2", CancelToken{});
        client->Shutdown();
      },
      asio::detached);
  io.run();

  ASSERT_EQ(fake->seen.size(), 4u);
  // Request 2 is the first tools/call.
  EXPECT_EQ(HeaderOf(fake->seen[2], "X-Request-Id"), "req_mcp_1");
  EXPECT_EQ(HeaderOf(fake->seen[2], "traceparent"),
            "00-0123456789abcdef0123456789abcdef-fedcba9876543210-01");
  EXPECT_EQ(HeaderOf(fake->seen[2], "X-Turn-Id"), "turn_mcp_1");
  EXPECT_EQ(HeaderOf(fake->seen[2], "X-Tool-Call-Id"), "call_abc_1");
  EXPECT_EQ(HeaderOf(fake->seen[2], "X-Zen-Chat-Session-Id"), "sess_mcp_1");

  // Request 3 failed with HTTP 503 and must emit ERROR mcp.call_failed.
  EXPECT_TRUE(json::parse(fail_res).value("isError", false));
  const auto it = std::find_if(logs.begin(), logs.end(), [](const json& j) {
    return j.value("event", "") == "mcp.call_failed";
  });
  ASSERT_NE(it, logs.end());
  EXPECT_EQ(it->at("level"), "error");
  EXPECT_EQ(it->at("tool"), "render");
  EXPECT_EQ(it->at("tool_call_id"), "call_abc_2");
  EXPECT_EQ(it->at("req_id"), "req_mcp_1");
  EXPECT_EQ(it->at("turn_id"), "turn_mcp_1");
  EXPECT_EQ(it->at("trace_id"), "0123456789abcdef0123456789abcdef");
  EXPECT_EQ(it->at("timed_out"), false);
}

TEST(McpHttpClient, AdapterTimeoutOverRealMcpClientEmitsSingleTimedOutLog) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned = {
      {200,
       {{"mcp-session-id", "S_TO"}},
       json{{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}}.dump()},
      {202, {}, ""},
      {200,
       {{"content-type", "application/json"}},
       json{{"jsonrpc", "2.0"},
            {"id", 2},
            {"result", {{"content", json::array()}}}}
           .dump()},
  };
  fake->post_delay = std::chrono::milliseconds(200);
  fake->delay_on_request_index = 2;  // tools/call request

  std::vector<json> logs;
  observability::ScopedLogSink sink([&](std::string_view line) {
    logs.push_back(json::parse(line));
  });

  auto client = McpClient::Create(HttpSpec(), io, fake);
  McpCallContext ctx;
  ctx.session_id = "sess_to_real";
  ctx.trace_context.trace_id = "0123456789abcdef0123456789abcdef";
  ctx.trace_context.req_id = "req_to_real";
  ctx.trace_context.turn_id = "turn_to_real";

  ToolSchema schema{.name = "slow_render", .description = "d", .params_json_schema = "{}"};
  auto adapter =
      std::make_shared<McpToolAdapter>(client, "slow_render", schema,
                                       std::chrono::milliseconds(20))
          ->WithCallContext(ctx);

  std::string out;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        out = co_await adapter->Invoke("{}", "call_to_real_1", CancelToken{});
        client->Shutdown();
      },
      asio::detached);
  io.run();

  const json parsed_out = json::parse(out);
  EXPECT_TRUE(parsed_out.value("isError", false));

  std::vector<json> call_failed_logs;
  for (const auto& j : logs) {
    if (j.value("event", "") == "mcp.call_failed") {
      call_failed_logs.push_back(j);
    }
  }
  ASSERT_EQ(call_failed_logs.size(), 1u);
  EXPECT_EQ(call_failed_logs[0].at("level"), "error");
  EXPECT_EQ(call_failed_logs[0].at("tool"), "slow_render");
  EXPECT_EQ(call_failed_logs[0].at("tool_call_id"), "call_to_real_1");
  EXPECT_EQ(call_failed_logs[0].at("timed_out"), true);
  EXPECT_EQ(call_failed_logs[0].at("timeout_ms"), 20);
  EXPECT_EQ(call_failed_logs[0].at("status_code"), "DEADLINE_EXCEEDED");
}

std::size_t CountHeaderCaseInsensitive(const net::HttpRequest& req,
                                       std::string_view name) {
  const std::string want = observability::RequestTraceContext::ToLowerAscii(name);
  std::size_t count = 0;
  for (const auto& [k, v] : req.headers) {
    if (observability::RequestTraceContext::ToLowerAscii(k) == want) {
      ++count;
    }
  }
  return count;
}

std::string HeaderOfCaseInsensitive(const net::HttpRequest& req,
                                    std::string_view name) {
  const std::string want = observability::RequestTraceContext::ToLowerAscii(name);
  for (const auto& [k, v] : req.headers) {
    if (observability::RequestTraceContext::ToLowerAscii(k) == want) {
      return v;
    }
  }
  return {};
}

TEST(McpHttpClient, ToolCallContextPropagatesHeadersOnlyOnToolsCall) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned = {
      {200,
       {{"mcp-session-id", "S_PROP"}},
       json{{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}}.dump()},
      {202, {}, ""},
      {200,
       {{"content-type", "application/json"}},
       json{{"jsonrpc", "2.0"},
            {"id", 2},
            {"result",
             {{"tools",
               json::array({{{"name", "render"},
                             {"description", "d"},
                             {"inputSchema", {{"type", "object"}}}}})}}}}
           .dump()},
      {200,
       {{"content-type", "application/json"}},
       json{{"jsonrpc", "2.0"},
            {"id", 3},
            {"result", {{"content", json::array()}}}}
           .dump()},
  };

  auto client = McpClient::Create(HttpSpec(), io, fake);
  ToolCallContext ctx;
  ctx.session_id = "sess_prop_1";
  ctx.traceparent =
      "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
  ctx.turn_id = "turn_prop_1";
  ctx.tool_call_id = "wire_call_42";
  ctx.req_id = "req_prop_1";

  absl::StatusOr<std::vector<ToolSchema>> listed;
  absl::StatusOr<std::string> called;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        listed = co_await client->ListTools();
        called = co_await client->CallTool("render", R"({"shot":1})",
                                           CancelToken{}, ctx);
        client->Shutdown();
      },
      asio::detached);
  io.run();

  ASSERT_TRUE(listed.ok()) << listed.status();
  ASSERT_TRUE(called.ok()) << called.status();
  ASSERT_EQ(fake->seen.size(), 4u);

  // initialize (0), notifications/initialized (1), and tools/list (2) must not
  // leak per-call tracing or session headers.
  for (std::size_t idx : {std::size_t{0}, std::size_t{1}, std::size_t{2}}) {
    EXPECT_EQ(CountHeaderCaseInsensitive(fake->seen[idx], "traceparent"), 0u);
    EXPECT_EQ(CountHeaderCaseInsensitive(fake->seen[idx], "X-Turn-Id"), 0u);
    EXPECT_EQ(CountHeaderCaseInsensitive(fake->seen[idx], "X-Tool-Call-Id"), 0u);
    EXPECT_EQ(CountHeaderCaseInsensitive(fake->seen[idx], "X-Request-Id"), 0u);
    EXPECT_EQ(CountHeaderCaseInsensitive(fake->seen[idx], "X-Zen-Chat-Session-Id"),
              0u);
  }

  // tools/call (3) carries exact headers and never mixes them into arguments.
  const auto& call_req = fake->seen[3];
  EXPECT_EQ(HeaderOf(call_req, "traceparent"),
            "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01");
  EXPECT_EQ(HeaderOf(call_req, "X-Turn-Id"), "turn_prop_1");
  EXPECT_EQ(HeaderOf(call_req, "X-Tool-Call-Id"), "wire_call_42");
  EXPECT_EQ(HeaderOf(call_req, "X-Request-Id"), "req_prop_1");
  EXPECT_EQ(HeaderOf(call_req, "X-Zen-Chat-Session-Id"), "sess_prop_1");

  const json rpc = json::parse(call_req.body);
  const json& args = rpc.at("params").at("arguments");
  EXPECT_EQ(args, json({{"shot", 1}}));
  EXPECT_FALSE(args.contains("traceparent"));
  EXPECT_FALSE(args.contains("turn_id"));
  EXPECT_FALSE(args.contains("tool_call_id"));
  EXPECT_FALSE(args.contains("req_id"));
  EXPECT_FALSE(args.contains("session_id"));
}

TEST(McpHttpClient, EmptyContextAndInvalidTraceparentSafelyOmitted) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned = {
      {200,
       {{"mcp-session-id", "S_SAFE"}},
       json{{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}}.dump()},
      {202, {}, ""},
      {200,
       {{"content-type", "application/json"}},
       json{{"jsonrpc", "2.0"},
            {"id", 2},
            {"result", {{"content", json::array()}}}}
           .dump()},
      {200,
       {{"content-type", "application/json"}},
       json{{"jsonrpc", "2.0"},
            {"id", 3},
            {"result", {{"content", json::array()}}}}
           .dump()},
  };

  auto client = McpClient::Create(HttpSpec(), io, fake);
  ToolCallContext empty_ctx;
  ToolCallContext invalid_tp_ctx;
  invalid_tp_ctx.traceparent =
      "00-00000000000000000000000000000000-00f067aa0ba902b7-01";
  invalid_tp_ctx.turn_id = "turn_safe_2";
  invalid_tp_ctx.tool_call_id = "call_safe_2";

  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        auto r1 = co_await client->CallTool("echo", "{}", CancelToken{},
                                            empty_ctx);
        EXPECT_TRUE(r1.ok()) << r1.status();
        auto r2 = co_await client->CallTool("echo", "{}", CancelToken{},
                                            invalid_tp_ctx);
        EXPECT_TRUE(r2.ok()) << r2.status();
        client->Shutdown();
      },
      asio::detached);
  io.run();

  ASSERT_EQ(fake->seen.size(), 4u);
  // Empty context: none of the tracing headers are injected.
  EXPECT_EQ(CountHeaderCaseInsensitive(fake->seen[2], "traceparent"), 0u);
  EXPECT_EQ(CountHeaderCaseInsensitive(fake->seen[2], "X-Turn-Id"), 0u);
  EXPECT_EQ(CountHeaderCaseInsensitive(fake->seen[2], "X-Tool-Call-Id"), 0u);
  EXPECT_EQ(CountHeaderCaseInsensitive(fake->seen[2], "X-Request-Id"), 0u);

  // Invalid traceparent: traceparent is dropped, valid fields still injected.
  EXPECT_EQ(CountHeaderCaseInsensitive(fake->seen[3], "traceparent"), 0u);
  EXPECT_EQ(HeaderOf(fake->seen[3], "X-Turn-Id"), "turn_safe_2");
  EXPECT_EQ(HeaderOf(fake->seen[3], "X-Tool-Call-Id"), "call_safe_2");
  EXPECT_EQ(CountHeaderCaseInsensitive(fake->seen[3], "X-Request-Id"), 0u);
}

TEST(McpHttpClient, TracingHeadersDeduplicateCaseInsensitivelyAgainstSpecHeaders) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned = {
      {200,
       {{"mcp-session-id", "S_DEDUP"}},
       json{{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}}.dump()},
      {202, {}, ""},
      {200,
       {{"content-type", "application/json"}},
       json{{"jsonrpc", "2.0"},
            {"id", 2},
            {"result", {{"content", json::array()}}}}
           .dump()},
  };

  proto::McpServerSpec spec = HttpSpec();
  (*spec.mutable_headers())["Traceparent"] =
      "00-11111111111111111111111111111111-2222222222222222-01";
  (*spec.mutable_headers())["x-turn-id"] = "stale_spec_turn";
  (*spec.mutable_headers())["X-TOOL-CALL-ID"] = "stale_spec_call";
  (*spec.mutable_headers())["x-request-id"] = "spec_req_pinned";
  (*spec.mutable_headers())["x-zen-chat-session-id"] = "stale_spec_sess";

  auto client = McpClient::Create(spec, io, fake);
  ToolCallContext ctx;
  ctx.session_id = "sess_live_1";
  ctx.traceparent =
      "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
  ctx.turn_id = "turn_live_1";
  ctx.tool_call_id = "call_live_1";
  ctx.req_id = "ctx_req_fallback";

  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        auto r = co_await client->CallTool("echo", "{}", CancelToken{}, ctx);
        EXPECT_TRUE(r.ok()) << r.status();
        client->Shutdown();
      },
      asio::detached);
  io.run();

  ASSERT_EQ(fake->seen.size(), 3u);
  const auto& call_req = fake->seen[2];

  // No case-conflict duplicate headers.
  EXPECT_EQ(CountHeaderCaseInsensitive(call_req, "traceparent"), 1u);
  EXPECT_EQ(CountHeaderCaseInsensitive(call_req, "X-Turn-Id"), 1u);
  EXPECT_EQ(CountHeaderCaseInsensitive(call_req, "X-Tool-Call-Id"), 1u);
  EXPECT_EQ(CountHeaderCaseInsensitive(call_req, "X-Request-Id"), 1u);
  EXPECT_EQ(CountHeaderCaseInsensitive(call_req, "X-Zen-Chat-Session-Id"), 1u);

  // Per-call tracing & session headers override spec_.headers().
  EXPECT_EQ(HeaderOfCaseInsensitive(call_req, "traceparent"),
            "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01");
  EXPECT_EQ(HeaderOfCaseInsensitive(call_req, "X-Turn-Id"), "turn_live_1");
  EXPECT_EQ(HeaderOfCaseInsensitive(call_req, "X-Tool-Call-Id"), "call_live_1");
  EXPECT_EQ(HeaderOfCaseInsensitive(call_req, "X-Zen-Chat-Session-Id"),
            "sess_live_1");
  // X-Request-Id explicitly set in spec_.headers() is preserved.
  EXPECT_EQ(HeaderOfCaseInsensitive(call_req, "X-Request-Id"),
            "spec_req_pinned");
}

TEST(McpHttpClient, DirectTraceparentOverridesOnlyWhenValidW3c) {
  asio::io_context io;
  auto fake = std::make_shared<FakeHttpClient>();
  fake->canned = {
      {200,
       {{"mcp-session-id", "S_LAYER"}},
       json{{"jsonrpc", "2.0"}, {"id", 1}, {"result", json::object()}}.dump()},
      {202, {}, ""},
      {200,
       {{"content-type", "application/json"}},
       json{{"jsonrpc", "2.0"},
            {"id", 2},
            {"result", {{"content", json::array()}}}}
           .dump()},
      {200,
       {{"content-type", "application/json"}},
       json{{"jsonrpc", "2.0"},
            {"id", 3},
            {"result", {{"content", json::array()}}}}
           .dump()},
  };

  auto client = McpClient::Create(HttpSpec(), io, fake);

  // Invalid direct traceparent must not clobber a valid trace_context.traceparent.
  ToolCallContext invalid_override;
  invalid_override.trace_context.traceparent =
      "00-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-1111111111111111-01";
  invalid_override.traceparent = "not-valid-traceparent";

  // Valid direct traceparent overrides trace_context.traceparent and updates trace_id.
  ToolCallContext valid_override;
  valid_override.trace_context.trace_id = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
  valid_override.trace_context.traceparent =
      "00-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-1111111111111111-01";
  valid_override.traceparent =
      "00-bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb-2222222222222222-01";

  EXPECT_EQ(invalid_override.EffectiveTraceContext().EffectiveTraceId(),
            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
  EXPECT_EQ(valid_override.EffectiveTraceContext().EffectiveTraceId(),
            "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");

  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        auto r1 = co_await client->CallTool("echo", "{}", CancelToken{},
                                            invalid_override);
        EXPECT_TRUE(r1.ok()) << r1.status();
        auto r2 = co_await client->CallTool("echo", "{}", CancelToken{},
                                            valid_override);
        EXPECT_TRUE(r2.ok()) << r2.status();
        client->Shutdown();
      },
      asio::detached);
  io.run();

  ASSERT_EQ(fake->seen.size(), 4u);
  EXPECT_EQ(HeaderOf(fake->seen[2], "traceparent"),
            "00-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-1111111111111111-01");
  EXPECT_EQ(HeaderOf(fake->seen[3], "traceparent"),
            "00-bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb-2222222222222222-01");
}

}  // namespace
}  // namespace agentflow::mcp
