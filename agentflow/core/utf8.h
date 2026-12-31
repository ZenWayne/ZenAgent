// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/core/utf8.h
#ifndef AGENTFLOW_CORE_UTF8_H_
#define AGENTFLOW_CORE_UTF8_H_

#include <cstddef>
#include <string_view>

namespace agentflow {

// Counts UTF-8 code points (non-continuation bytes) so character limits do not
// depend on byte width across scripts.
inline std::size_t CountUtf8CodePoints(std::string_view text) {
  std::size_t count = 0;
  for (const char ch : text) {
    if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) ++count;
  }
  return count;
}

}  // namespace agentflow

#endif  // AGENTFLOW_CORE_UTF8_H_
