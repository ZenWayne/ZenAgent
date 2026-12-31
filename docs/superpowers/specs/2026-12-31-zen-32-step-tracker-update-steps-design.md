# ZEN-32：通用 Agent 步骤进度追踪内核 StepTracker、`update_steps` 原生工具与防遗忘/软续跑守卫原语 FRD 与实施计划

- **工单**：`ZEN-32`
- **日期**：2026-12-31
- **仓库**：`zen`（C++20 / Bazel）
- **需求类型**：框架层通用工作流状态机、内置工具工厂与 `AgentNode` 可选集成（`agentflow/workflow`、`agentflow/nodes`、`agentflow/core`）
- **`needs_design` 判定**：`false` — 纯 C++ 框架层状态机、内置工具适配器、`AgentNode` 循环钩子与 GTest 单元测试，不涉及任何前端页面、UI 组件交互、视觉布局或原型设计；Gate 1 审批通过后直接进入 `04-Dev` 实施。

---

## 1. 背景与问题

当前 `@agentflow`（`zen`）已具备跨子代理 DAG 编排器（`agentflow::workflow::TaskGraph`，见 `agentflow/workflow/task_graph.{h,cc}`），但缺少面向单 Agent 自身多步执行循环的**通用步骤进度追踪内核（Todo / Steps Working Memory）**。

如果仅依赖外部业务 MCP 提供无状态清单工具，存在三类根本问题：
1. **跨进程 RPC 额外开销**：每次步骤更新都必须走外部 MCP 工具往返，破坏 Zero-RTT 并发更新体验。
2. **上下文压缩 / 跨轮恢复后的步骤遗忘**：在长链路 Tool Loop、上下文压缩（Context Compaction / Observation Masking）或跨 Turn 恢复后，模型容易丢失剩余未完成步骤。
3. **提前停机（Premature Stop）与死循环风险**：模型在仍有未完成步骤时可能提前输出文本停止；而若无条件强制续跑又会在模型无进展时陷入空转。

本单在 `agentflow/workflow/` 下沉一套**领域无关、KV-Cache 友好的原生步骤进度内核 `StepTracker` 与内置工具 `update_steps`**，并向 `AgentNode` 提供可选开箱即用集成，供云端 `zen_chat_service`、端侧 `zen_mobile`（JNI/Kotlin）与独立 CLI Agent 统一复用。

---

## 2. 目标、非目标与约束

### 2.1 目标（本单交付范围）

1. **提取共享 UTF-8 码点计数原语**（`agentflow/core/utf8.h` + `agentflow/core/BUILD.bazel`）：
   - 遵循 `docs/dev-rules/cpp-modularity.md` 第 2 节「二次出现即上提（Rule of Two）」，将 `agentflow/workflow/task_graph.cc` 匿名命名空间中的 `CountUtf8CodePoints(std::string_view)` 上提至零依赖头 `agentflow/core/utf8.h`（target `//agentflow/core:utf8`），供 `task_graph.cc` 与 `step_tracker.cc` 共同复用。
2. **独立步骤进度内核与工具工厂**（`agentflow/workflow/step_tracker.{h,cc}` + `agentflow/workflow/BUILD.bazel`）：
   - 定义 `StepStatus`、`StepItem`、`StepSummary`、`StepTrackerConfig`、`StopGuardContext`、`StopGuardDecision`、`StepTracker` 与 `MakeUpdateStepsTool`。
   - 实现全量快照覆盖、空数组清空、同义状态别名归一化、Stringified JSON 数组容错、All-or-Nothing 原子校验与紧凑回显。
   - 实现 KV-Cache 安全的 `<system-reminder>` 状态机（`OnCompactionBoundary`、`OnTurnResumeBoundary`、`OnToolRoundCompleted`、`TakePendingReminder`），绝不修改冻结的 `system_prompt` 前缀。
   - 实现提前停机软守卫与无进展熔断（`EvaluateStopGuard`），支持合法挂起/终止豁免、续跑上限与指纹无变化即刻熔断。
   - 实现无损 Checkpoint 持久化往返（`ExportStateJson` / `ImportStateJson`）。
   - 提供 `MakeUpdateStepsTool`，在 Schema 描述中内嵌 **Zero-RTT 并发调用铁律**。
