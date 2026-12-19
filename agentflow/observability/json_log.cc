// agentflow/observability/json_log.cc
#include "agentflow/observability/json_log.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <mutex>
#include <utility>

#if defined(__has_include)
#if __has_include(<syncstream>)
#include <syncstream>
#endif
#endif

namespace agentflow::observability {
namespace {

struct LogState {
  std::mutex mu;
  std::optional<LogLevel> level_override;
  std::string service_override;
  LogSink sink;
};

LogState& State() {
  static LogState* state = new LogState();
  return *state;
}

bool IsReservedCoreKey(std::string_view key) {
  return key == "ts" || key == "level" || key == "service" || key == "event" ||
         key == "msg";
}

}  // namespace

std::string_view LogLevelToString(LogLevel level) {
  switch (level) {
    case LogLevel::kDebug:
      return "debug";
    case LogLevel::kInfo:
      return "info";
    case LogLevel::kWarn:
      return "warn";
    case LogLevel::kError:
      return "error";
    case LogLevel::kOff:
      return "off";
  }
  return "info";
}

LogLevel ParseLogLevel(std::string_view value, LogLevel fallback) {
  std::string lower;
  lower.reserve(value.size());
  for (unsigned char c : value) {
    if (!std::isspace(c)) {
      lower.push_back(static_cast<char>(std::tolower(c)));
    }
  }
  if (lower == "debug") return LogLevel::kDebug;
  if (lower == "info") return LogLevel::kInfo;
  if (lower == "warn" || lower == "warning") return LogLevel::kWarn;
  if (lower == "error") return LogLevel::kError;
  if (lower == "off" || lower == "none") return LogLevel::kOff;
  return fallback;
}

LogLevel GetLogLevel() {
  auto& st = State();
  {
    std::lock_guard<std::mutex> lk(st.mu);
    if (st.level_override.has_value()) return *st.level_override;
  }
  if (const char* env = std::getenv("ZEN_LOG_LEVEL");
      env != nullptr && *env != '\0') {
    return ParseLogLevel(env, LogLevel::kInfo);
  }
  return LogLevel::kInfo;
}

void SetLogLevel(std::optional<LogLevel> level) {
  auto& st = State();
  std::lock_guard<std::mutex> lk(st.mu);
  st.level_override = level;
}

std::string GetLogServiceName() {
  auto& st = State();
  {
    std::lock_guard<std::mutex> lk(st.mu);
    if (!st.service_override.empty()) return st.service_override;
  }
  if (const char* env = std::getenv("ZEN_LOG_SERVICE");
      env != nullptr && *env != '\0') {
    return std::string(env);
  }
  return "agentflow";
}

void SetLogServiceName(std::string service) {
  auto& st = State();
  std::lock_guard<std::mutex> lk(st.mu);
  st.service_override = std::move(service);
}

std::string FormatUtcTimestampMs(std::chrono::system_clock::time_point tp) {
  const auto ms_since_epoch =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          tp.time_since_epoch());
  auto secs = std::chrono::duration_cast<std::chrono::seconds>(ms_since_epoch);
  long long millis = (ms_since_epoch - secs).count();
  if (millis < 0) {
    secs -= std::chrono::seconds(1);
    millis += 1000;
  }
  const std::time_t tt = static_cast<std::time_t>(secs.count());
  std::tm utc{};
#if defined(_WIN32)
  gmtime_s(&utc, &tt);
#else
  gmtime_r(&tt, &utc);
#endif
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03lldZ",
                utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour,
                utc.tm_min, utc.tm_sec, millis);
  return std::string(buf);
}

std::string TruncateUtf8(std::string_view text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) return std::string(text);
  static constexpr std::string_view kSuffix = "...[truncated]";
  if (max_bytes <= kSuffix.size()) {
    return std::string(kSuffix.substr(0, max_bytes));
  }
  std::size_t cut = max_bytes - kSuffix.size();
  // Step back over UTF-8 continuation bytes (10xxxxxx) so we never split a
  // multi-byte codepoint.
  while (cut > 0 &&
         (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u) {
    --cut;
  }
  std::string out;
  out.reserve(cut + kSuffix.size());
  out.append(text.data(), cut);
  out.append(kSuffix.data(), kSuffix.size());
  return out;
}

std::string FormatJsonLogLine(LogLevel level, std::string_view event,
                              std::string_view msg,
                              const RequestTraceContext& ctx,
                              const nlohmann::json& fields) {
  nlohmann::json doc = nlohmann::json::object();
  doc["ts"] = FormatUtcTimestampMs();
  doc["level"] = LogLevelToString(level);
  doc["service"] = GetLogServiceName();
  doc["event"] = std::string(event);
  doc["msg"] = std::string(msg);

  ctx.AppendToJson(doc);

  if (fields.is_object()) {
    for (const auto& [key, val] : fields.items()) {
      if (IsReservedCoreKey(key)) continue;
      doc[key] = val;
    }
  }

  // Use error_handler_t::replace so invalid UTF-8 bytes in upstream errors or
  // binary payloads can never throw json::type_error during logging.
  return doc.dump(/*indent=*/-1, /*indent_char=*/' ', /*ensure_ascii=*/false,
                  nlohmann::json::error_handler_t::replace);
}

void SetLogSink(LogSink sink) {
  auto& st = State();
  std::lock_guard<std::mutex> lk(st.mu);
  st.sink = std::move(sink);
}

ScopedLogSink::ScopedLogSink(LogSink sink) {
  auto& st = State();
  std::lock_guard<std::mutex> lk(st.mu);
  previous_ = std::move(st.sink);
  st.sink = std::move(sink);
}

ScopedLogSink::~ScopedLogSink() {
  auto& st = State();
  std::lock_guard<std::mutex> lk(st.mu);
  st.sink = std::move(previous_);
}

void LogJson(LogLevel level, std::string_view event, std::string_view msg,
             const RequestTraceContext& ctx, const nlohmann::json& fields) {
  if (level == LogLevel::kOff || level < GetLogLevel()) return;

  const std::string line = FormatJsonLogLine(level, event, msg, ctx, fields);

  LogSink sink_copy;
  {
    auto& st = State();
    std::lock_guard<std::mutex> lk(st.mu);
    sink_copy = st.sink;
  }
  if (sink_copy) {
    sink_copy(line);
    return;
  }

#if defined(__cpp_lib_syncbuf)
  std::osyncstream(std::cerr) << line << '\n';
#else
  static std::mutex cerr_mu;
  std::lock_guard<std::mutex> lk(cerr_mu);
  std::cerr << line << '\n';
#endif
}

}  // namespace agentflow::observability
