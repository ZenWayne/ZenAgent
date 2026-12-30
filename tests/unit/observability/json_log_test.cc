// tests/unit/observability/json_log_test.cc
#include "agentflow/observability/json_log.h"

#include <chrono>
#include <cstdlib>
#include <mutex>
#include <regex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "absl/strings/match.h"
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "agentflow/observability/trace_context.h"

namespace agentflow::observability {
namespace {

using json = nlohmann::json;

TEST(JsonLogTest, SingleLineEscapingAndInvalidUtf8Safety) {
  RequestTraceContext ctx;
  ctx.trace_id = "0123456789abcdef0123456789abcdef";
  ctx.req_id = "req_abc12345";
  ctx.turn_id = "turn_1";
  ctx.session_id = "sess_1";
  ctx.user_id = "user_1";

  const std::string dirty_msg = "line1\nline2\r\n\"quoted\"\t\xE5\x80";
  const std::string line = FormatJsonLogLine(
      LogLevel::kWarn, "test.escape", dirty_msg, ctx,
      {{"detail", "a\nb\rc"}, {"count", 42}, {"level", "spoofed"}});

  // Must be strictly single-line: zero raw CR or LF characters.
  EXPECT_EQ(line.find('\n'), std::string::npos);
  EXPECT_EQ(line.find('\r'), std::string::npos);

  const json parsed = json::parse(line);
  ASSERT_TRUE(parsed.is_object());
  EXPECT_EQ(parsed.at("level"), "warn");  // reserved core key not overwritten
  EXPECT_EQ(parsed.at("event"), "test.escape");
  EXPECT_EQ(parsed.at("service"), GetLogServiceName());
  EXPECT_EQ(parsed.at("trace_id"), "0123456789abcdef0123456789abcdef");
  EXPECT_EQ(parsed.at("req_id"), "req_abc12345");
  EXPECT_EQ(parsed.at("turn_id"), "turn_1");
  EXPECT_EQ(parsed.at("session_id"), "sess_1");
  EXPECT_EQ(parsed.at("user_id"), "user_1");
  EXPECT_EQ(parsed.at("detail"), "a\nb\rc");
  EXPECT_EQ(parsed.at("count"), 42);

  // Verify UTC ISO-8601 millisecond timestamp format.
  const std::string ts = parsed.at("ts").get<std::string>();
  const std::regex ts_re(R"(^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z$)");
  EXPECT_TRUE(std::regex_match(ts, ts_re)) << "unexpected ts: " << ts;
}

TEST(JsonLogTest, OmitsEmptyContextFieldsAndExtractsTraceIdFromTraceparent) {
  RequestTraceContext ctx;
  ctx.traceparent =
      "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01";
  ctx.req_id = "req_only";

  const json parsed = json::parse(
      FormatJsonLogLine(LogLevel::kInfo, "test.ctx", "hello", ctx));
  EXPECT_EQ(parsed.at("trace_id"), "4bf92f3577b34da6a3ce929d0e0e4736");
  EXPECT_EQ(parsed.at("req_id"), "req_only");
  EXPECT_FALSE(parsed.contains("turn_id"));
  EXPECT_FALSE(parsed.contains("session_id"));
  EXPECT_FALSE(parsed.contains("user_id"));
  EXPECT_FALSE(parsed.contains("tool_call_id"));
}

TEST(JsonLogTest, TraceContextHeadersSynthesizeTraceparentAndRejectCrlf) {
  RequestTraceContext ctx;
  ctx.trace_id = "4bf92f3577b34da6a3ce929d0e0e4736";
  ctx.req_id = "req_12345678";
  ctx.turn_id = "turn_9";
  ctx.tool_call_id = "call_7";

  std::vector<std::pair<std::string, std::string>> headers = {
      {"x-request-id", "already-set"},
  };
  ctx.AppendHttpHeaders(headers, /*include_tool_call_id=*/true);

  auto find_header = [&](std::string_view name) -> std::string {
    for (const auto& [k, v] : headers) {
      if (absl::EqualsIgnoreCase(k, name)) {
        return v;
      }
    }
    return {};
  };

  // Existing header (case-insensitive) is preserved, not duplicated.
  EXPECT_EQ(find_header("X-Request-Id"), "already-set");
  EXPECT_EQ(find_header("X-Turn-Id"), "turn_9");
  EXPECT_EQ(find_header("X-Tool-Call-Id"), "call_7");

  const std::string tp = find_header("traceparent");
  EXPECT_EQ(RequestTraceContext::ExtractTraceIdFromTraceparent(tp),
            "4bf92f3577b34da6a3ce929d0e0e4736");

  // CRLF injection attempt must be dropped.
  RequestTraceContext bad;
  bad.req_id = "req_bad\r\nX-Evil: 1";
  bad.turn_id = "turn_bad\n";
  std::vector<std::pair<std::string, std::string>> bad_headers;
  bad.AppendHttpHeaders(bad_headers, true);
  EXPECT_TRUE(bad_headers.empty());
}

TEST(JsonLogTest, TraceparentValidationAndUpsertHeaderDeduplication) {
  EXPECT_TRUE(RequestTraceContext::IsValidTraceparent(
      "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"));
  EXPECT_TRUE(RequestTraceContext::IsValidTraceparent(
      "00-4BF92F3577B34DA6A3CE929D0E0E4736-00F067AA0BA902B7-01"));
  // Invalid W3C traceparent variants must all be rejected.
  EXPECT_FALSE(RequestTraceContext::IsValidTraceparent(""));
  EXPECT_FALSE(RequestTraceContext::IsValidTraceparent("not-a-traceparent"));
  EXPECT_FALSE(RequestTraceContext::IsValidTraceparent(
      "ff-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"));
  EXPECT_FALSE(RequestTraceContext::IsValidTraceparent(
      "00-00000000000000000000000000000000-00f067aa0ba902b7-01"));
  EXPECT_FALSE(RequestTraceContext::IsValidTraceparent(
      "00-4bf92f3577b34da6a3ce929d0e0e4736-0000000000000000-01"));
  EXPECT_FALSE(RequestTraceContext::IsValidTraceparent(
      "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01\r\nX-Evil: 1"));

  RequestTraceContext invalid_tp;
  invalid_tp.traceparent = "not-a-valid-traceparent";
  EXPECT_TRUE(invalid_tp.EffectiveTraceparent().empty());

  RequestTraceContext upper_tp;
  upper_tp.traceparent =
      "00-4BF92F3577B34DA6A3CE929D0E0E4736-00F067AA0BA902B7-01";
  EXPECT_EQ(upper_tp.EffectiveTraceparent(),
            "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01");

  std::vector<std::pair<std::string, std::string>> headers = {
      {"Traceparent", "00-11111111111111111111111111111111-2222222222222222-01"},
      {"TRACEPARENT", "00-33333333333333333333333333333333-4444444444444444-01"},
      {"x-turn-id", "old_turn"},
  };
  RequestTraceContext::UpsertHeader(
      headers, "traceparent",
      "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01");
  RequestTraceContext::UpsertHeader(headers, "X-Turn-Id", "new_turn");
  RequestTraceContext::UpsertHeader(headers, "X-Tool-Call-Id", "call_new");
  // Unsafe value must be ignored without corrupting existing headers.
  RequestTraceContext::UpsertHeader(headers, "X-Turn-Id", "bad\r\nval");

  ASSERT_EQ(headers.size(), 3u);
  EXPECT_EQ(headers[0].first, "traceparent");
  EXPECT_EQ(headers[0].second,
            "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01");
  EXPECT_EQ(headers[1].first, "X-Turn-Id");
  EXPECT_EQ(headers[1].second, "new_turn");
  EXPECT_EQ(headers[2].first, "X-Tool-Call-Id");
  EXPECT_EQ(headers[2].second, "call_new");
}

TEST(JsonLogTest, LevelFilteringRespectsEnvAndOverride) {
  std::vector<std::string> lines;
  ScopedLogSink sink([&](std::string_view line) { lines.emplace_back(line); });

  SetLogLevel(LogLevel::kWarn);
  LogDebug("e.debug", "drop");
  LogInfo("e.info", "drop");
  LogWarn("e.warn", "keep");
  LogError("e.error", "keep");
  EXPECT_EQ(lines.size(), 2u);

  lines.clear();
  SetLogLevel(std::nullopt);
  ::setenv("ZEN_LOG_LEVEL", "error", 1);
  LogWarn("e.warn", "drop");
  LogError("e.error", "keep");
  ::unsetenv("ZEN_LOG_LEVEL");
  EXPECT_EQ(lines.size(), 1u);
  EXPECT_EQ(json::parse(lines[0]).at("event"), "e.error");
}

TEST(JsonLogTest, TruncateUtf8RespectsCodepointBoundaries) {
  // Each CJK char is 3 bytes in UTF-8 ("中" = E4 B8 AD).
  const std::string text = "中中中中中中中中中中";  // 30 bytes
  const std::string out = TruncateUtf8(text, 20);
  EXPECT_LE(out.size(), 20u);
  EXPECT_NE(out.find("...[truncated]"), std::string::npos);
  // Must serialize cleanly as valid UTF-8 JSON without replacement chars.
  const std::string dumped = json(out).dump();
  EXPECT_FALSE(dumped.empty());
}

TEST(JsonLogTest, ElapsedMsRoundsToTenthOfMillisecond) {
  const auto base = std::chrono::steady_clock::time_point{};
  EXPECT_DOUBLE_EQ(ElapsedMs(base, base), 0.0);
  EXPECT_DOUBLE_EQ(ElapsedMs(base, base + std::chrono::microseconds(49)), 0.0);
  EXPECT_DOUBLE_EQ(ElapsedMs(base, base + std::chrono::microseconds(50)), 0.1);
  EXPECT_DOUBLE_EQ(ElapsedMs(base, base + std::chrono::microseconds(1234)), 1.2);
  EXPECT_DOUBLE_EQ(ElapsedMs(base, base + std::chrono::microseconds(1250)), 1.3);
  EXPECT_DOUBLE_EQ(ElapsedMs(base, base + std::chrono::milliseconds(1000)),
                   1000.0);

  const auto before = std::chrono::steady_clock::now();
  EXPECT_GE(ElapsedMs(before), 0.0);
}

TEST(JsonLogTest, ConcurrentLoggingIsThreadSafe) {
  std::mutex mu;
  std::vector<std::string> lines;
  ScopedLogSink sink([&](std::string_view line) {
    std::lock_guard<std::mutex> lk(mu);
    lines.emplace_back(line);
  });
  SetLogLevel(LogLevel::kInfo);

  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([t]() {
      for (int i = 0; i < 25; ++i) {
        LogInfo("test.concurrent", "msg", {}, {{"t", t}, {"i", i}});
      }
    });
  }
  for (auto& th : threads) th.join();
  SetLogLevel(std::nullopt);

  ASSERT_EQ(lines.size(), 100u);
  for (const auto& line : lines) {
    EXPECT_NO_THROW((void)json::parse(line));
  }
}

}  // namespace
}  // namespace agentflow::observability