3. **`AgentNode` 可选集成**（`agentflow/nodes/agent_node.{h,cc}` + `agentflow/nodes/BUILD.bazel`）：
   - `AgentNodeConfig` 新增 `std::optional<workflow::StepTrackerConfig> step_tracker;`（默认关闭，对既有调用方零行为变更）。
   - 启用时按次运行（per-`Run`）创建独立 `StepTracker` 与 `update_steps` 工具（不篡改 `cfg_.extra_tools`），自动暴露工具 Schema 并在 `AgentNode::Run` 循环内接线 Stale Nudge 尾部提醒与提前停机软续跑。
   - 同步拆分 `agent_node.cc` 内的工具调用解析、工具结果拼装与续跑消息构造辅助函数，保证所有新增/修改函数体量满足 `<= 120` 行红线。
4. **完备 GTest 单元测试**（对齐本仓 `//tests/unit/...` CI 测试布局）：
   - 新增 `tests/unit/workflow/step_tracker_test.cc`（注册至 `tests/unit/workflow/BUILD.bazel`）。
   - 新增 `tests/unit/nodes/agent_node_step_tracker_test.cc`（注册至 `tests/unit/nodes/BUILD.bazel`，避免向已 523 行的 `agent_node_test.cc` 原地堆叠）。
   - > 注：工单描述中提及 `tests/workflow/step_tracker_test.cc`，本仓实际单元测目录与 Forgejo CI 检查范围（`bazel test //tests/unit/...`）均位于 `tests/unit/` 下，因此统一落盘至 `tests/unit/workflow/step_tracker_test.cc` 与 `tests/unit/nodes/agent_node_step_tracker_test.cc`。

### 2.2 非目标（Non-Goals）

- 不修改云端下游业务服务（`zen_chat_service`）、端侧 JNI/Kotlin 桥接或前端 UI（均由下游消费单独立接入 `StepTracker` 与 `update_steps`）。
- 不修改 `IConversation`、`IChatBackend`、`ContextCompactor` 或 `TaskGraph` 的既有公共 API（仅将 `task_graph.cc` 内部 `CountUtf8CodePoints` 替换为复用 `//agentflow/core:utf8`）。
- 不引入任何新的第三方依赖（`MODULE.bazel` 零变更）。
- 不在 `agentflow/` 框架层硬编码任何下游产品/业务字段名或工具名。

### 2.3 硬约束与工程规范

- **宿主编译隔离红线**（`docs/dev-rules/build.md`）：严禁在宿主机执行 `bazel` / `cmake` / `make` / `g++` / `clang`；唯一验证入口为受限容器复现脚本（`bash deploy/ci/reproduce.sh all`）与 Forgejo CI（`deploy/ci/checks.sh`）。
- **C++ 模块粒度与整洁红线**（`docs/dev-rules/cpp-modularity.md`）：
  - `step_tracker.h` `<= 250` 行、`step_tracker.cc` `<= 500` 行，单函数 `<= 120` 行。
  - `agent_node.cc` 改动后保持 `< 500` 行且单函数 `<= 120` 行。
  - 统一复用 `agentflow/core/json_text.h` 单次查找原语（`JsonField`、`JsonArrayPtr`、`JsonStringOpt`、`JsonStringView`、`JsonBoolOpt`、`JsonInt64Opt`、`DumpJsonLenient`）与 Abseil 字符串原语（`absl::StripAsciiWhitespace`、`absl::EqualsIgnoreCase`、`absl::StrCat`、`absl::StrAppend`），严禁手写 ASCII 空白/大小写轮子或 `contains` + `operator[]` 双重查找。
  - 全模块零业务词硬编码。
- **Bazel `layering_check` 与无环依赖**：
  - `//agentflow/workflow:step_tracker` 仅依赖 `//agentflow/core:json_text`、`//agentflow/core:utf8`、`//agentflow/tools`、`@abseil-cpp//absl/status`、`@abseil-cpp//absl/strings`、`@asio`、`@nlohmann_json//:json`。
  - `//agentflow/nodes:nodes` 依赖 `//agentflow/workflow:step_tracker`，而 `//agentflow/workflow:workflow_runner` 依赖 `//agentflow/nodes:nodes`，在 Bazel target 粒度上完全无环。

---

