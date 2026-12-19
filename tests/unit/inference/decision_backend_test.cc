// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/inference/decision_backend_test.cc
#include "agentflow/inference/decision_backend.h"

#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include <asio/as_tuple.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "agentflow/core/cancel.h"
#include "agentflow/net/https_client.h"
#include "tests/support/fake_http_client.h"

namespace agentflow {
namespace {

using json = nlohmann::json;

DecisionResult RunEvaluate(IDecisionBackend& backend, DecisionRequest req,
                           asio::io_context& io, const CancelToken& cancel) {
  auto fut = asio::co_spawn(
      io,
      [&]() -> asio::awaitable<DecisionResult> {
        co_return co_await backend.Evaluate(std::move(req), cancel);
      },
      asio::use_future);
  io.run();
  io.restart();
  return fut.get();
}

DecisionRequest SampleMultiQuestionRequest() {
  DecisionRequest req;
  req.input = DecisionInput::FromText("Refund my cracked mug order #42 please.");
  req.questions.emplace(
      "needs_tools",
      DecisionQuestion::Noul("Does handling this message require order tools?",
                             "Needs database or refund tool access",
                             "Pure chitchat"));
  req.questions.emplace(
      "route",
      DecisionQuestion::Choice(
          "Which model tier should handle this turn?",
          {{"flash", "Routine support or lookup"},
           {"pro", "Complex multi-step reasoning or dispute"}}));
  req.questions.emplace(
      "complexity",
      DecisionQuestion::Score(
          "Rate reasoning complexity.",
          {"Trivial greeting", "Moderate task", "Deep analytical synthesis"}));
  return req;
}

TEST(GeminiDecisionBackendTest,
     EvaluatesBatchQuestionsOverGeminiDecisionsProtocol) {
  asio::io_context io;
  const std::string canned_response = R"({
    "model": "gemini-decision-1",
    "answers": {
      "needs_tools": {
        "type": "noul",
        "noul": 0.96,
        "confidence": 0.96
      },
      "route": {
        "type": "choice",
        "choice": "flash",
        "confidence": 0.88,
        "probabilities": {
          "flash": 0.88,
          "pro": 0.12
        }
      },
      "complexity": {
        "type": "score",
        "score": 1.15,
        "confidence": 0.82,
        "probabilities": {
          "0": 0.05,
          "1": 0.75,
          "2": 0.20
        }
      }
    },
    "usage": {
      "total_input_tokens": 148,
      "total_output_tokens": 0,
      "total_tokens": 148
    }
  })";

  testing::FakeHttpClient http({{.body = canned_response}});
  GeminiDecisionOptions opts;
  opts.api_key = "goog-secret-key-123";
  auto backend = GeminiDecisionBackend::Create(opts, http);

  EXPECT_EQ(backend->Describe(), "gemini-decision:gemini-decision-1");
  EXPECT_EQ(std::string(backend->Describe()).find("goog-secret-key-123"),
            std::string::npos);

  CancelSource cancel;
  DecisionResult res =
      RunEvaluate(*backend, SampleMultiQuestionRequest(), io, cancel.Token());

  ASSERT_FALSE(res.degraded) << res.status;
  EXPECT_EQ(res.fallback_reason, DecisionFallbackReason::kNone);
  EXPECT_TRUE(res.status.ok());
  EXPECT_EQ(res.model, "gemini-decision-1");
  EXPECT_EQ(res.usage.input_tokens, 148);
  EXPECT_EQ(res.usage.output_tokens, 0);

  // Verify wire request shape and credential isolation.
  ASSERT_EQ(http.requests().size(), 1u);
  const auto& req = http.requests()[0];
  EXPECT_EQ(req.url,
            "https://generativelanguage.googleapis.com/v1beta/decisions");
  EXPECT_EQ(req.body.find("goog-secret-key-123"), std::string::npos);
  bool saw_key_header = false;
  for (const auto& [k, v] : req.headers) {
    if (k == "x-goog-api-key") {
      EXPECT_EQ(v, "goog-secret-key-123");
      saw_key_header = true;
    }
  }
  EXPECT_TRUE(saw_key_header);

