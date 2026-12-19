// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// tests/unit/jni/jni_cloud_load_test.cc
#include <dlfcn.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>

#include <gtest/gtest.h>

namespace {

std::string ResolveCloudJniPath() {
  const char* srcdir = std::getenv("TEST_SRCDIR");
  const char* workspace = std::getenv("TEST_WORKSPACE");
  if (srcdir != nullptr && workspace != nullptr) {
    auto p = std::filesystem::path(srcdir) / workspace / "jni" /
             "libagentflow_jni_cloud.so";
    if (std::filesystem::exists(p)) return p.string();
  }
  return "jni/libagentflow_jni_cloud.so";
}

TEST(JniCloudLoadTest, LoadsAndExportsAllEntryPoints) {
  const std::string so_path = ResolveCloudJniPath();
  ASSERT_TRUE(std::filesystem::exists(so_path)) << "missing: " << so_path;

  void* handle = dlopen(so_path.c_str(), RTLD_NOW);
  ASSERT_NE(handle, nullptr) << "dlopen failed: " << dlerror();

  constexpr const char* kRequiredSymbols[] = {
      "JNI_OnLoad",
      "Java_agentflow_jni_NativeBridge_runAgent",
      "Java_agentflow_jni_NativeBridge_runJsonWorkflow",
      "Java_agentflow_jni_NativeBridge_runJsonWorkflowStreaming",
      "Java_agentflow_jni_NativeBridge_runJsonWorkflowConstrained",
      "Java_agentflow_jni_NativeBridge_nativeNewCancel",
      "Java_agentflow_jni_NativeBridge_nativeCancel",
      "Java_agentflow_jni_NativeBridge_nativeFreeCancel",
  };

  for (const char* sym : kRequiredSymbols) {
    dlerror();
    void* ptr = dlsym(handle, sym);
    EXPECT_NE(ptr, nullptr) << "missing symbol: " << sym;
  }

  // Smoke-check cancel lifecycle entry points (do not touch JNIEnv*/jobject).
  using NewCancelFn = int64_t (*)(void*, void*);
  using CancelFn = void (*)(void*, void*, int64_t);
  using FreeCancelFn = void (*)(void*, void*, int64_t);

  auto new_cancel = reinterpret_cast<NewCancelFn>(
      dlsym(handle, "Java_agentflow_jni_NativeBridge_nativeNewCancel"));
  auto cancel = reinterpret_cast<CancelFn>(
      dlsym(handle, "Java_agentflow_jni_NativeBridge_nativeCancel"));
  auto free_cancel = reinterpret_cast<FreeCancelFn>(
      dlsym(handle, "Java_agentflow_jni_NativeBridge_nativeFreeCancel"));
  ASSERT_NE(new_cancel, nullptr);
  ASSERT_NE(cancel, nullptr);
  ASSERT_NE(free_cancel, nullptr);

  const int64_t id = new_cancel(nullptr, nullptr);
  EXPECT_GT(id, 0);
  cancel(nullptr, nullptr, id);
  free_cancel(nullptr, nullptr, id);

  dlclose(handle);
}

}  // namespace