## 3. 详细技术设计

### 3.1 共享 UTF-8 码点计数头：`agentflow/core/utf8.h`

```cpp
namespace agentflow {

// Counts UTF-8 code points (non-continuation bytes).
// Matches TaskGraph and StepTracker character-limit semantics across scripts.
inline std::size_t CountUtf8CodePoints(std::string_view text) {
  std::size_t count = 0;
  for (const char ch : text) {
    if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) ++count;
  }
  return count;
}

}  // namespace agentflow
```

在 `agentflow/core/BUILD.bazel` 新增零依赖 `cc_library(name = "utf8", hdrs = ["utf8.h"])`；`agentflow/workflow/task_graph.cc` 改为 `#include "agentflow/core/utf8.h"` 并调用 `::agentflow::CountUtf8CodePoints`。

---

### 3.2 核心状态机与契约：`agentflow/workflow/step_tracker.h`

命名空间：`agentflow::workflow`

```cpp
inline constexpr std::string_view kUpdateStepsToolName = "update_steps";

enum class StepStatus {
  kPending,
  kInProgress,
  kDone,
  kSkipped,
  kFailed,
};

std::string_view StepStatusToString(StepStatus status);
std::optional<StepStatus> ParseStepStatus(std::string_view raw);

struct StepItem {
  std::string title;
  StepStatus status = StepStatus::kPending;
  bool operator==(const StepItem&) const = default;
};

struct StepSummary {
  std::size_t total = 0;
  std::size_t done = 0;
  std::size_t in_progress = 0;
  std::size_t failed = 0;
  std::size_t skipped = 0;
  std::size_t pending = 0;
};

struct StepTrackerConfig {
  bool enabled = false;
  int min_steps = 3;
  int max_steps = 12;
  std::size_t max_title_chars = 80;
  int max_in_progress = 0;                   // 0 = 不限制并行 in_progress 数量
  int stale_nudge_rounds = 8;                // <= 0 关闭 Stale Nudge
  int max_premature_stop_continuations = 1;  // <= 0 关闭提前停机软续跑
};

struct StopGuardContext {
  bool has_pending_approval = false;
  bool has_async_dispatch = false;
  bool yielded_to_user = false;
  bool cancelled = false;
  bool hit_limit = false;
};

struct StopGuardDecision {
  bool allow_stop = true;
  std::string continuation_prompt;  // allow_stop == false 时非空
  bool circuit_broken = false;      // 因达到上限或无进展指纹熔断放行时为 true
};
```

`StepTracker` 公共接口（内部使用 `mutable std::mutex mu_` 保障并发工具调用与外部观测读取的线程安全）：

```cpp
class StepTracker {
 public:
  explicit StepTracker(StepTrackerConfig config = {});

  const StepTrackerConfig& config() const { return config_; }

  // 全量快照覆盖（支持 steps: [] 清空、stringified JSON 数组容错、原子校验）
  std::string ApplyUpdate(std::string_view args_json);

  // 只读快照与聚合统计
  std::vector<StepItem> Steps() const;
  StepSummary Summary() const;
  bool HasIncompleteSteps() const;  // 存在 kPending 或 kInProgress

  // KV-Cache 安全的 <system-reminder> 状态机
  void OnCompactionBoundary();
  void OnTurnResumeBoundary();
  void OnToolRoundCompleted(bool updated_steps_this_round);
  std::optional<std::string> TakePendingReminder();

  // 提前停机软守卫与无进展熔断
  StopGuardDecision EvaluateStopGuard(const StopGuardContext& ctx);

  // 会话 Checkpoint 持久化序列化（version = 1）
  std::string ExportStateJson() const;
  absl::Status ImportStateJson(std::string_view state_json);
};

std::shared_ptr<::agentflow::Tool> MakeUpdateStepsTool(
    std::shared_ptr<StepTracker> tracker);
```

---

### 3.3 关键行为与边界规则

#### 3.3.1 状态归一化（`ParseStepStatus`）
- 先以 `absl::StripAsciiWhitespace` 去除首尾空白，再使用 `absl::EqualsIgnoreCase` 匹配：
  - `"pending"` → `kPending`
  - `"in_progress"` → `kInProgress`
  - `"done"`、`"completed"` → `kDone`
  - `"skipped"`、`"cancelled"`、`"canceled"` → `kSkipped`
  - `"failed"` → `kFailed`
