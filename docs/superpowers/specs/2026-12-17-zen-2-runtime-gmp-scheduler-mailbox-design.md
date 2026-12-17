# ZEN-2：基于内置 Asio 1.30 的简化版 GMP Session 调度器与 SessionMailbox 事件队列流水线 FRD 与技术设计

- **工单**：`ZEN-2`
- **日期**：2026-12-17
- **上游依赖**：`ZEN-1`（推理层原语，已交付）、`ZEN-5`（Forgejo CI 门禁，已交付）
- **下游阻塞**：`ZEN-3`（`PreTurnAccelerator` 与 `EventTriageRule`）、`ZENCHAT-1`（多会话云端/端侧托管）
- **阶段目标**：完成 `02-Plan-Req` 需求规格与架构设计，供 Gate 1 评审后进入 `04-Dev` 实施（纯 C++ 后端运行时基础库，不涉及 UI/前端变更，无需 Gate 2 `03-Plan-Design`）。

---

## 1. 背景与目标

在 `Session 数 >> CPU 核数` 的典型 Agent 服务与端侧多会话场景下（例如云端托管数百至数千并发会话，或端侧同时承载网络流式 IO 与同步 `LiteRT-LM` 推理）：

1. **单线程 `io_context` 吞吐瓶颈**：单核串行事件循环无法利用多核 CPU 处理并发会话的 JSON/事件编解码、状态机流转与多路网络 IO。
2. **静态分片热点倾斜**：若按 `session_id % N` 静态绑定到 `N` 个独立 `io_context`，高活跃会话会集中打满个别核心，而其他核心空闲。
3. **同步阻塞任务拖垮 IO 线程**：端侧 `LiteRT-LM` 同步推理（`SendMessageSync`）或重 CPU 任务若直接在网络 IO 线程执行，会阻塞同线程上所有其他会话的心跳与流式收发。

**核心目标**：
- **零新增外部第三方依赖**：不引入 `libuv`，首版不手搓无锁队列与 futex 唤醒状态机，直接复用 `ZenAgent` 已内置的 **standalone Asio 1.30.2**（`@asio`，`ASIO_STANDALONE`、`ASIO_NO_DEPRECATED`，C++20 协程）。
- 沉淀跨平台（Linux 服务端 / 桌面 / Android NDK arm64-v8a）的 `agentflow::runtime` 基础调度层，提供：
  1. **简化版 GMP 调度器**（`agentflow/runtime/actor_scheduler.{h,cc}`）；
  2. **单 Session 事件队列 IO 流水线与并发扇出辅助器**（`agentflow/runtime/session_mailbox.{h,cc}`）。

---

## 2. 约束、架构边界与非目标

### 2.1 硬约束（严守 `AGENTS.md`）

1. **零新增外部依赖**：`MODULE.bazel` 不新增任何外部依赖，仅使用现有 `@asio`（1.30.2）、`@abseil-cpp`（`absl::Status` / `absl::StatusOr`）与仓库内部 `CancelToken`。
2. **严格遵守分层与依赖最小化**：
   - `agentflow/runtime/` 不依赖 `proto/`、`jni/`、`kotlin/`、`nlohmann_json`、`agentflow/persist`、`IChatBackend` 或 `zen_chat` 业务模块；
   - 为避免引入重依赖及未来循环依赖，将 `agentflow/core/cancel.{h,cc}` 拆分为轻量 Bazel 子目标 `//agentflow/core:cancel`（仅依赖 `@asio`），原有 `//agentflow/core` 通过 `deps` 继续对外暴露 `cancel.h`（100% 向后兼容）。
   - 严格满足 `.bazelrc` 中的 `build --features=layering_check`：所有直接 `#include` 的头文件对应目标必须显式写入 `BUILD.bazel` 的 `deps`。
3. **跨平台兼容性（Linux / 桌面 / Android NDK arm64-v8a）**：
   - 仅使用标准 C++20、standalone Asio 1.30.2 与 Abseil 公开 API；
   - 严禁在公共头或实现中直接调用 Linux 私有系统调用（如 `<sys/epoll.h>`、`eventfd`）；
   - 头文件与实现必须兼容 Clang + libc++19（Android NDK r28b，`-DANDROID`）及 GCC（CI 容器 Ubuntu 24.04）。
