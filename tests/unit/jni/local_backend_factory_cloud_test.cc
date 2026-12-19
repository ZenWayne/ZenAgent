// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/jni/local_backend_factory_cloud_test.cc
#include "jni/local_backend_factory.h"

#include <string_view>

#include "absl/status/status.h"
#include <asio/io_context.hpp>
#include <gtest/gtest.h>

namespace {

TEST(LocalBackendFactoryCloudTest, ReportsLiteRtDisabled) {
  EXPECT_FALSE(agentflow::jni::IsLiteRtEnabled());
}

TEST(LocalBackendFactoryCloudTest, ReturnsUnimplementedForLocalModelPath) {
  asio::io_context io;
  auto backend_or =
      agentflow::jni::CreateLocalChatBackend("/models/gemma.litertlm", io);
  ASSERT_FALSE(backend_or.ok());
  EXPECT_EQ(backend_or.status().code(), absl::StatusCode::kUnimplemented);
  EXPECT_NE(backend_or.status().message().find("LiteRT-LM"),
            std::string_view::npos);
  EXPECT_NE(backend_or.status().message().find("/models/gemma.litertlm"),
            std::string_view::npos);
}

TEST(LocalBackendFactoryCloudTest, ReturnsUnimplementedForEmptyModelPath) {
  asio::io_context io;
  auto backend_or = agentflow::jni::CreateLocalChatBackend("", io);
  ASSERT_FALSE(backend_or.ok());
  EXPECT_EQ(backend_or.status().code(), absl::StatusCode::kUnimplemented);
  EXPECT_NE(backend_or.status().message().find("LiteRT-LM"),
            std::string_view::npos);
}

}  // namespace