- 其他值返回 `std::nullopt`。

#### 3.3.2 全量覆盖、Stringified JSON Coercion 与原子校验（`ApplyUpdate`）
1. 解析 `args_json`（关闭异常 `nlohmann::json::parse(..., nullptr, false)`）：非合法 JSON 对象返回 `{"ok":false,"error":"invalid_json","message":...}`。
2. 通过 `JsonField(args, "steps")` 单次查找 `"steps"`：
   - 缺失 → `error: "missing_steps"`。
   - 若为 JSON 数组 → 直接使用。
   - 若为 JSON 字符串 → 二次解析（`nlohmann::json::parse(raw_str, nullptr, false)`），若解析结果非 discarded 且 `is_array()`，采纳该数组（Stringified JSON Coercion）；否则返回 `error: "invalid_steps_type"`。
   - 其他类型 → `error: "invalid_steps_type"`。
3. 若数组为空（`[]`）：
   - 原子清空 `steps_`，重置 `rounds_since_update_ = 0`、`boundary_dirty_ = false`、`premature_stop_continuations_ = 0`、`last_stop_guard_fingerprint_.clear()`。
   - 返回 `{"ok":true,"steps":[],"summary":{"total":0,"done":0,"in_progress":0,"failed":0,"skipped":0,"pending":0}}`。
4. 若数组非空，在临时 `std::vector<StepItem> candidate` 上执行全部校验（All-or-Nothing）：
   - 步数范围：`min_steps <= count <= max_steps`（若 `min_steps > 0` 校验下界，若 `max_steps > 0` 校验上界）→ 失败返回 `error: "invalid_step_count"`。
   - 逐项校验：
     - 项必须为 JSON object → 否则 `error: "invalid_step_item"`。
     - `title` 必须为字符串，`absl::StripAsciiWhitespace` 裁剪后非空，且 `CountUtf8CodePoints(trimmed) <= config_.max_title_chars` → 否则 `error: "invalid_title"`。
     - `status` 必须为字符串且 `ParseStepStatus` 成功 → 否则 `error: "invalid_status"`。
   - 并行上限：若 `config_.max_in_progress > 0` 且 `in_progress_count > config_.max_in_progress` → 返回 `error: "too_many_in_progress"`。
5. 全部通过后一次性提交：
   - `steps_ = std::move(candidate)`；
   - `rounds_since_update_ = 0`；
   - `boundary_dirty_ = false`；
   - 若 `!HasIncompleteStepsLocked()`，同步重置 `premature_stop_continuations_ = 0` 与 `last_stop_guard_fingerprint_.clear()`；
   - 返回紧凑回显 JSON（使用 `DumpJsonLenient`）：
     ```json
     {
       "ok": true,
       "steps": [{"title": "...", "status": "in_progress"}],
       "summary": {"total": 3, "done": 0, "in_progress": 1, "failed": 0, "skipped": 0, "pending": 2}
     }
     ```
   - 任一校验失败时**不修改任何内部成员**（含 `steps_`、`rounds_since_update_`、`boundary_dirty_`）。

#### 3.3.3 KV-Cache 安全 `<system-reminder>` 状态机
- **绝不修改 `system_prompt` 前缀**，所有提醒仅作为尾部追加文本输出。
- `OnCompactionBoundary()`：若 `HasIncompleteStepsLocked()`，置 `boundary_dirty_ = true`。
- `OnTurnResumeBoundary()`：重置新 Turn 的 `premature_stop_continuations_ = 0` 与 `last_stop_guard_fingerprint_.clear()`；若 `HasIncompleteStepsLocked()`，置 `boundary_dirty_ = true`。
- `OnToolRoundCompleted(bool updated_steps_this_round)`：
  - 若 `updated_steps_this_round` 为 `true`，重置 `rounds_since_update_ = 0`；
  - 否则若 `HasIncompleteStepsLocked()`，递增 `rounds_since_update_`。
