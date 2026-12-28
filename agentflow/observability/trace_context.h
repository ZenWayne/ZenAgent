// agentflow/observability/trace_context.h
#ifndef AGENTFLOW_OBSERVABILITY_TRACE_CONTEXT_H_
#define AGENTFLOW_OBSERVABILITY_TRACE_CONTEXT_H_

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace agentflow::observability {

// Lightweight, dependency-free correlation context propagated across HTTP/LLM
// and MCP boundaries and attached to structured JSON log events.
struct RequestTraceContext {
  // 32-char lowercase hex W3C trace id.
  std::string trace_id;
  // Optional full W3C traceparent header ("00-<32hex>-<16hex>-<2hex>").
  // When empty and `trace_id` is a valid 32-hex id, EffectiveTraceparent()
  // synthesizes a valid W3C traceparent header on outbound calls.
  std::string traceparent;
  // Per-hop request id (X-Request-Id).
  std::string req_id;
  // Conversation turn id (X-Turn-Id).
  std::string turn_id;
  // Chat session id (session_id / X-Zen-Chat-Session-Id).
  std::string session_id;
  // Authenticated user or guest id.
  std::string user_id;
  // Optional tool call id (X-Tool-Call-Id for MCP tools/call).
  std::string tool_call_id;

  bool empty() const {
    return trace_id.empty() && traceparent.empty() && req_id.empty() &&
           turn_id.empty() && session_id.empty() && user_id.empty() &&
           tool_call_id.empty();
  }

  // Returns a copy with any non-empty fields from `override_ctx` taking
  // precedence over `*this`.
  RequestTraceContext MergedWith(const RequestTraceContext& override_ctx) const {
    RequestTraceContext out = *this;
    if (!override_ctx.trace_id.empty()) out.trace_id = override_ctx.trace_id;
    if (!override_ctx.traceparent.empty()) {
      out.traceparent = override_ctx.traceparent;
    }
    if (!override_ctx.req_id.empty()) out.req_id = override_ctx.req_id;
    if (!override_ctx.turn_id.empty()) out.turn_id = override_ctx.turn_id;
    if (!override_ctx.session_id.empty()) {
      out.session_id = override_ctx.session_id;
    }
    if (!override_ctx.user_id.empty()) out.user_id = override_ctx.user_id;
    if (!override_ctx.tool_call_id.empty()) {
      out.tool_call_id = override_ctx.tool_call_id;
    }
    return out;
  }

  static bool IsSafeHeaderValue(std::string_view value) {
    if (value.empty()) return false;
    for (unsigned char c : value) {
      if (c == '\r' || c == '\n' || c == '\0') return false;
    }
    return true;
  }

  static bool IsValidHexId(std::string_view value, std::size_t expected_len) {
    if (value.size() != expected_len) return false;
    bool all_zero = true;
    for (unsigned char c : value) {
      const bool is_hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                          (c >= 'A' && c <= 'F');
      if (!is_hex) return false;
      if (c != '0') all_zero = false;
    }
    return !all_zero;
  }

  static std::string ToLowerAscii(std::string_view value) {
    std::string out(value);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    return out;
  }

  // Extracts the 32-hex lowercase trace_id from a W3C traceparent header
  // ("00-<32hex>-<16hex>-<2hex>"), or returns empty string if invalid.
  static std::string ExtractTraceIdFromTraceparent(std::string_view tp) {
    // Expected length: 2 + 1 + 32 + 1 + 16 + 1 + 2 = 55.
    if (tp.size() != 55) return {};
    if (tp[2] != '-' || tp[35] != '-' || tp[52] != '-') return {};
    const std::string_view version = tp.substr(0, 2);
    const std::string_view tid = tp.substr(3, 32);
    const std::string_view sid = tp.substr(36, 16);
    const std::string_view flags = tp.substr(53, 2);
    auto is_hex_pair = [](std::string_view s) {
      for (unsigned char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
              (c >= 'A' && c <= 'F'))) {
          return false;
        }
      }
      return true;
    };
    if (!is_hex_pair(version) || ToLowerAscii(version) == "ff") return {};
    if (!IsValidHexId(tid, 32)) return {};
    if (!IsValidHexId(sid, 16)) return {};
    if (!is_hex_pair(flags)) return {};
    return ToLowerAscii(tid);
  }

  // Returns true iff `tp` is a syntactically valid W3C traceparent header
  // ("<2hex!=ff>-<32hex!=0>-<16hex!=0>-<2hex>").
  static bool IsValidTraceparent(std::string_view tp) {
    return !ExtractTraceIdFromTraceparent(tp).empty();
  }

  // Returns `trace_id` when set, otherwise parses it from `traceparent`.
  std::string EffectiveTraceId() const {
    if (!trace_id.empty()) return trace_id;
    if (!traceparent.empty()) return ExtractTraceIdFromTraceparent(traceparent);
    return {};
  }

  // Returns `traceparent` (canonicalized to lowercase) when it satisfies the
  // W3C Trace Context format, otherwise synthesizes a valid W3C traceparent
  // from `trace_id` if `trace_id` is a valid 32-hex string.
  std::string EffectiveTraceparent() const {
    if (IsValidTraceparent(traceparent)) return ToLowerAscii(traceparent);
    if (IsValidHexId(trace_id, 32)) {
      thread_local std::mt19937_64 rng([]() {
        std::random_device rd;
        return (static_cast<uint64_t>(rd()) << 32) ^
               static_cast<uint64_t>(rd());
      }());
      uint64_t span_id = rng();
      if (span_id == 0) span_id = 1;
      static constexpr char kHex[] = "0123456789abcdef";
      std::array<char, 16> span_hex{};
      for (int i = 15; i >= 0; --i) {
        span_hex[static_cast<std::size_t>(i)] = kHex[span_id & 0xFU];
        span_id >>= 4;
      }
      std::string out;
      out.reserve(55);
      out.append("00-");
      out.append(ToLowerAscii(trace_id));
      out.push_back('-');
      out.append(span_hex.data(), span_hex.size());
      out.append("-01");
      return out;
    }
    return {};
  }

  // Appends non-empty correlation fields to a JSON log object.
  void AppendToJson(nlohmann::json& out) const {
    if (!out.is_object()) return;
    if (std::string tid = EffectiveTraceId(); !tid.empty()) {
      out["trace_id"] = std::move(tid);
    }
    if (!req_id.empty()) out["req_id"] = req_id;
    if (!turn_id.empty()) out["turn_id"] = turn_id;
    if (!session_id.empty()) out["session_id"] = session_id;
    if (!user_id.empty()) out["user_id"] = user_id;
    if (!tool_call_id.empty()) out["tool_call_id"] = tool_call_id;
  }

  static bool IsValidHeaderName(std::string_view name) {
    if (name.empty()) return false;
    for (unsigned char c : name) {
      if (c <= 0x20 || c >= 0x7f || c == ':') return false;
    }
    return true;
  }

  // Appends a single HTTP header when `name` is a valid header token, `value`
  // is header-safe, and no case-insensitive duplicate already exists.
  static void AppendHeaderIfAbsent(
      std::vector<std::pair<std::string, std::string>>& headers,
      std::string_view name, std::string_view value) {
    if (!IsValidHeaderName(name) || !IsSafeHeaderValue(value)) return;
    const std::string want = ToLowerAscii(name);
    const bool exists = std::any_of(
        headers.begin(), headers.end(),
        [&want](const auto& kv) { return ToLowerAscii(kv.first) == want; });
    if (!exists) {
      headers.emplace_back(std::string(name), std::string(value));
    }
  }

  // Sets a single HTTP header when `name` is a valid header token and `value`
  // is header-safe, overriding any existing case-insensitive match in-place
  // and removing extra case-conflict duplicates, or appending if absent.
  static void UpsertHeader(
      std::vector<std::pair<std::string, std::string>>& headers,
      std::string_view name, std::string_view value) {
    if (!IsValidHeaderName(name) || !IsSafeHeaderValue(value)) return;
    const std::string want = ToLowerAscii(name);
    auto it = std::find_if(
        headers.begin(), headers.end(),
        [&want](const auto& kv) { return ToLowerAscii(kv.first) == want; });
    if (it != headers.end()) {
      it->first = std::string(name);
      it->second = std::string(value);
      headers.erase(
          std::remove_if(std::next(it), headers.end(),
                         [&want](const auto& kv) {
                           return ToLowerAscii(kv.first) == want;
                         }),
          headers.end());
    } else {
      headers.emplace_back(std::string(name), std::string(value));
    }
  }

  // Appends non-empty outbound HTTP trace headers (`X-Request-Id`,
  // `traceparent`, `X-Turn-Id`, and optionally `X-Tool-Call-Id`) without
  // duplicating headers already present (case-insensitive).
  void AppendHttpHeaders(
      std::vector<std::pair<std::string, std::string>>& headers,
      bool include_tool_call_id = false) const {
    AppendHeaderIfAbsent(headers, "X-Request-Id", req_id);
    AppendHeaderIfAbsent(headers, "traceparent", EffectiveTraceparent());
    AppendHeaderIfAbsent(headers, "X-Turn-Id", turn_id);
    if (include_tool_call_id) {
      AppendHeaderIfAbsent(headers, "X-Tool-Call-Id", tool_call_id);
    }
  }
};

}  // namespace agentflow::observability

#endif  // AGENTFLOW_OBSERVABILITY_TRACE_CONTEXT_H_