4. **构建与验证红线**：
   - 严禁在宿主机执行 `bazel` / `cmake` / `make` / `g++` / `gradle`；
   - 唯一验证入口为 Forgejo CI（`deploy/ci/checks.sh all` → `bazel build //agentflow/...` + `bazel test //tests/unit/...`）及三类 artifacts（`ci-source-identity`、`ci-bazel-evidence`、`ci-log`）。

### 2.2 明确非目标（Non-Goals）

- 不引入 `libuv` 或手写自定义无锁 MPSC 队列 / epoll 封装；
- 不在 `ZEN-2` 中改造现有 `agentflow/core/runner.cc`、`agentflow/nodes/` 或 `agentflow/inference/` 的调用方（保持既有代码零破坏，供 `ZEN-3` 和 `ZENCHAT-1` 渐进接入）；
- 不涉及跨进程/分布式 Actor 通信；
- 不涉及任何 UI、前端页面或 `proto/`、`jni/` 接口变更。

---

## 3. 总体架构

```mermaid
flowchart LR
    subgraph External["外部事件源 (任意线程 / IO / Timer / MCP)"]
        P1["网络帧 / 用户消息"]
        P2["MCP 异步通知"]
        P3["定时器 / 取消信号"]
    end

    subgraph Scheduler["ActorScheduler (简化版 GMP)"]
        subgraph MP["M + P: IO Worker Pool (N 线程)"]
            IO["共享 asio::io_context\n(每线程 Thread-Local Private Queue + 共享 Reactor)"]
        end
        subgraph BP["BlockingPool (独立小线程池)"]
            BK["asio::thread_pool\n(卸载重 CPU / LiteRT-LM 同步推理)"]
        end
    end

    subgraph Session["G: 单 Session Actor (独立 asio::strand)"]
        IN["Inbound SessionMailbox<In>\n(有界 concurrent_channel)"]
        LOOP["Actor 协程循环\nco_await ReceiveBatch()"]
        FAN["FanOutGather\n(同 strand 并发扇出 + 汇合)"]
        OUT["Outbound SessionMailbox<Out>\n(有界流式背压通道)"]
    end

    P1 & P2 & P3 -->|"TrySend / AsyncSend\n(线程安全)"| IN
    IN -->|"唤醒后批量排空"| LOOP
    LOOP -->|"0 mutex 状态变更"| LOOP
    LOOP -->|"并发只读异步 IO"| FAN
    FAN -->|"结果按序回流到同一 strand"| LOOP
    LOOP -->|"RunBlocking(fn)"| BK
    BK -->|"完成后 post 回原 strand"| LOOP
    LOOP -->|"AsyncSend (背压)"| OUT
    OUT -->|"ReceiveBatch 合并写出"| Client["下游客户端 / 传输层"]
    IO -.->|"任意空闲核恢复执行"| Session
```

---

## 4. 模块一：简化版 GMP 调度器（`agentflow/runtime/actor_scheduler.{h,cc}`）

### 4.1 命名空间与核心类型

命名空间：`agentflow::runtime`

```cpp
using ActorStrand = asio::strand<asio::io_context::executor_type>;

struct ActorSchedulerOptions {
  // IO Worker 线程数（M + P）；0 表示自动取 max(1, hardware_concurrency())。
  std::size_t io_threads = 0;
  // BlockingPool 线程数；0 将自动钳位为 1。
  std::size_t blocking_threads = 2;
  // BlockingPool 最大排队+执行中的任务上限；0 表示不限制。
  // 大于 0 时超限直接返回 absl::ResourceExhaustedError，避免突发卸载导致 OOM。
  std::size_t max_pending_blocking_tasks = 0;
};

struct SchedulerStats {
  std::size_t io_threads = 0;
  std::size_t blocking_threads = 0;
  std::size_t pending_blocking_tasks = 0;
  std::size_t active_blocking_tasks = 0;
  std::uint64_t rejected_blocking_tasks = 0;
  bool running = false;
};
```