- `TakePendingReminder()`：
  - 若 `!HasIncompleteStepsLocked()`：清理 `boundary_dirty_ = false`、`rounds_since_update_ = 0` 并返回 `std::nullopt`。
  - 当 `boundary_dirty_` 为 `true` **或** `(config_.stale_nudge_rounds > 0 && rounds_since_update_ >= config_.stale_nudge_rounds)` 时：
    - 重置 `boundary_dirty_ = false` 与 `rounds_since_update_ = 0`（精确去重，避免连续轮重复注入）；
    - 返回紧凑 `<system-reminder>...</system-reminder>`，包含进度计数（如 `completed/total`）与各步 `[status] title`，提示在推进或调整计划时与下一实际业务工具并行调用 `update_steps`。
  - 否则返回 `std::nullopt`。

#### 3.3.4 提前停机软守卫与无进展熔断（`EvaluateStopGuard`）
- 状态指纹 `ComputeFingerprintLocked()`：按顺序将每步的规范化状态与标题确定性拼接（含长度或分隔符避免歧义），与 `steps_` 状态一一对应。
- 裁决顺序：
  1. 若 `!HasIncompleteStepsLocked()` → `{allow_stop = true, circuit_broken = false}`。
  2. 若 `ctx.has_pending_approval || ctx.has_async_dispatch || ctx.yielded_to_user || ctx.cancelled || ctx.hit_limit` → `{allow_stop = true, circuit_broken = false}`（合法挂起/终止无条件豁免）。
  3. 若 `config_.max_premature_stop_continuations <= 0` → `{allow_stop = true, circuit_broken = false}`。
  4. 计算 `fp = ComputeFingerprintLocked()`：
     - 若 `premature_stop_continuations_ >= config_.max_premature_stop_continuations` **或** `(!last_stop_guard_fingerprint_.empty() && fp == last_stop_guard_fingerprint_)`（No-Progress Circuit Breaker）→ `{allow_stop = true, circuit_broken = true}`。
  5. 否则：
     - `++premature_stop_continuations_`；
     - `last_stop_guard_fingerprint_ = std::move(fp)`；
     - 返回 `{allow_stop = false, continuation_prompt = "<system-reminder>...</system-reminder>", circuit_broken = false}`，列出未完成步骤并引导模型继续执行或收口状态。

#### 3.3.5 Checkpoint 持久化（`ExportStateJson` / `ImportStateJson`）
- `ExportStateJson()` 导出 versioned JSON：
  ```json
  {
    "version": 1,
    "steps": [{"title": "...", "status": "pending"}],
    "rounds_since_update": 0,
    "boundary_dirty": false,
    "premature_stop_continuations": 0,
    "last_stop_guard_fingerprint": ""
  }
  ```
- `ImportStateJson(std::string_view state_json)`：
  - 校验合法 JSON 对象、`version == 1`、`steps` 为数组且所有项符合与 `ApplyUpdate` 一致的标题/状态/数量约束（空数组允许），以及各计数字段类型与非负性。
  - All-or-Nothing 原子提交：校验失败返回 `absl::InvalidArgumentError` 且保持原状态不变；成功返回 `absl::OkStatus()`。

---

### 3.4 内置工具工厂：`MakeUpdateStepsTool`

- 使用 `agentflow::NativeFnTool` 构造 `std::shared_ptr<agentflow::Tool>`，工具名 `kUpdateStepsToolName`（`"update_steps"`）。
- `description` 内嵌 **Zero-RTT 并发调用铁律**：
  - 仅用于 `>= 3` 步的多步任务（1–2 步简单问答跳过）。
  - 每次发送完整有序列表（全量覆盖）；传 `steps: []` 清空。
  - **并发铁律**：必须在同一轮 tool call 中与当前步骤的第一个实际工具并行调用 `update_steps`，严禁单独空跑一轮仅更新步骤。
  - 最后一步完成时将全部步骤收口为 `done` / `skipped`（或 `failed`）。
- `params_json_schema` 声明 `{"type":"object","properties":{"steps":{"type":"array","items":{"type":"object","properties":{"title":{"type":"string"},"status":{"type":"string","enum":["pending","in_progress","done","skipped","failed"]}},"required":["title","status"]}}},"required":["steps"]}`。
- `Invoke` 协程检查 `cancel.IsCancelled()` 与 `tracker != nullptr`，正常路径直接 `co_return tracker->ApplyUpdate(args_json);`。

---