  const json sent = json::parse(req.body);
  EXPECT_EQ(sent["model"], "gemini-decision-1");
  EXPECT_EQ(sent["input"], "Refund my cracked mug order #42 please.");
  EXPECT_EQ(sent["questions"]["needs_tools"]["type"], "noul");
  EXPECT_EQ(sent["questions"]["needs_tools"]["criteria"]["true"],
            "Needs database or refund tool access");
  EXPECT_EQ(sent["questions"]["route"]["type"], "choice");
  EXPECT_EQ(sent["questions"]["route"]["criteria"]["flash"],
            "Routine support or lookup");
  EXPECT_EQ(sent["questions"]["complexity"]["type"], "score");
  ASSERT_EQ(sent["questions"]["complexity"]["criteria"].size(), 3u);

  // Verify typed lookups and min_confidence filtering.
  const NoulAnswer* noul = res.FindNoul("needs_tools", 0.90);
  ASSERT_NE(noul, nullptr);
  EXPECT_DOUBLE_EQ(noul->probability, 0.96);
  EXPECT_DOUBLE_EQ(noul->confidence, 0.96);
  EXPECT_EQ(res.FindNoul("needs_tools", 0.99), nullptr);

  const ChoiceAnswer* choice = res.FindChoice("route", 0.85);
  ASSERT_NE(choice, nullptr);
  EXPECT_EQ(choice->choice, "flash");
  EXPECT_DOUBLE_EQ(choice->probabilities.at("flash"), 0.88);
  EXPECT_EQ(res.FindScore("route"), nullptr);  // wrong type returns nullptr

  const ScoreAnswer* score = res.FindScore("complexity", 0.80);
  ASSERT_NE(score, nullptr);
  EXPECT_DOUBLE_EQ(score->score, 1.15);
  EXPECT_DOUBLE_EQ(score->probabilities.at(1), 0.75);
}

TEST(GeminiDecisionBackendTest, SupportsMultimodalImageAndFileInputs) {
  DecisionRequest req;
  req.input = DecisionInput::FromParts({
      DecisionInputPart::Text("Inspect the receipt photo and invoice PDF."),
      DecisionInputPart::ImageBase64("image/jpeg", "YWJjMTIz", "low"),
      DecisionInputPart::FileUri(
          "application/pdf",
          "https://generativelanguage.googleapis.com/v1beta/files/f1"),
  });
  req.questions.emplace("has_receipt",
                        DecisionQuestion::Noul("Is a legible receipt visible?"));

  auto body_or = BuildDecisionRequestBody("gemini-decision-1", req);
  ASSERT_TRUE(body_or.ok()) << body_or.status();
  const json body = json::parse(*body_or);
  ASSERT_TRUE(body["input"].is_array());
  ASSERT_EQ(body["input"].size(), 3u);
  EXPECT_EQ(body["input"][0]["type"], "text");
  EXPECT_EQ(body["input"][0]["text"],
            "Inspect the receipt photo and invoice PDF.");
  EXPECT_EQ(body["input"][1]["type"], "image");
  EXPECT_EQ(body["input"][1]["mime_type"], "image/jpeg");
  EXPECT_EQ(body["input"][1]["data"], "YWJjMTIz");
  EXPECT_EQ(body["input"][1]["resolution"], "low");
  EXPECT_EQ(body["input"][2]["type"], "document");
  EXPECT_EQ(body["input"][2]["mime_type"], "application/pdf");
  EXPECT_EQ(body["input"][2]["file_uri"],
            "https://generativelanguage.googleapis.com/v1beta/files/f1");
}