### 4.2 GMP 语义与保证

| GMP 概念 | `ActorScheduler` 对应实现 | 核心语义保证 |
| --- | --- | --- |
| **M + P** | `N` 条 `std::thread` 共同运行单个 `asio::io_context(concurrency_hint = N)` | 复用 Asio 1.30.2 每线程 Thread-Local `op_queue` + 共享 Reactor（Linux/Android `epoll`），避免全局队列锁争用并自动平衡负载 |
| **Syscall 旁路** | 独立小容量 `asio::thread_pool`（`BlockingPool`） | 卸载同步推理（`LiteRT-LM`）与重 CPU 任务，绝不阻塞 IO Worker 线程；支持准入上限背压 |
| **G（浮动串行 Actor）** | 每会话独立 `ActorStrand`（`asio::strand<io_context::executor_type>`） | 严格保证**同一时刻同一会话最多在 1 条线程运行**（会话内部状态 **0 `std::mutex`**），`co_await` 挂起唤醒后自动在任意空闲核恢复执行，消除静态分片热点倾斜 |

### 4.3 `ActorScheduler` 公开接口契约

1. **构造与生命周期**：
   - `explicit ActorScheduler(ActorSchedulerOptions options = {});`（构造时不自动起线程，便于测试与依赖注入；不可拷贝/不可移动）
   - `~ActorScheduler();`（若仍处于运行态，自动调用 `Stop()` 并 `Join` 所有线程，保证析构零悬空线程与零 `std::terminate`）
   - `absl::Status Start();`（幂等/防重入：已启动时返回 `absl::FailedPreconditionError` 或安全幂等，明确契约为：**首次调用启动 IO 线程与 BlockingPool；重复调用返回 `absl::FailedPreconditionError`；已停止的实例不支持二次重启，返回 `absl::FailedPreconditionError`**）
   - `void Drain();`（优雅停机：释放 `io_context` 的 `executor_work_guard`，拒绝新 `RunBlocking` 投递，等待所有已投递 IO 协程与在途阻塞任务自然完成后 join 全部线程；可安全重复调用）
   - `void Stop();`（立即停机：释放 guard + 调用 `io_context_.stop()` 与 `blocking_pool_.stop()` + join 全部线程；未启动或已停止时为安全 no-op）
   - `bool IsRunning() const noexcept;`
   - `SchedulerStats Stats() const noexcept;`

2. **Executor 与 Strand 工厂**：
   - `asio::io_context& io_context() noexcept;`（与现有 `HttpsClient`、`LiteRtLmConversation`、`steady_timer` 无缝互操作）
   - `asio::io_context::executor_type io_executor() noexcept;`
   - `ActorStrand MakeStrand();`（返回绑定至 `io_context_` 的全新独立 `ActorStrand`）

3. **Actor 协程派发（`SpawnOnStrand`）**：
   - 模板接口：`SpawnOnStrand(ActorStrand strand, CoroFactory&& factory, std::function<void(std::exception_ptr)> on_done = {})`
   - 使用 `asio::co_spawn(strand, ..., completion_token)` 在目标 `strand` 上启动协程；
   - 默认捕获未处理异常并转交 `on_done`（若未提供 `on_done`，记录安全兜底而非触发未捕获异常传播到 `io_context::run()` 导致整个 Worker 线程退出）；
   - 同时提供 `io_context::run()` Worker 循环内的异常隔离策略说明：协程内部业务异常由 `on_done` 承接，不破坏 Worker 线程池存活。

