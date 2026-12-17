# ZEN-2：简化版 GMP 调度器与 SessionMailbox 流水线实施计划

- **关联规格**：[2026-12-17-zen-2-runtime-gmp-scheduler-mailbox-design.md](../specs/2026-12-17-zen-2-runtime-gmp-scheduler-mailbox-design.md)
- **工单**：`ZEN-2`
- **分支**：`feat/zen-2-feat-runtime-asio-1-30-gmp-sessi`
- **红线提醒**：全程严禁在宿主机执行 `bazel` / `cmake` / `make` / `g++` / `gradle`；所有编译与单元测试验证必须在 Forgejo CI 容器（`deploy/ci/checks.sh all`）或临时容器复现脚本中完成，最终验收以目标 SHA 的 Forgejo CI artifacts（`ci-source-identity`、`ci-bazel-evidence`、`ci-log`）为准。

---

## 实施任务拆分

### Task 1：拆分轻量 `//agentflow/core:cancel` Bazel 目标
- **修改文件**：`agentflow/core/BUILD.bazel`
- **实现要点**：
  - 将 `cancel.h`、`cancel.cc` 拆为独立 `cc_library(name = "cancel", deps = ["@asio"])`；
  - 原 `//agentflow/core:core` 保留在 `deps` 中引用 `:cancel`（对外头文件与链接行为 100% 兼容）；
  - 使 `//agentflow/runtime` 仅依赖 `//agentflow/core:cancel`、`@asio`、`@abseil-cpp`，不拉入 protobuf/json/persist。

### Task 2：实现简化版 GMP 调度器（`agentflow/runtime/actor_scheduler.{h,cc}`）
- **新增文件**：
  - `agentflow/runtime/actor_scheduler.h`
  - `agentflow/runtime/actor_scheduler.cc`
  - `agentflow/runtime/BUILD.bazel`（定义 `:actor_scheduler`）
- **实现要点**：
  - `ActorSchedulerOptions`、`SchedulerStats`、`ActorStrand` 类型定义；
  - `io_context_` + `executor_work_guard` + `N` 条 IO Worker 线程（M + P）；
  - 独立 `asio::thread_pool`（`BlockingPool`）+ 原子计数实现 `max_pending_blocking_tasks` 准入背压与 `Stats()` 统计；
  - `Start()` / `Drain()` / `Stop()` / `~ActorScheduler()` 严格状态机与幂等停机保证；
  - `MakeStrand()` 与 `SpawnOnStrand(...)`（异常隔离，防止 Worker 线程退出）；
  - `RunBlocking<Fn>(fn, cancel)`（支持返回值与 `void` 特化，基于 `shared_ptr` + `atomic<bool>` 保证取消/完成单次唤醒与零 UAF，完成时 `asio::post` 切回调用方原始 `ActorStrand`）。

### Task 3：实现 `SessionMailbox<T>`、`SessionPipeline` 与 `FanOutGather`（`agentflow/runtime/session_mailbox.{h,cc}`）
- **新增文件**：
  - `agentflow/runtime/session_mailbox.h`
  - `agentflow/runtime/session_mailbox.cc`
  - 更新 `agentflow/runtime/BUILD.bazel`（新增 `:session_mailbox` 与 `:runtime` umbrella 目标）
- **实现要点**：
  - `SessionMailbox<T>` 基于 `asio::experimental::concurrent_channel<void(asio::error_code, T)>`：
    - `TrySend` / `AsyncSend`（含 per-operation `asio::cancellation_signal` + `CancelToken` 精确取消）；
    - `ReceiveBatch(max_batch, cancel)`（先快速非阻塞排空，空则 `co_await async_receive` 唤醒后 `while (try_receive)` 批量排空，受 `max_batch_size` 限制）；
    - `TryReceiveBatch`、`Close`（优雅排空后返回空 vector EOF）、`IsClosed`、`Capacity`、`ApproxSize`；
  - `SessionPipeline<InEvent, OutFrame>`：组合 `ActorStrand` + `inbound` / `outbound` 双向有界通道与半关闭方法；
  - `FanOutGather<T>(tasks, options, parent_cancel)`：同 `ActorStrand` 并发派发、顺序保持、单路错误/异常隔离、`fail_fast`、`max_concurrency`、`timeout`、结构化汇合（返回前等待所有子协程退出）；
  - `GatherTuple(parent_cancel, fns...)`：异构多路只读异步 IO 并发扇出汇合；
  - `session_mailbox.cc`：配置钳位/归一化、Asio `error_code` 到 `absl::Status` 统一映射。

### Task 4：编写全面单元测试与多线程压力/取消边界测试
- **新增文件**：
  - `tests/unit/runtime/BUILD.bazel`
  - `tests/unit/runtime/actor_scheduler_test.cc`
  - `tests/unit/runtime/session_mailbox_test.cc`
  - `tests/unit/runtime/runtime_stress_test.cc`
- **实现要点**：
  - 严格遵守 `layering_check`，显式声明所有直接头文件依赖；
  - `actor_scheduler_test.cc`：生命周期、64 Session / 4 IO 线程零互斥互斥性 + 跨核浮动验证、`RunBlocking` 线程隔离 / Strand 切回 / 背压 / 异常 / 取消；
  - `session_mailbox_test.cc`：多源合流与批量排空、有界背压、Close & Drain、per-op `CancelToken` 精确取消、`SessionPipeline` 双向背压、`FanOutGather` & `GatherTuple` 全特性与边界；
  - `runtime_stress_test.cc`：128 Session 混合压测（批量排空 + 扇出 + 阻塞卸载 + 出站背压 + 随机取消 + 优雅停机），确保确定性、无死锁、无 flakiness。

### Task 5：推送双远端并通过 Forgejo CI 全量验证
- 将提交推送至 `origin` 与 `forgejo`；
- 派发并等待 Forgejo CI（`deploy/ci/checks.sh all`）完成；
- 下载并核验目标 SHA 的 `ci-source-identity`、`ci-bazel-evidence`（BEP + GTest XML）、`ci-log`；
- 复核 Android NDK 跨平台编译兼容性（零 Linux 专有 API、头文件/依赖纯净）。

---

## 风险与应对

| 风险 | 应对策略 |
| --- | --- |
| Asio `concurrent_channel::cancel()` 误取消对端等待者 | 使用 per-operation `asio::cancellation_signal` + `asio::bind_cancellation_slot`，并经 `asio::post` 触发，严格隔离单次操作取消 |
| `RunBlocking` 取消后后台线程仍在执行导致 UAF | 共享状态由 `std::shared_ptr` 持有，原子 `completed` 标志保证回调只触发一次，后台线程结束自动释放 |
| `FanOutGather` 提前返回导致子协程悬空引用 | 强制结构化并发：无论超时、`fail_fast` 还是父取消，均等待所有已启动子协程完成计数归零后再 `co_return` |
| Clang/libc++19（Android NDK）与 GCC 协程/头文件差异 | 严格遵守 `layering_check`，仅使用标准 C++20 协程与 standalone Asio 1.30.2 公开接口，避免编译器扩展与 Linux 私有系统调用 |
