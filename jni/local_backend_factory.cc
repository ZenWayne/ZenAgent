// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// jni/local_backend_factory.cc
#include "jni/local_backend_factory.h"

#include <utility>

#include "absl/status/status.h"

#ifndef AGENTFLOW_WITH_LITERT
#define AGENTFLOW_WITH_LITERT 1
#endif

#if AGENTFLOW_WITH_LITERT
#include "agentflow/inference/litert_lm_chat_backend.h"
#include "agentflow/inference/litert_lm_engine.h"
#endif

namespace agentflow::jni {

bool IsLiteRtEnabled() {
#if AGENTFLOW_WITH_LITERT
  return true;
#else
  return false;
#endif
}

absl::StatusOr<std::shared_ptr<agentflow::IChatBackend>>
CreateLocalChatBackend(const std::string& model_path, asio::io_context& io) {
#if AGENTFLOW_WITH_LITERT
  auto engine = agentflow::LiteRtLmEngine::Create(
      agentflow::LiteRtLmEngineOptions{.model_path = model_path});
  if (!engine) {
    return absl::InternalError("LiteRtLmEngine::Create failed");
  }
  return agentflow::LiteRtLmChatBackend::Create(std::move(engine), io);
#else
  (void)io;
  std::string message =
      "On-device LiteRT-LM inference is disabled in this build "
      "(built with --define=with_litert=false / AGENTFLOW_WITH_LITERT=0)";
  if (!model_path.empty()) {
    message += "; cannot load local model path: " + model_path;
  }
  return absl::UnimplementedError(std::move(message));
#endif
}

}  // namespace agentflow::jni