4. **阻塞任务卸载（`RunBlocking`）**：
   - 签名：
     ```cpp
     template <typename Fn>
     auto RunBlocking(Fn&& fn, CancelToken cancel = {})
         -> asio::awaitable<absl::StatusOr<std::invoke_result_t<Fn>>>;
     // 当 std::invoke_result_t<Fn> 为 void 时返回 asio::awaitable<absl::Status>
     ```
   - 执行契约：
     1. 捕获调用方当前协程执行器 `caller_exec = co_await asio::this_coro::executor`（通常是会话的 `ActorStrand`）。
     2. 预检：若 `cancel.IsCancelled()`，立即返回 `absl::CancelledError`；若调度器未运行/正在停机，立即返回 `absl::UnavailableError`；若 `max_pending_blocking_tasks > 0` 且当前 `pending + active >= max_pending_blocking_tasks`，递增 `rejected_blocking_tasks` 并返回 `absl::ResourceExhaustedError`。
     3. 投递至 `blocking_pool_` 执行 `fn()`：
        - 进入任务执行前再次检查 `cancel.IsCancelled()`，若已取消则跳过 `fn()`，直接回调返回 `absl::CancelledError`。
        - 若 `fn()` 抛出 `std::exception`，捕获并转为 `absl::InternalError(e.what())`。
     4. 若 `cancel` 在 `fn()` 执行期间触发：
        - 挂起的调用协程通过注册 `cancel.OnCancel(...)`（经 `asio::post(caller_exec, ...)` 保证线程安全与单次完成）**立即以 `absl::CancelledError` 唤醒**，不阻塞等待慢速阻塞函数；
        - 共享状态由 `std::shared_ptr` + `std::atomic<bool> completed` 持有，确保后台线程结束 `fn()` 后安全释放资源，绝无 UAF（Use-After-Free）或双重恢复（Double Resume）。
     5. 正常完成后，通过 `asio::post(caller_exec, ...)` 将结果切回调用方原始 `ActorStrand` 恢复协程。

---

## 5. 模块二：单 Session 事件队列流水线（`agentflow/runtime/session_mailbox.{h,cc}`）

### 5.1 文件组织

- `agentflow/runtime/session_mailbox.h`：包含 `SessionMailboxOptions`、`SessionMailbox<T>`、`SessionPipeline<InEvent, OutFrame>`、`FanOutOptions`、`FanOutGather` 及异构 `GatherAll` 模板实现。
- `agentflow/runtime/session_mailbox.cc`：包含非模板辅助逻辑（配置归一化/校验、Asio `error_code` 到 `absl::Status` 统一映射、默认策略常量等）。

### 5.2 入站多源合流与批量排空：`SessionMailbox<T>`

基于 `asio::experimental::concurrent_channel<void(asio::error_code, T)>` 封装，支持任意多线程并发投递（网络帧、MCP 通知、定时器、取消事件）与单会话 `ActorStrand` 消费。

```cpp
struct SessionMailboxOptions {
  // 有界缓冲区容量（必须 >= 1，0 将自动钳位为 1）。
  std::size_t capacity = 256;
  // 单次 ReceiveBatch 最大排空条数（必须 >= 1，默认 64），
  // 防止单个高频热点 Session 长时间霸占 IO Worker 线程导致其他 Session 饥饿。
  std::size_t max_batch_size = 64;
};
```

#### 核心接口与语义

1. **构造**：
   - `explicit SessionMailbox(asio::any_io_executor executor, SessionMailboxOptions options = {});`
   - 接受 `ActorStrand` 或 `io_context::executor_type`（隐式转换为 `asio::any_io_executor`）。

2. **生产者接口（多线程安全）**：
   - `absl::Status TrySend(T item);`
     - 非阻塞入队；成功返回 `absl::OkStatus()`；
     - 通道已关闭返回 `absl::FailedPreconditionError("mailbox closed")`；
     - 缓冲区已满返回 `absl::ResourceExhaustedError("mailbox full")`。
   - `asio::awaitable<absl::Status> AsyncSend(T item, CancelToken cancel = {});`
     - 背压感知入队：缓冲区满时协程挂起，直至消费者排空腾出槽位、通道被关闭或 `cancel` 触发；
     - 支持 `CancelToken`：若 `cancel` 触发，仅取消本次挂起等待并返回 `absl::CancelledError`（**严禁破坏或误关闭通道**，不影响其他在途读写）；
     - 通道已关闭返回 `absl::FailedPreconditionError`。

