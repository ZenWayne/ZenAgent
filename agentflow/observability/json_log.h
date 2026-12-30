// agentflow/observability/json_log.h
#ifndef AGENTFLOW_OBSERVABILITY_JSON_LOG_H_
#define AGENTFLOW_OBSERVABILITY_JSON_LOG_H_

#include <chrono>
#include <cmath>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "agentflow/observability/trace_context.h"

namespace agentflow::observability {

enum class LogLevel {
  kDebug = 0,
  kInfo = 1,
  kWarn = 2,
  kError = 3,
  kOff = 4,
};

// Returns lowercase level name ("debug", "info", "warn", "error", "off").
std::string_view LogLevelToString(LogLevel level);

// Case-insensitive parser for ZEN_LOG_LEVEL values ("debug", "info", "warn",
// "warning", "error", "off", "none"). Returns `fallback` on unknown input.
LogLevel ParseLogLevel(std::string_view value,
                       LogLevel fallback = LogLevel::kInfo);

// Active minimum log level. Reads ZEN_LOG_LEVEL unless overridden via
// SetLogLevel(). Defaults to LogLevel::kInfo.
LogLevel GetLogLevel();

// Programmatically overrides the minimum log level. Pass std::nullopt to
// revert to reading the ZEN_LOG_LEVEL environment variable.
void SetLogLevel(std::optional<LogLevel> level);

// Active service name written to the JSON `service` field. Returns the
// programmatic override if set, otherwise ZEN_LOG_SERVICE, otherwise
// "agentflow".
std::string GetLogServiceName();

// Sets the service name emitted in JSON log envelopes. Pass empty string to
// revert to ZEN_LOG_SERVICE / "agentflow".
void SetLogServiceName(std::string service);

// Formats a UTC ISO-8601 timestamp with millisecond precision, e.g.
// "2026-12-18T00:15:02.341Z".
std::string FormatUtcTimestampMs(
    std::chrono::system_clock::time_point tp = std::chrono::system_clock::now());

// Returns elapsed milliseconds between `start` and `end`, rounded to 0.1ms.
inline double ElapsedMs(
    std::chrono::steady_clock::time_point start,
    std::chrono::steady_clock::time_point end =
        std::chrono::steady_clock::now()) {
  const auto us =
      std::chrono::duration_cast<std::chrono::microseconds>(end - start)
          .count();
  return std::round(static_cast<double>(us) / 100.0) / 10.0;
}

// Truncates `text` to at most `max_bytes` UTF-8 bytes without splitting a
// multi-byte UTF-8 sequence, appending "...[truncated]" when truncated.
std::string TruncateUtf8(std::string_view text, std::size_t max_bytes = 512);

// Builds a single-line UTF-8 JSON log string (no trailing newline, all control
// chars / newlines escaped, invalid UTF-8 replaced safely).
std::string FormatJsonLogLine(
    LogLevel level, std::string_view event, std::string_view msg,
    const RequestTraceContext& ctx = {},
    const nlohmann::json& fields = nlohmann::json::object());

// Optional custom sink receiving each formatted single-line JSON record
// (without trailing '\n'). When unset, records are written atomically to
// std::cerr via std::osyncstream.
using LogSink = std::function<void(std::string_view line)>;

void SetLogSink(LogSink sink);

// RAII guard that installs a custom LogSink and restores the previous sink on
// destruction. Intended primarily for unit tests.
class ScopedLogSink {
 public:
  explicit ScopedLogSink(LogSink sink);
  ~ScopedLogSink();

  ScopedLogSink(const ScopedLogSink&) = delete;
  ScopedLogSink& operator=(const ScopedLogSink&) = delete;

 private:
  LogSink previous_;
};

// Emits a single-line structured JSON log record if `level >= GetLogLevel()`.
void LogJson(LogLevel level, std::string_view event, std::string_view msg,
             const RequestTraceContext& ctx = {},
             const nlohmann::json& fields = nlohmann::json::object());

inline void LogDebug(std::string_view event, std::string_view msg,
                     const RequestTraceContext& ctx = {},
                     const nlohmann::json& fields = nlohmann::json::object()) {
  LogJson(LogLevel::kDebug, event, msg, ctx, fields);
}

inline void LogInfo(std::string_view event, std::string_view msg,
                    const RequestTraceContext& ctx = {},
                    const nlohmann::json& fields = nlohmann::json::object()) {
  LogJson(LogLevel::kInfo, event, msg, ctx, fields);
}

inline void LogWarn(std::string_view event, std::string_view msg,
                    const RequestTraceContext& ctx = {},
                    const nlohmann::json& fields = nlohmann::json::object()) {
  LogJson(LogLevel::kWarn, event, msg, ctx, fields);
}

inline void LogError(std::string_view event, std::string_view msg,
                     const RequestTraceContext& ctx = {},
                     const nlohmann::json& fields = nlohmann::json::object()) {
  LogJson(LogLevel::kError, event, msg, ctx, fields);
}

}  // namespace agentflow::observability

#endif  // AGENTFLOW_OBSERVABILITY_JSON_LOG_H_