### 3.5 `AgentNode` 可选集成：`agentflow/nodes/agent_node.{h,cc}`

1. **配置扩展**：
   - `AgentNodeConfig` 新增 `std::optional<workflow::StepTrackerConfig> step_tracker;`。
   - `agent_node.h` 引入 `#include <optional>` 与 `#include "agentflow/workflow/step_tracker.h"`；`agentflow/nodes/BUILD.bazel` 添加 `"//agentflow/workflow:step_tracker"` 依赖。
2. **Per-Run 生命周期与去重**：
   - 在 `AgentNode::Run` 入口，当 `cfg_.step_tracker.has_value() && cfg_.step_tracker->enabled` 时，创建本次运行专属的 `tracker` 与 `step_tool = workflow::MakeUpdateStepsTool(tracker)`，不修改 `cfg_`。
   - `BuildToolsJson(const std::shared_ptr<Tool>& step_tool)`：若 `step_tool` 非空且 `cfg_.extra_tools` 中尚未存在名为 `update_steps` 的工具，将其追加到 `tools_json`。
   - `DispatchTool(..., const std::shared_ptr<Tool>& step_tool)`：保持 `cfg_.extra_tools` 最高优先级，未命中时再匹配 `step_tool`，最后回落 `tool_view` / `tool_registry`。
3. **Stale Nudge 协议安全注入（兼顾 OpenAI 与 LiteRT-LM）**：
   - 经实证检查 `agentflow/inference/openai/message_map.cc`（L91–L118），`role: "tool"` 消息中的每个 `content` 项都必须具备对应的 `id`（即 `tool_call_id`），不能插入无 `id` 的合成项。
   - 因此，每轮工具调用收集完毕后：
     - 计算 `updated_steps_this_round`（本轮 `calls` 中是否存在 `name == kUpdateStepsToolName`）；
     - 调用 `tracker->OnToolRoundCompleted(updated_steps_this_round)`；
     - 若 `auto reminder = tracker->TakePendingReminder()` 非空且 `!tool_content.empty()`，将 `"\n\n" + *reminder` 追加到 `tool_content.back()["response"]["value"]` 字符串尾部。
   - 该方式同时兼容 OpenAI `tool_call_id` 协议与 LiteRT-LM Gemma jinja 模板，实现零额外往返（0-RTT）且完全不破坏 KV-Cache 前缀。
4. **提前停机软续跑接线**：
   - 当模型响应无 `tool_calls` 时，先提取 `final_answer`；
   - 若启用了 `tracker`，构造 `workflow::StopGuardContext{ .cancelled = cancel.IsCancelled(), .hit_limit = (iter + 1 >= cfg_.max_iter) }` 并调用 `tracker->EvaluateStopGuard(stop_ctx)`；
   - 若 `!decision.allow_stop`，将 `message_json` 设置为标准 `role: "user"` 文本消息（`{"role":"user","content":[{"type":"text","text":decision.continuation_prompt}]}`）并 `continue` 进入下一轮迭代；否则 `break` 输出 `final_answer`。
5. **函数体量拆分**：
   - 同步将 `agent_node.cc` 中的工具调用规范化解析、并发派发结果拼装与用户文本消息构造提取为独立小函数，确保 `AgentNode::Run` 及所有辅助函数均 `<= 120` 行。

---

## 4. 分步实施计划

| 步骤 | 改动文件 | 依赖 | 核心内容 |
| --- | --- | --- | --- |
| Step 1 | `agentflow/core/utf8.h`（新建）<br>`agentflow/core/BUILD.bazel`<br>`agentflow/workflow/task_graph.cc`<br>`agentflow/workflow/BUILD.bazel` | 无 | 提取共享 `CountUtf8CodePoints`，消除 `task_graph.cc` 与后续 `step_tracker.cc` 的跨文件重复 |
| Step 2 | `agentflow/workflow/step_tracker.h`（新建）<br>`agentflow/workflow/step_tracker.cc`（新建）<br>`agentflow/workflow/BUILD.bazel` | Step 1 | 实现 `StepTracker` 全部状态机、校验/容错、`<system-reminder>`、`EvaluateStopGuard`、Checkpoint 序列化与 `MakeUpdateStepsTool` |
| Step 3 | `agentflow/nodes/agent_node.h`<br>`agentflow/nodes/agent_node.cc`<br>`agentflow/nodes/BUILD.bazel` | Step 2 | `AgentNodeConfig::step_tracker` 接线、per-run 工具暴露与派发、Stale Nudge 尾部追加、提前停机软续跑与函数拆分 |
| Step 4 | `tests/unit/workflow/step_tracker_test.cc`（新建）<br>`tests/unit/workflow/BUILD.bazel`<br>`tests/unit/nodes/agent_node_step_tracker_test.cc`（新建）<br>`tests/unit/nodes/BUILD.bazel` | Step 2, Step 3 | 编写全覆盖单元测试与 `AgentNode` 集成测试 |
| Step 5 | 容器复现 & Forgejo CI | Step 4 | 执行 `git diff --check`、行数/规范自查、受限容器复现与 Forgejo CI 全量构建测试 |