3. **消费者接口（由所属 Session 的 `ActorStrand` 调用）**：
   - `asio::awaitable<absl::StatusOr<std::vector<T>>> ReceiveBatch(std::size_t max_batch = 0, CancelToken cancel = {});`
     - `max_batch == 0` 时使用 `options.max_batch_size`；
     - **语义约定**：
       1. 若 `cancel.IsCancelled()`，立即返回 `absl::CancelledError`。
       2. **快速非阻塞路径**：若缓冲区已有积压元素，直接通过 `while (batch.size() < limit && try_receive(...))` 批量排空并返回非空 `batch`，零挂起开销。
       3. **挂起唤醒 + 批量排空路径**：缓冲区为空时 `co_await async_receive` 等待首条事件（同时绑定 `CancelToken` 取消信号）；收到首条事件后立即执行 `while (batch.size() < limit && try_receive(...))` 一次性排空当前所有积压事件。
       4. **优雅关闭（Close & Drain）语义**：通道被 `Close()` 后，已缓冲的剩余事件仍会被 `ReceiveBatch()` 完整排空返回；仅当缓冲区完全排空且通道已关闭时，返回**空 `std::vector<T>`（`ok() && empty()`）**作为 EOF 信号。
       5. **取消边界**：`cancel` 触发时，通过每操作独立的 `asio::cancellation_slot`（`asio::bind_cancellation_slot` + `asio::cancellation_signal`）精确取消当前 `async_receive`，返回 `absl::CancelledError`；不丢失已入队数据，且后续在未取消的 token 下可继续正常消费。
   - `std::vector<T> TryReceiveBatch(std::size_t max_batch = 0);`（同步非阻塞批量排空，最多返回 `limit` 条）

4. **关闭与状态查询**：
   - `void Close();`（幂等优雅关闭：保留缓冲数据待排空，后续发送失败，等待中的 `AsyncSend` 立即以错误唤醒，空队列等待中的 `ReceiveBatch` 以 EOF 唤醒）
   - `bool IsClosed() const noexcept;`
   - `std::size_t Capacity() const noexcept;`
   - `std::size_t ApproxSize() const noexcept;`（通过原子计数器维护近似深度，用于监控/背压观测）

> **关键实现约束（Asio 1.30.2 取消隔离）**：
> `concurrent_channel::cancel()` 会取消通道上**所有**等待者。为避免取消一次 `AsyncSend` 误伤正在等待的 `ReceiveBatch`（或反之），`AsyncSend` 与 `ReceiveBatch` 必须使用 Asio 1.30.2 原生 per-operation `asio::cancellation_signal` + `asio::bind_cancellation_slot(signal->slot(), asio::as_tuple(asio::use_awaitable))`，并由 `CancelToken::OnCancel` 通过 `asio::post(exec, ...)` 触发 `signal->emit(asio::cancellation_type::terminal)`，确保单次操作取消精确、线程安全且无竞态。

### 5.3 出站有界流式缓冲通道：`SessionPipeline<InEvent, OutFrame>`

基于 `SessionMailbox` 组合双向有界通道，解耦上游网络接收、中间 Session Actor 串行处理与下游客户端批量写出背压：

```cpp
struct SessionPipelineOptions {
  SessionMailboxOptions inbound;
  SessionMailboxOptions outbound;
};

template <typename InEvent, typename OutFrame>
class SessionPipeline {
 public:
  explicit SessionPipeline(ActorStrand strand, SessionPipelineOptions options = {});

  ActorStrand strand() const noexcept;
  SessionMailbox<InEvent>& inbound() noexcept;
  SessionMailbox<OutFrame>& outbound() noexcept;

  // 半关闭语义：先关闭 inbound 让 Actor 处理完在途事件并写完 outbound，再由 Actor 关闭 outbound。
  void CloseInbound();
  void CloseOutbound();
  void CloseAll();
};
```

- **背压传导链路**：下游客户端消费变慢 → `outbound` 满 → Actor 的 `co_await outbound.AsyncSend(frame, cancel)` 挂起 → Actor 暂停从 `inbound` 拉取 → `inbound` 达到上限后反压上游生产者（`AsyncSend` 挂起或 `TrySend` 返回 `ResourceExhausted`），全链路内存严格有界。
- **下游批量合并写出**：下游传输层协程通过 `co_await outbound.ReceiveBatch(max_flush_batch, cancel)` 一次取出积压帧并合并写入 socket/SSE/WebSocket，降低系统调用频次。

