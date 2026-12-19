// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// jni/local_backend_factory.h
//
// Factory seam isolating on-device LiteRT-LM engine creation from JNI glue.
// When built with AGENTFLOW_WITH_LITERT=0 (--define=with_litert=false or
// //jni:libagentflow_jni_cloud.so), LiteRT-LM headers and static archives are
// omitted and local-model requests return absl::UnimplementedError.
#ifndef AGENTFLOW_JNI_LOCAL_BACKEND_FACTORY_H_
#define AGENTFLOW_JNI_LOCAL_BACKEND_FACTORY_H_

#include <memory>
#include <string>

#include "absl/status/statusor.h"
#include <asio/io_context.hpp>

#include "agentflow/inference/chat_backend.h"

namespace agentflow::jni {

// Returns true if this binary includes the on-device LiteRT-LM runtime.
bool IsLiteRtEnabled();

// Creates a local LiteRT-LM chat backend for `model_path`.
// When built without LiteRT-LM, returns absl::UnimplementedError with a
// diagnostic message instead of crashing or linking LiteRT-LM symbols.
absl::StatusOr<std::shared_ptr<agentflow::IChatBackend>>
CreateLocalChatBackend(const std::string& model_path, asio::io_context& io);

}  // namespace agentflow::jni

#endif  // AGENTFLOW_JNI_LOCAL_BACKEND_FACTORY_H_
