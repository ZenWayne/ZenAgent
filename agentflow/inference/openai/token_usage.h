// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

#ifndef AGENTFLOW_INFERENCE_OPENAI_TOKEN_USAGE_H_
#define AGENTFLOW_INFERENCE_OPENAI_TOKEN_USAGE_H_

#include <limits>
#include <optional>

#include <nlohmann/json.hpp>

#include "agentflow/core/json_text.h"

namespace agentflow::openai {

// Selected by the host's provider configuration, never inferred from a model.
enum class UsageProvider { kOpenAi, kGoogle, kDeepSeek };

struct TokenUsage {
  long long input_tokens = 0;
  long long output_tokens = 0;
  long long cached_input_tokens = 0;

  bool empty() const {
    return input_tokens == 0 && output_tokens == 0 && cached_input_tokens == 0;
  }
};

inline bool ValidTokenCount(const nlohmann::json& count) {
  if (count.is_number_unsigned())
    return count.get<unsigned long long>() <=
        static_cast<unsigned long long>(std::numeric_limits<long long>::max());
  return count.is_number_integer() && count.get<long long>() >= 0;
}

inline std::optional<long long> OutputTokenCount(
    const nlohmann::json& usage, UsageProvider provider) {
  const auto completion_opt = JsonInt64Opt(usage, "completion_tokens");
  if (!completion_opt || *completion_opt < 0) return std::nullopt;

  const long long completion = *completion_opt;
  switch (provider) {
    case UsageProvider::kGoogle: {
      // Vertex's completion count excludes thinking tokens.
      const nlohmann::json* details =
          JsonObjectPtr(usage, "completion_tokens_details");
      if (details == nullptr) return completion;
      const auto thinking_opt = JsonInt64Opt(*details, "reasoning_tokens");
      if (!thinking_opt || *thinking_opt < 0) return completion;
      const long long thinking = *thinking_opt;
      if (thinking > std::numeric_limits<long long>::max() - completion)
        return completion;
      return completion + thinking;
    }
    case UsageProvider::kDeepSeek:
      // DeepSeek's completion count already includes reasoning.
      return completion;
    case UsageProvider::kOpenAi:
      return completion;
  }
  return completion;
}

// Parses prompt cache hit token count from either:
//   - OpenAI / Gemini compatible: usage.prompt_tokens_details.cached_tokens
//   - DeepSeek: usage.prompt_cache_hit_tokens
// When both fields are present, prefers the provider-native field rather than
// double-counting.
inline std::optional<long long> CachedInputTokenCount(
    const nlohmann::json& usage,
    UsageProvider provider = UsageProvider::kOpenAi) {
  if (!usage.is_object()) return std::nullopt;

  auto read_openai_cached = [&]() -> std::optional<long long> {
    const nlohmann::json* details =
        JsonObjectPtr(usage, "prompt_tokens_details");
    if (details == nullptr) return std::nullopt;
    const auto cached = JsonInt64Opt(*details, "cached_tokens");
    if (!cached || *cached < 0) return std::nullopt;
    return static_cast<long long>(*cached);
  };

  auto read_deepseek_cached = [&]() -> std::optional<long long> {
    const auto cached = JsonInt64Opt(usage, "prompt_cache_hit_tokens");
    if (!cached || *cached < 0) return std::nullopt;
    return static_cast<long long>(*cached);
  };

  if (provider == UsageProvider::kDeepSeek) {
    if (auto v = read_deepseek_cached()) return v;
    return read_openai_cached();
  }
  if (auto v = read_openai_cached()) return v;
  return read_deepseek_cached();
}

inline TokenUsage ParseTokenUsage(
    const nlohmann::json& usage,
    UsageProvider provider = UsageProvider::kOpenAi) {
  TokenUsage out;
  if (!usage.is_object()) return out;
  if (const auto prompt = JsonInt64Opt(usage, "prompt_tokens");
      prompt && *prompt >= 0) {
    out.input_tokens = *prompt;
  }
  if (auto output = OutputTokenCount(usage, provider)) {
    out.output_tokens = *output;
  }
  if (auto cached = CachedInputTokenCount(usage, provider)) {
    out.cached_input_tokens = *cached;
  }
  return out;
}

}  // namespace agentflow::openai
#endif  // AGENTFLOW_INFERENCE_OPENAI_TOKEN_USAGE_H_
