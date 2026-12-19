// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/net/http_parse_test.cc
#include "agentflow/net/http_parse.h"

#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace agentflow::net {
namespace {

TEST(SseEventFramerTest, PreservesFragmentedMetadataAndMultilineData) {
  SseEventFramer f;
  EXPECT_TRUE(f.Feed(": heartbeat\r\nid: ev-1\r\nevent: message\r\nretry: 500\r\ndata: first\r\n").empty());
  auto frames = f.Feed("data: second\r\n\r\n");
  ASSERT_EQ(frames.size(), 1u);
  EXPECT_EQ(frames[0].id, "ev-1");
  EXPECT_EQ(frames[0].event, "message");
  EXPECT_EQ(frames[0].retry_ms, 500u);
  EXPECT_EQ(frames[0].data, "first\nsecond");
}

TEST(SseEventFramerTest, PreservesEmptyIdResetAndIgnoresInvalidFields) {
  SseEventFramer f;
  auto frames = f.Feed("id:\nretry: invalid\ndata: x\n\n");
  ASSERT_EQ(frames.size(), 1u);
  ASSERT_TRUE(frames[0].id);
  EXPECT_TRUE(frames[0].id->empty());
  EXPECT_FALSE(frames[0].retry_ms);
  EXPECT_TRUE(f.Feed(": comment\n\n").empty());
}

TEST(SseEventFramerTest, BoundsUnterminatedEvents) {
  SseEventFramer f;
  EXPECT_TRUE(f.Feed(std::string(65537, 'x')).empty());
  EXPECT_TRUE(f.exceeded_limit());
}

TEST(ParseUrlTest, HttpsDefaultsToPort443) {
  auto u = ParseUrl("https://api.openai.com/v1/chat/completions");
  ASSERT_TRUE(u.ok()) << u.status().message();
  EXPECT_EQ(u->host, "api.openai.com");
  EXPECT_EQ(u->port, "443");
  EXPECT_EQ(u->target, "/v1/chat/completions");
  EXPECT_TRUE(u->tls);
}

TEST(ParseUrlTest, ExplicitPortAndPlainHttp) {
  auto u = ParseUrl("http://127.0.0.1:11434/v1/chat/completions");
  ASSERT_TRUE(u.ok());
  EXPECT_EQ(u->host, "127.0.0.1");
  EXPECT_EQ(u->port, "11434");
  EXPECT_EQ(u->target, "/v1/chat/completions");
  EXPECT_FALSE(u->tls);
}

TEST(ParseUrlTest, MissingPathBecomesRoot) {
  auto u = ParseUrl("https://example.com");
  ASSERT_TRUE(u.ok());
  EXPECT_EQ(u->target, "/");
}

TEST(ParseUrlTest, RejectsUnsupportedScheme) {
  EXPECT_FALSE(ParseUrl("ftp://example.com/x").ok());
  EXPECT_FALSE(ParseUrl("example.com/x").ok());
}

TEST(ParseUrlTest, HandlesIpv6LiteralHosts) {
  auto with_port = ParseUrl("https://[::1]:8443/v1");
  ASSERT_TRUE(with_port.ok());
  EXPECT_EQ(with_port->host, "::1");     // brackets stripped for the resolver
  EXPECT_EQ(with_port->port, "8443");
  EXPECT_EQ(with_port->target, "/v1");

  auto no_port = ParseUrl("https://[::1]/v1");
  ASSERT_TRUE(no_port.ok());
  EXPECT_EQ(no_port->host, "::1");
  EXPECT_EQ(no_port->port, "443");       // scheme default, NOT a garbage split
  EXPECT_EQ(no_port->target, "/v1");

  EXPECT_FALSE(ParseUrl("https://[::1/v1").ok());   // unclosed bracket
}

TEST(ParseResponseHeadTest, ParsesStatusAndHeadersCaseInsensitively) {
  const std::string raw =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: text/event-stream\r\n"
      "Transfer-Encoding: chunked\r\n"
      "\r\n"
      "body-starts-here";
  auto h = ParseResponseHead(raw);
  ASSERT_TRUE(h.ok());
  EXPECT_EQ(h->status_code, 200);
  EXPECT_TRUE(h->chunked);
  EXPECT_EQ(raw.substr(h->head_bytes), "body-starts-here");
  EXPECT_EQ(h->content_length, -1);
  ASSERT_EQ(h->headers.size(), 2u);
  EXPECT_EQ(h->headers[0].first, "content-type");
  EXPECT_EQ(h->headers[0].second, "text/event-stream");
  EXPECT_EQ(h->headers[1].first, "transfer-encoding");
  EXPECT_EQ(h->headers[1].second, "chunked");
}

TEST(ParseResponseHeadTest, RejectsAMalformedStatusLine) {
  EXPECT_FALSE(ParseResponseHead("NOTHTTP/1.1 200 OK\r\n\r\n").ok());
  EXPECT_FALSE(ParseResponseHead("HTTP/1.1 abc OK\r\n\r\n").ok());
  EXPECT_FALSE(ParseResponseHead("HTTP/1.1 999 Nope\r\n\r\n").ok());
}

TEST(ParseResponseHeadTest, ReportsContentLengthWhenNotChunked) {
  auto h = ParseResponseHead(
      "HTTP/1.1 429 Too Many Requests\r\nContent-Length: 17\r\n\r\n");
  ASSERT_TRUE(h.ok());
  EXPECT_EQ(h->status_code, 429);
  EXPECT_FALSE(h->chunked);
  EXPECT_EQ(h->content_length, 17);
}

TEST(ParseResponseHeadTest, IncompleteHeadIsNotAnError) {
  // The terminator has not arrived yet — the caller must read more bytes.
  auto h = ParseResponseHead("HTTP/1.1 200 OK\r\nContent-Ty");
  ASSERT_TRUE(h.ok());
  EXPECT_EQ(h->head_bytes, 0u);  // 0 = "not complete yet"
}

TEST(ChunkedDecoderTest, DecodesChunksSplitAcrossFeeds) {
  ChunkedDecoder d;
  auto a = d.Feed("5\r\nhel");
  ASSERT_TRUE(a.ok());
  EXPECT_EQ(*a, "hel");
  auto b = d.Feed("lo\r\n0\r\n\r\n");
  ASSERT_TRUE(b.ok());
  EXPECT_EQ(*b, "lo");
  EXPECT_TRUE(d.complete());
}

TEST(ChunkedDecoderTest, HandlesAChunkSizeLineSplitMidNumber) {
  // Chunk sizes are HEX (RFC 9112 §7.1), so the "10" assembled across these
  // two feeds means SIXTEEN bytes, not ten. The payload below is 16 bytes.
  ChunkedDecoder d;
  auto a = d.Feed("1");
  ASSERT_TRUE(a.ok());
  EXPECT_EQ(*a, "");
  auto b = d.Feed("0\r\n0123456789abcdef\r\n0\r\n\r\n");
  ASSERT_TRUE(b.ok());
  EXPECT_EQ(*b, "0123456789abcdef");
  EXPECT_TRUE(d.complete());
}

TEST(ChunkedDecoderTest, IgnoresChunkExtensions) {
  // "5;name=value" is a chunk size with an extension — RFC 9112 §7.1.1.
  ChunkedDecoder d;
  auto a = d.Feed("5;foo=bar\r\nhello\r\n0\r\n\r\n");
  ASSERT_TRUE(a.ok());
  EXPECT_EQ(*a, "hello");
  EXPECT_TRUE(d.complete());
}

TEST(SseFramerTest, SplitsFramesOnBlankLine) {
  SseFramer f;
  auto got = f.Feed("data: {\"a\":1}\n\ndata: {\"b\":2}\n\n");
  EXPECT_EQ(got, (std::vector<std::string>{R"({"a":1})", R"({"b":2})"}));
  EXPECT_FALSE(f.saw_done());
}

TEST(SseFramerTest, HoldsAPartialFrameUntilItCompletes) {
  SseFramer f;
  EXPECT_TRUE(f.Feed("data: {\"a\":").empty());
  auto got = f.Feed("1}\n\n");
  EXPECT_EQ(got, (std::vector<std::string>{R"({"a":1})"}));
}

TEST(SseFramerTest, DoneSentinelIsConsumedNotDelivered) {
  SseFramer f;
  auto got = f.Feed("data: {\"a\":1}\n\ndata: [DONE]\n\n");
  EXPECT_EQ(got, (std::vector<std::string>{R"({"a":1})"}));
  EXPECT_TRUE(f.saw_done());
}

TEST(SseFramerTest, IgnoresCommentsAndEventLines) {
  SseFramer f;
  auto got = f.Feed(": keep-alive\n\nevent: ping\ndata: {\"a\":1}\n\n");
  EXPECT_EQ(got, (std::vector<std::string>{R"({"a":1})"}));
}

TEST(SseFramerTest, ToleratesCrLfLineEndings) {
  SseFramer f;
  auto got = f.Feed("data: {\"a\":1}\r\n\r\n");
  EXPECT_EQ(got, (std::vector<std::string>{R"({"a":1})"}));
}

TEST(SseFramerTest, JoinsMultipleDataLinesInOneFrame) {
  // Per the SSE spec, multiple data: lines in one frame join with \n.
  SseFramer f;
  auto got = f.Feed("data: line one\ndata: line two\n\n");
  EXPECT_EQ(got, (std::vector<std::string>{"line one\nline two"}));
}

// --- Flush(): the last frame when the peer closes without a blank line ------
//
// A well-behaved OpenAI-style server ends every frame with a blank line and
// signs off with `data: [DONE]`, so Flush() has nothing to do. It matters when
// the server writes its final frame and closes immediately, omitting the
// terminating blank line: Feed() is still holding that frame, and the read
// loop used to just break, dropping the model's last token on the floor.
//
// The SSE spec says an event left incomplete at EOF should be discarded, but
// discarding here loses real content -- and a genuinely truncated payload is
// harmless downstream (StreamAccumulator parses with allow_exceptions=false
// and ignores anything that is not JSON).

TEST(SseFramerTest, FlushDeliversAFinalFrameThatHasNoBlankLine) {
  SseFramer f;
  EXPECT_TRUE(f.Feed("data: {\"a\":1}").empty());  // held: no blank line yet
  EXPECT_EQ(f.Flush(), (std::vector<std::string>{R"({"a":1})"}));
}

TEST(SseFramerTest, FlushIsEmptyWhenEveryFrameWasTerminated) {
  SseFramer f;
  auto got = f.Feed("data: {\"a\":1}\n\n");
  EXPECT_EQ(got, (std::vector<std::string>{R"({"a":1})"}));
  EXPECT_TRUE(f.Flush().empty());
}

TEST(SseFramerTest, FlushHonoursTheDoneSentinel) {
  // An unterminated [DONE] is still the sentinel, not a payload to deliver.
  SseFramer f;
  EXPECT_TRUE(f.Feed("data: [DONE]").empty());
  EXPECT_TRUE(f.Flush().empty());
  EXPECT_TRUE(f.saw_done());
}

TEST(SseFramerTest, FlushIgnoresANonDataRemnant) {
  // A trailing comment or keep-alive is not an event; it must not be delivered.
  SseFramer f;
  EXPECT_TRUE(f.Feed(": keep-alive").empty());
  EXPECT_TRUE(f.Flush().empty());
}

TEST(SseFramerTest, FlushIsIdempotentAndDrainsTheBuffer) {
  SseFramer f;
  f.Feed("data: tail");
  EXPECT_EQ(f.Flush(), (std::vector<std::string>{"tail"}));
  EXPECT_TRUE(f.Flush().empty());
}

}  // namespace
}  // namespace agentflow::net