TEST(GeminiDecisionBackendTest,
     SupportsSystemOneWireProtocolForJevAndOpenRouter) {
  asio::io_context io;
  // SystemOne (/v1/systemone) omits explicit `confidence` on `noul` answers and
  // reports `usage.input_tokens`.
  const std::string system_one_resp = R"({
    "model": "jev-1.13.0",
    "answers": {
      "urgent": {
        "type": "noul",
        "noul": 0.92
      }
    },
    "usage": {
      "input_tokens": 64,
      "output_tokens": 0
    }
  })";

  testing::FakeHttpClient http({{.body = system_one_resp}});
  GeminiDecisionOptions opts;
  opts.base_url = "https://openrouter.ai/api/v1/";
  opts.api_key = "or-secret-token";
  opts.model = "typesafe/jev-latest";
  opts.protocol = DecisionWireProtocol::kSystemOne;
  auto backend = GeminiDecisionBackend::Create(opts, http);

  EXPECT_EQ(backend->Describe(), "systemone:typesafe/jev-latest");
  EXPECT_EQ(std::string(backend->Describe()).find("or-secret-token"),
            std::string::npos);

  DecisionRequest req;
  req.input = DecisionInput::FromJson(
      R"({"event":"mcp.notification","source":"render_worker"})");
  req.questions.emplace("urgent",
                        DecisionQuestion::Noul("Should the agent wake now?"));

  CancelSource cancel;
  DecisionResult res = RunEvaluate(*backend, std::move(req), io, cancel.Token());
  ASSERT_FALSE(res.degraded) << res.status;
  EXPECT_EQ(res.model, "jev-1.13.0");
  EXPECT_EQ(res.usage.input_tokens, 64);
  EXPECT_EQ(res.usage.output_tokens, 0);

  const NoulAnswer* urgent = res.FindNoul("urgent", 0.90);
  ASSERT_NE(urgent, nullptr);
  EXPECT_DOUBLE_EQ(urgent->probability, 0.92);
  // Calibrated binary confidence defaults to max(p, 1-p) when omitted.
  EXPECT_DOUBLE_EQ(urgent->confidence, 0.92);

  ASSERT_EQ(http.requests().size(), 1u);
  const auto& wire_req = http.requests()[0];
  EXPECT_EQ(wire_req.url, "https://openrouter.ai/api/v1/systemone");
  bool saw_bearer = false;
  for (const auto& [k, v] : wire_req.headers) {
    EXPECT_NE(k, "x-goog-api-key");
    if (k == "Authorization") {
      EXPECT_EQ(v, "Bearer or-secret-token");
      saw_bearer = true;
    }
  }
  EXPECT_TRUE(saw_bearer);

  const json sent = json::parse(wire_req.body);
  EXPECT_FALSE(sent.contains("input"));
  ASSERT_TRUE(sent.contains("state"));
  EXPECT_EQ(sent["state"]["event"], "mcp.notification");
}

TEST(GeminiDecisionBackendTest, EmptyApiKeyOmitsAuthenticationHeaders) {
  asio::io_context io;
  testing::FakeHttpClient http(
      {{.body = R"({"answers":{"flag":{"type":"noul","noul":0.2}}})"}});
  GeminiDecisionOptions opts;
  opts.api_key = "";
  auto backend = GeminiDecisionBackend::Create(opts, http);

  DecisionRequest req;
  req.input = DecisionInput::FromText("ping");
  req.questions.emplace("flag", DecisionQuestion::Noul("Is urgent?"));

  CancelSource cancel;
  DecisionResult res = RunEvaluate(*backend, std::move(req), io, cancel.Token());
  ASSERT_FALSE(res.degraded);
  ASSERT_EQ(http.requests().size(), 1u);
  for (const auto& [k, _] : http.requests()[0].headers) {
    EXPECT_NE(k, "x-goog-api-key");
    EXPECT_NE(k, "Authorization");
  }
}

TEST(GeminiDecisionBackendTest,
     HardTimeoutOverRealHttpsClientTearsDownSocketAndFailsOpen) {
  asio::io_context io;
  asio::ip::tcp::acceptor acceptor(
      io, asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
  const uint16_t port = acceptor.local_endpoint().port();

  // Accept one connection and hold it silent for 2 seconds (far beyond the
  // 40ms decision timeout) until the client closes or the test finishes.
  auto server_hold = std::make_shared<asio::steady_timer>(io);
  asio::co_spawn(
      io,
      [&acceptor, server_hold]() -> asio::awaitable<void> {
        auto [ec, sock] = co_await acceptor.async_accept(
            asio::as_tuple(asio::use_awaitable));
        if (ec) co_return;
        server_hold->expires_after(std::chrono::seconds(2));
        (void)co_await server_hold->async_wait(
            asio::as_tuple(asio::use_awaitable));
        asio::error_code ignored;
        sock.close(ignored);
      },
      asio::detached);

  net::HttpsClientOptions http_opts;
  http_opts.connect_timeout = std::chrono::seconds(5);
  http_opts.read_timeout = std::chrono::seconds(5);
  net::HttpsClient https_client(io, http_opts);

  GeminiDecisionOptions opts;
  opts.base_url = absl::StrCat("http://127.0.0.1:", port, "/v1beta");
  opts.timeout = std::chrono::milliseconds(40);
  auto backend = GeminiDecisionBackend::Create(opts, https_client);

  const auto start = std::chrono::steady_clock::now();
  DecisionResult res;
  CancelSource cancel;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        DecisionRequest req;
        req.input = DecisionInput::FromText("check timeout");
        req.questions.emplace("q", DecisionQuestion::Noul("yes?"));
        res = co_await backend->Evaluate(std::move(req), cancel.Token());
        server_hold->cancel();
        asio::error_code ignored;
        acceptor.close(ignored);
      },
      asio::detached);
  io.run();
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start);

  // Must fail open close to the 40ms budget (well under the 2s server hold).
  EXPECT_LT(elapsed.count(), 1000);
  EXPECT_TRUE(res.degraded);
  EXPECT_EQ(res.fallback_reason, DecisionFallbackReason::kTimeout);
  EXPECT_TRUE(absl::IsDeadlineExceeded(res.status));
  EXPECT_TRUE(res.answers.empty());
  EXPECT_EQ(res.FindNoul("q"), nullptr);
}