---

## 5. 测试与验收标准

### 5.1 单元测试矩阵

1. **`tests/unit/workflow/step_tracker_test.cc`**：
   - 全量覆盖更新、紧凑回显 `ok`/`steps`/`summary` 字段校验。
   - 空数组 `steps: []` 显式清空与状态重置。
   - 同义状态别名归一化（`completed` → `done`、`cancelled`/`canceled` → `skipped`，含大小写与首尾空白）。
   - Stringified JSON 数组容错（含非空数组字符串、`"[]"` 空数组字符串、以及非法字符串拒绝）。
   - 非法参数 All-or-Nothing 原子回退（非法 JSON、缺 `steps`、步数越界 `< min_steps` / `> max_steps`、空标题/纯空白标题、UTF-8 码点超 `max_title_chars`、非法 `status`、超出 `max_in_progress`），验证失败后原有 `steps_` 与计数器毫发无损。
   - `<system-reminder>` 状态机：`OnCompactionBoundary`、`OnTurnResumeBoundary`、`stale_nudge_rounds` 精确触发、去重（连续二次调用返回 `std::nullopt`）、全完成时不触发、`stale_nudge_rounds <= 0` 关闭。
   - `EvaluateStopGuard`：
     - 全部完成时直接放行；
     - 合法挂起/终止豁免（`has_pending_approval`、`has_async_dispatch`、`yielded_to_user`、`cancelled`、`hit_limit` 逐项验证）；
     - 1 次软续跑触发与达上限熔断（`circuit_broken == true`）；
     - `max_premature_stop_continuations >= 2` 场景下，无进展指纹一致即刻熔断（No-Progress Circuit Breaker）vs 更新步骤改变指纹后允许继续。
   - `ExportStateJson` / `ImportStateJson`：完整状态往返一致性（含步骤、计数器、脏标记、续跑计数与指纹），以及非法版本号/损坏 JSON 原子回退。
   - `MakeUpdateStepsTool`：工具名 `"update_steps"`、Schema 合法性与 Zero-RTT 并发描述关键字、协程调用成功/取消路径。

2. **`tests/unit/nodes/agent_node_step_tracker_test.cc`**：
   - 默认（`step_tracker` 未配置或 `enabled = false`）不暴露 `update_steps` 且不干预自然停止。
   - 启用 `step_tracker` 时自动向后端 `tools_json` 注入 `update_steps`，并可与业务工具同轮并发调用。
   - Stale Nudge 触发时，`<system-reminder>` 正确追加至最后一笔工具结果文本尾部（不破坏 `tool_call_id` 结构），且不篡改 `system_message_json`。
   - 模型在存在未完成步骤时提前停止，触发 1 次软续跑 `user` 消息；若模型收口步骤后再次停止则正常输出最终回复；若仍未更新步骤则熔断放行避免死循环；触达 `max_iter` 时不再触发续跑。

### 5.2 验证命令（遵循 `docs/dev-rules/build.md`）

- 语法/格式边界检查：`git diff --check`
- 受限容器全量复现：`bash deploy/ci/reproduce.sh all`
- Forgejo CI 门禁验证：推送 `origin` 与 `forgejo`（验证双端 SHA 一致），核验 Forgejo `quality` 工作流执行 `bazel build //agentflow/...` 与 `bazel test //tests/unit/...` 全绿及 artifacts（`ci-source-identity`、`ci-bazel-evidence`、`ci-log`）。
