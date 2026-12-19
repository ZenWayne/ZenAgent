// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/inference/model_name.h
#ifndef AGENTFLOW_INFERENCE_MODEL_NAME_H_
#define AGENTFLOW_INFERENCE_MODEL_NAME_H_

#include <cstddef>
#include <string_view>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

namespace agentflow {

// Validates a bounded printable ASCII identifier without whitespace or control
// characters (used for model names, family identifiers, tool names, and
// synthetic tool call IDs).
inline absl::Status ValidatePrintableToken(std::string_view token,
                                           std::string_view field_name,
                                           size_t max_bytes = 128) {
  if (token.empty() || token.size() > max_bytes) {
    return absl::InvalidArgumentError(absl::StrCat(
        field_name, " must contain 1 to ", max_bytes, " bytes"));
  }
  for (unsigned char c : token) {
    if (c <= 32 || c >= 127) {
      return absl::InvalidArgumentError(absl::StrCat(
          field_name, " must be a printable token without whitespace"));
    }
  }
  return absl::OkStatus();
}

// Provider model identifiers are bounded printable tokens, never credentials.
inline absl::Status ValidateModelName(std::string_view name) {
  return ValidatePrintableToken(name, "model_name", 128);
}

}  // namespace agentflow

#endif  // AGENTFLOW_INFERENCE_MODEL_NAME_H_