class UncooperativeSlowHttpClient : public net::IHttpClient {
 public:
  explicit UncooperativeSlowHttpClient(std::chrono::milliseconds delay)
      : delay_(delay) {}

  asio::awaitable<absl::Status> PostSse(net::HttpRequest,
                                        const net::SseHandler&,
                                        const CancelToken&) override {
    co_return absl::UnimplementedError("unused");
  }

  // Deliberately ignores `CancelToken` to prove Asio parallel_group
  // cancellation still enforces the hard deadline without leaking coroutines.
  asio::awaitable<absl::StatusOr<std::string>> Post(
      net::HttpRequest, const CancelToken&, net::HttpResponseHead*) override {
    asio::steady_timer timer(co_await asio::this_coro::executor);
    timer.expires_after(delay_);
    auto [ec] = co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
    if (ec) co_return absl::CancelledError("aborted");
    co_return std::string(R"({"answers":{}})");
  }

 private:
  std::chrono::milliseconds delay_;
};

TEST(GeminiDecisionBackendTest,
     PerRequestTimeoutOverrideEnforcesDeadlineEvenOnUncooperativeClient) {
  asio::io_context io;
  UncooperativeSlowHttpClient slow_http(std::chrono::seconds(2));
  GeminiDecisionOptions opts;
  opts.timeout = std::chrono::seconds(5);  // generous backend default
  auto backend = GeminiDecisionBackend::Create(opts, slow_http);

  DecisionRequest req;
  req.input = DecisionInput::FromText("fast turn");
  req.questions.emplace("q", DecisionQuestion::Noul("yes?"));
  req.timeout_override = std::chrono::milliseconds(30);

  CancelSource cancel;
  DecisionResult res = RunEvaluate(*backend, std::move(req), io, cancel.Token());
  EXPECT_TRUE(res.degraded);
  EXPECT_EQ(res.fallback_reason, DecisionFallbackReason::kTimeout);
  EXPECT_TRUE(absl::IsDeadlineExceeded(res.status));
}

TEST(GeminiDecisionBackendTest, PreCancelledAndMidFlightCancelFailOpen) {
  asio::io_context io;
  testing::FakeHttpClient http(
      {{.body = R"({"answers":{"q":{"type":"noul","noul":0.9}}})"}});
  auto backend = GeminiDecisionBackend::Create(GeminiDecisionOptions{}, http);

  DecisionRequest req;
  req.input = DecisionInput::FromText("cancelled turn");
  req.questions.emplace("q", DecisionQuestion::Noul("yes?"));

  CancelSource pre_cancel;
  pre_cancel.Cancel();
  DecisionResult res =
      RunEvaluate(*backend, req, io, pre_cancel.Token());
  EXPECT_TRUE(res.degraded);
  EXPECT_EQ(res.fallback_reason, DecisionFallbackReason::kCancelled);
  EXPECT_TRUE(absl::IsCancelled(res.status));
  EXPECT_EQ(http.attempts(), 0);

  // Mid-flight cancel while HTTP call is parked.
  UncooperativeSlowHttpClient slow_http(std::chrono::seconds(2));
  GeminiDecisionOptions slow_opts;
  slow_opts.timeout = std::chrono::seconds(5);
  auto slow_backend = GeminiDecisionBackend::Create(slow_opts, slow_http);

  CancelSource mid_cancel;
  DecisionResult mid_res;
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        asio::steady_timer trigger(co_await asio::this_coro::executor);
        trigger.expires_after(std::chrono::milliseconds(20));
        auto [ec] =
            co_await trigger.async_wait(asio::as_tuple(asio::use_awaitable));
        if (!ec) mid_cancel.Cancel();
      },
      asio::detached);
  const auto cancel_start = std::chrono::steady_clock::now();
  asio::co_spawn(
      io,
      [&]() -> asio::awaitable<void> {
        mid_res = co_await slow_backend->Evaluate(req, mid_cancel.Token());
      },
      asio::detached);
  io.run();
  io.restart();
  const auto cancel_elapsed =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - cancel_start);

  // Mid-flight cancel must abort promptly (~20ms), not wait for the 2s slow
  // client or 5s deadline.
  EXPECT_LT(cancel_elapsed.count(), 1000);
  EXPECT_TRUE(mid_res.degraded);
  EXPECT_EQ(mid_res.fallback_reason, DecisionFallbackReason::kCancelled);
  EXPECT_TRUE(absl::IsCancelled(mid_res.status));
}