### 5.4 并发扇出辅助器（Fan-out / Gather）

专为同一 `ActorStrand` 内并发派发多路只读异步 IO（例如 `ZEN-3` 的附件解析 + `IDecisionBackend::Evaluate` 并行、多路只读 `ToolWarmupRule` 并发预执行）设计。

```cpp
struct FanOutOptions {
  // 最大并发度；0 表示不限制（同时派发全部任务）。
  std::size_t max_concurrency = 0;
  // 整体超时预算；0 表示无超时。超时后向未完成子任务发出取消信号，
  // 未完成槽位返回 absl::DeadlineExceededError（已完成槽位保留原结果）。
  std::chrono::milliseconds timeout{0};
  // false（默认，匹配 Fail-Open 语义）：单路失败不影响其余任务；
  // true：任一任务返回非 OK 状态时立即取消剩余未完成子任务。
  bool fail_fast = false;
};
```

#### 核心接口

1. **同构动态扇出（`FanOutGather`）**：
   ```cpp
   template <typename T>
   using FanOutTask = std::function<asio::awaitable<absl::StatusOr<T>>(CancelToken)>;

   template <typename T>
   asio::awaitable<std::vector<absl::StatusOr<T>>> FanOutGather(
       std::vector<FanOutTask<T>> tasks,
       FanOutOptions options = {},
       CancelToken parent_cancel = {});
   ```
   - **同 Strand 执行保证**：所有子协程均 `asio::co_spawn` 在调用方当前执行器（`co_await asio::this_coro::executor`，即会话 `ActorStrand`）上。子任务内部的异步 IO / `RunBlocking` 并发重叠执行，而协程恢复与 `results[i]` 写入始终在同一 `ActorStrand` 上串行完成（0 `std::mutex`）。
   - **顺序保持**：返回向量长度恒等于 `tasks.size()`，`results[i]` 严格对应 `tasks[i]`。
   - **异常与错误隔离**：子协程抛出的 `std::exception` 统一捕获并转为 `absl::InternalError`；`fail_fast=false` 时单路失败不影响其他路。
   - **级联取消与超时**：内部创建子 `CancelSource`，链接 `parent_cancel`、`options.timeout` 定时器与 `fail_fast` 触发器；任一触发即通知所有子任务。
   - **生命周期安全（Structured Concurrency）**：`FanOutGather` 在所有已启动的子协程均完成后才 `co_return`（通过共享完成计数与单次唤醒 channel 汇合），彻底杜绝子协程悬空引用父栈帧。

2. **异构元组扇出（`GatherTuple`）**：
   ```cpp
   template <typename... TaskFns>
   auto GatherTuple(CancelToken parent_cancel, TaskFns&&... fns)
       -> asio::awaitable<std::tuple<...>>;
   ```
   - 支持不同返回类型的 2..N 路只读异步任务在同一 `ActorStrand` 上并发执行并按参数顺序返回 `std::tuple`（便于 `ZEN-3` 同时并发执行 `ParseAttachments` 与 `DecisionBackend::Evaluate`）。

---

## 6. Bazel 目标与目录规划

```text
agentflow/
├── core/
│   └── BUILD.bazel                  # 拆分轻量 //agentflow/core:cancel 子目标，//agentflow/core 继续依赖并对外兼容
└── runtime/
    ├── BUILD.bazel                  # :actor_scheduler, :session_mailbox, :runtime (umbrella)
    ├── actor_scheduler.h
    ├── actor_scheduler.cc
    ├── session_mailbox.h
    └── session_mailbox.cc

tests/unit/runtime/
├── BUILD.bazel                      # actor_scheduler_test, session_mailbox_test, runtime_stress_test
├── actor_scheduler_test.cc
├── session_mailbox_test.cc
└── runtime_stress_test.cc
```