TEST(GeminiDecisionBackendTest,
     TransportErrorsAndSecretEchoesFailOpenWithScrubbedStatus) {
  asio::io_context io;
  testing::FakeHttpClient http({
      {.status = absl::UnavailableError(
           "upstream proxy error for key super-secret-key")},
  });
  GeminiDecisionOptions opts;
  opts.api_key = "super-secret-key";
  auto backend = GeminiDecisionBackend::Create(opts, http);

  DecisionRequest req;
  req.input = DecisionInput::FromText("hi");
  req.questions.emplace("q", DecisionQuestion::Noul("yes?"));

  CancelSource cancel;
  DecisionResult res = RunEvaluate(*backend, std::move(req), io, cancel.Token());
  EXPECT_TRUE(res.degraded);
  EXPECT_EQ(res.fallback_reason, DecisionFallbackReason::kTransportError);
  EXPECT_TRUE(absl::IsUnavailable(res.status));
  EXPECT_EQ(std::string(res.status.message()).find("super-secret-key"),
            std::string::npos);
  EXPECT_NE(std::string(res.status.message()).find("[REDACTED]"),
            std::string::npos);
}

TEST(GeminiDecisionBackendTest,
     MalformedPayloadsAndOutOfContractAnswersFailOpenWithoutThrowing) {
  DecisionRequest req = SampleMultiQuestionRequest();

  const std::vector<std::string> bad_payloads = {
      "not json at all",
      R"([1, 2, 3])",
      R"({"model":"gemini-decision-1"})",
      R"({"answers":42})",
      // Missing one of the requested questions ("complexity"):
      R"({"answers":{"needs_tools":{"noul":0.5},"route":{"choice":"flash"}}})",
      // Undeclared choice option (closed-set injection attempt):
      R"({"answers":{"needs_tools":{"noul":0.5},"route":{"choice":"evil_model"},"complexity":{"score":1.0}}})",
      // Probability > 1.0:
      R"({"answers":{"needs_tools":{"noul":1.5},"route":{"choice":"flash"},"complexity":{"score":1.0}}})",
      // Rubric score outside [0, levels.size() - 1]:
      R"({"answers":{"needs_tools":{"noul":0.5},"route":{"choice":"flash"},"complexity":{"score":4.2}}})",
      // Wrong field types (string instead of number):
      R"({"answers":{"needs_tools":{"noul":"yes"},"route":{"choice":123},"complexity":{"score":null}}})",
      // Present-but-malformed confidence must fail open (never synthesize high
      // confidence from probability and bypass min_confidence gates):
      R"({"answers":{"needs_tools":{"noul":0.95,"confidence":"0.10"},"route":{"choice":"flash","confidence":0.9},"complexity":{"score":1.0,"confidence":0.8}}})",
      R"({"answers":{"needs_tools":{"noul":0.95,"confidence":1.5},"route":{"choice":"flash","confidence":0.9},"complexity":{"score":1.0,"confidence":0.8}}})",
      // Present-but-malformed probabilities must fail open:
      R"({"answers":{"needs_tools":{"noul":0.95},"route":{"choice":"flash","probabilities":{"flash":"0.88"}},"complexity":{"score":1.0}}})",
      R"({"answers":{"needs_tools":{"noul":0.95},"route":{"choice":"flash","probabilities":"invalid"},"complexity":{"score":1.0}}})",
      R"({"answers":{"needs_tools":{"noul":0.95},"route":{"choice":"flash"},"complexity":{"score":1.0,"probabilities":{"0":"0.5"}}}})",
      R"({"answers":{"needs_tools":{"noul":0.95},"route":{"choice":"flash"},"complexity":{"score":1.0,"probabilities":123}}})",
  };

  for (const auto& payload : bad_payloads) {
    asio::io_context io;
    testing::FakeHttpClient http({{.body = payload}});
    auto backend = GeminiDecisionBackend::Create(GeminiDecisionOptions{}, http);
    CancelSource cancel;
    DecisionResult res = RunEvaluate(*backend, req, io, cancel.Token());
    EXPECT_TRUE(res.degraded) << "Payload should have failed open: " << payload;
    EXPECT_EQ(res.fallback_reason, DecisionFallbackReason::kProtocolError)
        << "Payload: " << payload;
    EXPECT_TRUE(res.answers.empty());
    EXPECT_EQ(res.FindChoice("route"), nullptr);
  }
}

TEST(GeminiDecisionBackendTest, InvalidRequestsFailOpenWithoutNetworkCall) {
  asio::io_context io;
  testing::FakeHttpClient http({});
  auto backend = GeminiDecisionBackend::Create(GeminiDecisionOptions{}, http);
  CancelSource cancel;

  // Empty questions map.
  DecisionRequest no_questions;
  no_questions.input = DecisionInput::FromText("hello");
  DecisionResult r1 =
      RunEvaluate(*backend, std::move(no_questions), io, cancel.Token());
  EXPECT_TRUE(r1.degraded);
  EXPECT_EQ(r1.fallback_reason, DecisionFallbackReason::kInvalidRequest);

  // Choice with < 2 options.
  DecisionRequest one_choice;
  one_choice.input = DecisionInput::FromText("hello");
  one_choice.questions.emplace(
      "bad_choice",
      DecisionQuestion::Choice("pick", {{"only_one", "single option"}}));
  DecisionResult r2 =
      RunEvaluate(*backend, std::move(one_choice), io, cancel.Token());
  EXPECT_TRUE(r2.degraded);
  EXPECT_EQ(r2.fallback_reason, DecisionFallbackReason::kInvalidRequest);

  // Score with < 2 levels.
  DecisionRequest one_level;
  one_level.input = DecisionInput::FromText("hello");
  one_level.questions.emplace("bad_score",
                              DecisionQuestion::Score("rate", {"only level 0"}));
  DecisionResult r3 =
      RunEvaluate(*backend, std::move(one_level), io, cancel.Token());
  EXPECT_TRUE(r3.degraded);
  EXPECT_EQ(r3.fallback_reason, DecisionFallbackReason::kInvalidRequest);

  EXPECT_EQ(http.attempts(), 0);
}

TEST(GeminiDecisionBackendTest,
     TruncatedUtf8InputIsSanitizedLenientlyWithoutThrowing) {
  asio::io_context io;
  testing::FakeHttpClient http(
      {{.body = R"({"answers":{"q":{"type":"noul","noul":0.8,"confidence":0.8}}})"}});
  auto backend = GeminiDecisionBackend::Create(GeminiDecisionOptions{}, http);

  // Truncated multi-byte UTF-8 sequence ("\xE4\xBD") plus stray 0xFF byte.
  DecisionRequest req;
  req.input = DecisionInput::FromText(std::string("log: \xE4\xBD\xFF end"));
  req.questions.emplace("q", DecisionQuestion::Noul("Is error?"));

  auto body_or = BuildDecisionRequestBody("gemini-decision-1", req);
  ASSERT_TRUE(body_or.ok()) << body_or.status();
  const json parsed_req = json::parse(*body_or, nullptr, false);
  ASSERT_FALSE(parsed_req.is_discarded());
  EXPECT_TRUE(parsed_req["input"].is_string());

  CancelSource cancel;
  DecisionResult res = RunEvaluate(*backend, std::move(req), io, cancel.Token());
  ASSERT_FALSE(res.degraded) << res.status;
  ASSERT_NE(res.FindNoul("q", 0.75), nullptr);
}

}  // namespace
}  // namespace agentflow