- `//agentflow/runtime:actor_scheduler` 依赖：`//agentflow/core:cancel`、`@abseil-cpp//absl/status`、`@abseil-cpp//absl/status:statusor`、`@asio`。
- `//agentflow/runtime:session_mailbox` 依赖：`:actor_scheduler`、`//agentflow/core:cancel`、`@abseil-cpp//absl/status`、`@abseil-cpp//absl/status:statusor`、`@asio`。
- `//agentflow/runtime:runtime`（umbrella）聚合导出 `:actor_scheduler` 与 `:session_mailbox`。

---

## 7. 验证范围与验收标准

### 7.1 Forgejo CI 必选门禁（目标 SHA 唯一准绳）

- 触发 `.forgejo/workflows/ci.yml`（`deploy/ci/checks.sh all`）：
  - `bazel build //agentflow/...` 全绿（覆盖 `//agentflow/runtime/...` 与 `//agentflow/core:cancel`）；
  - `bazel test //tests/unit/...` 全绿（覆盖新增 `//tests/unit/runtime/...` 全部单测与压力测试）；
- 核验三类 artifacts 匹配目标 SHA：`ci-source-identity`、`ci-bazel-evidence`（BEP + GTest XML）、`ci-log`。

### 7.2 单元测试与压力/边界覆盖矩阵

| 测试套件 | 核心验证点 |
| --- | --- |
| `actor_scheduler_test` | 1. 生命周期：`Start`/`Drain`/`Stop`/析构自动停机/重复 `Start` 拒绝/重复 `Stop` 幂等；<br>2. Strand 互斥与浮动：64 个 Session 在 4 条 IO 线程上并发高频执行，验证单 Session 并发度恒 `<= 1`（0 mutex 无数据竞争）且跨多条 Worker 线程浮动执行；<br>3. `RunBlocking`：验证阻塞函数运行在 `BlockingPool` 线程而非 IO 线程、不阻塞并行 IO 定时器、结果切回原 `ActorStrand`、`void`/返回值/异常传播、`max_pending_blocking_tasks` 背压拒绝、预取消与在途取消无 UAF。 |
| `session_mailbox_test` | 1. 多生产者并发 `TrySend`/`AsyncSend` 合流与 `ReceiveBatch` 批量排空（验证 `max_batch_size` 公平分批与 FIFO 保序）；<br>2. 有界容量背压：满队列时 `TrySend` 返回 `ResourceExhausted`，`AsyncSend` 挂起并在消费后唤醒；<br>3. Close & Drain：关闭后已缓冲事件全部无损排空，排空后返回空 vector（EOF），关闭后发送返回 `FailedPrecondition`；<br>4. 精确取消边界：`CancelToken` 取消挂起中的 `ReceiveBatch` 或 `AsyncSend` 不破坏通道也不误伤对端等待者；<br>5. `SessionPipeline` 上下游双向流式背压与半关闭；<br>6. `FanOutGather` & `GatherTuple`：并发耗时验证、顺序保持、单路错误/异常隔离（`fail_fast=false`）、`fail_fast=true` 级联取消、`max_concurrency` 并发上限、`timeout` 超时截断、父 `CancelToken` 传播、返回前全部子协程汇合无悬空引用。 |
| `runtime_stress_test` | 多线程综合压测：128 Session × 4 IO 线程 × 2 Blocking 线程，混合入站批量排空 + 并发扇出 + 阻塞卸载 + 出站流式背压 + 随机中途中止取消 + `Drain` 优雅停机；在 CI `--local_test_jobs=1` 下稳定、确定性通过（单次运行 < 5s，无 flakiness）。 |

### 7.3 跨平台与静态/带外校验

- **Android NDK 配置兼容性**：确保 `agentflow/runtime/` 无 Linux 专有头文件/系统调用、`--features=layering_check` 全通过、`BUILD.bazel` 与 `.bazelrc` 的 `--config=android_arm64` 兼容（按 `AGENTS.md`，Android arm64 不塞入普通 Forgejo CI，按需在带 NDK 环境执行带外校验）。
- **零回归**：不修改既有 `agentflow/core/runner`、`agentflow/inference`、`agentflow/nodes` 语义，现有全部 `//tests/unit/...` 目标零回归。
