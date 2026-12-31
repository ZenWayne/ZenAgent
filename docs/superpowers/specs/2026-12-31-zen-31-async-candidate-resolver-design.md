# ZEN-31：ToolWarmupRule 异步候选召回器（AsyncCandidateResolver）、超时 Fail-Open 与空候选跳过 FRD 与实施计划

- **工单**：`ZEN-31`
- **日期**：2026-12-31
- **仓库**：`zen`（C++20 / Bazel）
- **需求类型**：后端通用预热加速框架接口扩展（`agentflow/accelerator`）
- **`needs_design` 判定**：`false` — 纯 C++ 框架层接口扩展、协程并发编排与 GTest 单元测试，不涉及任何前端页面、UI 组件交互、视觉布局或原型设计；Gate 1 审批通过后直接进入 `04-Dev` 实施。

---

## 1. 背景与问题

当前 `PreTurnAccelerator`（`agentflow/accelerator/`）的 `ToolWarmupRule` 仅支持同步候选源（`static_candidates`、`state_json_source`、`state_extractor`、`skill_source`）。当业务侧候选池（例如系统内置 + 用户自定义 + 模板市场 Skills，或外部动态索引资源）扩展至数十乃至数百项时，直接将全量候选塞入会话 `State` 或一次性投入 System 1（`IDecisionBackend::Evaluate`）闭集 `ChoiceQuestion` 会带来两类瓶颈：

1. **闭集膨胀与概率退化**：选项数逼近 `kMaxPreTurnClosedSetItems = 255` 上限，System 1 推理延迟上升，且多选项概率校准质量下降。
2. **会话状态膨胀与实时性不足**：全量候选常驻 `State` 导致内存与序列化开销线性增长，且长会话中无法实时感知外部新增/编辑条目。

本单在 `agentflow/accelerator` 框架层引入业务无关的**异步候选预召回接口（`AsyncCandidateResolver`）**，在组装合并 `DecisionRequest` 之前并发执行外部混合检索（如 Embedding + BM25 Top-K 召回），将召回的精简 Top-K 候选送入 System 1 闭集精排与只读工具预执行注入（`IConversation::InjectSyntheticToolExchange`），同时严格保障并发关键路径不叠加、超时/异常 Fail-Open 与 0 候选零开销跳过。

---

## 2. 目标、非目标与约束

### 2.1 目标（本单交付范围）

1. **声明式异步召回契约扩展**（`agentflow/accelerator/pre_turn_rules.h`、`agentflow/accelerator/pre_turn_accelerator.h`）：
   - 新增 `AsyncCandidateResolverContext`、`AsyncCandidateResolver` 与 `CandidateRecallRecord`。
   - 在 `ToolWarmupRule` 新增 `async_candidate_resolver` 与独立超时控制 `candidate_resolve_timeout{250ms}`。
   - 在 `PreTurnResult` 新增审计字段 `std::vector<CandidateRecallRecord> candidate_recalls`。
2. **Phase 0 并发预召回与关键路径并发拓扑**（新增独立子模块 `agentflow/accelerator/warmup_candidate_recall.{h,cc}`，并接入 `agentflow/accelerator/pre_turn_accelerator.cc`）：
   - 通过 `runtime::FanOutGather` 并发执行所有配置了 `async_candidate_resolver` 的有效非依赖规则，每条规则独立施加 `candidate_resolve_timeout`（`> 0ms` 生效，`<= 0ms` 仅受外层 `CancelToken` 约束）。
   - 若 `PreTurnRequest::attachment_resolver` 同时存在，通过 `runtime::GatherTuple` 保持 `attachment_resolver` 与「Phase 0 候选预召回 → 组装 `DecisionRequest` → Phase 1 `IDecisionBackend::Evaluate`」整条决策支路并发执行，总关键路径耗时保持 `max(attach_ms, recall_ms + decision_ms)`。
   - 当输入无有效决策文本（`!HasValidDecisionInput`）或外层已取消时，直接跳过 `async_candidate_resolver`。
3. **候选稳定合并去重、0 候选省略与跳过 System 1**（`agentflow/accelerator/warmup_candidates.{h,cc}`）：
   - 合并顺序固定为：`static_candidates -> async_recalled -> state_json_source -> state_extractor -> skill_source`，按 `key` 稳定去重并受 `kMaxPreTurnClosedSetItems`（含 `none` 哨兵时为 `kMaxPreTurnClosedSetItems - 1`）上限保护。
   - 当某规则经召回与本地源合并后候选数为 `0` 时，不向 `DecisionRequest::questions` 注册 `ChoiceQuestion` / `NoulQuestion`；若本轮合并后无任何有效问题（例如 `model_route` 被 `skip_when_user_locked` 跳过且所有 warmup 规则均无候选），直接跳过 `IDecisionBackend::Evaluate` 调用。
4. **严格 Fail-Open 与本地源回退**：
   - `async_candidate_resolver` 超时、被取消、返回非 OK `absl::Status` 或抛出异常时，绝不中断当前 Turn；在 `candidate_recalls` 中记录 `degraded = true`、延迟 `latency_ms`（复用 `observability::ElapsedMs`）及对应 `status`，并平滑回退至该规则剩余已配置的本地候选源（无剩余候选则安全省略该规则）。
5. **完备 GTest 单元测试**（新增 `tests/unit/accelerator/warmup_candidate_recall_test.cc` 并注册至 `tests/unit/accelerator/BUILD.bazel`）。

### 2.2 非目标（Non-Goals）

- 不在 `zen` 框架层实现具体业务的 Embedding / BM25 检索客户端或向量索引（属于下游业务方通过 `AsyncCandidateResolver` 回调注入）。
- 不修改 `IDecisionBackend`、`IConversation`、`Tool` 或 `runtime::FanOutGather` / `GatherTuple` 既有公共接口。
- 不修改 `depends_on` 依赖规则的两阶段触发模型（`depends_on` 规则本身不发射 `DecisionQuestion`，因此不参与 Phase 0 异步候选召回）。
- 不引入任何新的第三方依赖（`MODULE.bazel` 零变更）。
- 不涉及任何前端、UI 或原型设计变更。

### 2.3 硬约束与工程规范

- **宿主编译隔离红线**（`docs/dev-rules/build.md`）：严禁在宿主机执行 `bazel` / `cmake` / `g++` / `clang`；唯一验证入口为受限容器复现脚本（`bash deploy/ci/reproduce.sh all`）与 Forgejo CI（`deploy/ci/checks.sh`）。
- **C++ 模块粒度与代码整洁红线**（`docs/dev-rules/cpp-modularity.md`）：
  - 新增 Phase 0 异步召回编排下沉至独立子模块 `warmup_candidate_recall.{h,cc}`，避免向 `pre_turn_accelerator.cc`（现 372 行）或 `warmup_candidates.cc`（现 323 行）原地堆叠导致超过 500/700 行红线，且保持 `warmup_candidates` 纯同步零协程依赖。
  - 所有单函数/协程体量控制在 `<= 120` 行。
  - 耗时统计强制复用 `agentflow/observability/json_log.h` 的 `observability::ElapsedMs`，禁止手写计时函数。
  - 字符串拼接强制复用 `absl::StrJoin` / `absl::StrCat`，禁止手写循环拼接。
  - 框架层零具体产品/业务字段名硬编码。
- **Bazel `layering_check` 合规**：所有直接 `#include` 的头文件对应目标均显式声明于 `BUILD.bazel` `deps`。
- **向后兼容**：所有新增结构体字段均带默认值；`CollectRuleCandidates` 与 `PrepareWarmupRules` 新增参数均带 `= nullptr` 默认值，既有调用方与单测零破坏。

---

## 3. 详细技术设计

### 3.1 公共契约与数据结构

#### 3.1.1 `agentflow/accelerator/pre_turn_rules.h`

新增头文件依赖：`#include <chrono>`、`#include "absl/status/status.h"`、`#include "agentflow/inference/decision_backend.h"`（同步在 `BUILD.bazel` 的 `pre_turn_rules` target 添加 `"//agentflow/inference:decision_backend"` 与 `"@abseil-cpp//absl/status"`）。

新增类型与字段：

```cpp
// ── Async Candidate Recall Seam (Phase 0) ────────────────────────────────────

struct AsyncCandidateResolverContext {
  // Reference to PreTurnRequest::decision_input (outlives Run()).
  const DecisionInput& decision_input;
  // Plain-text query extracted from `decision_input`:
  //   - When `decision_input.is_raw_json` is true: empty string (callers may
  //     inspect `decision_input.raw_json` directly without extra copies).
  //   - Otherwise: non-empty `kText` parts joined by "\n".
  std::string query_text;
  // Non-owning session/graph State pointer from PreTurnRequest (may be null).
  const State* state = nullptr;
  // Optional turn identifier from PreTurnRequest::turn_id.
  std::string turn_id;
};

using AsyncCandidateResolver = std::function<
    asio::awaitable<absl::StatusOr<std::vector<WarmupCandidate>>>(
        const AsyncCandidateResolverContext& ctx,
        const CancelToken& cancel)>;

struct CandidateRecallRecord {
  std::string rule_id;
  std::size_t recalled_count = 0;
  bool degraded = false;
  double latency_ms = 0.0;
  absl::Status status = absl::OkStatus();
};
```

在 `ToolWarmupRule` 中追加：

```cpp
  // Candidate sources (composed in order: static -> async_recalled ->
  // state_json -> state_fn -> skill_source, deduplicated by candidate key).
  std::vector<WarmupCandidate> static_candidates;
  AsyncCandidateResolver async_candidate_resolver;
  // Per-rule deadline for `async_candidate_resolver`.
  // > 0ms enforces an independent timer; <= 0ms relies only on outer CancelToken.
  std::chrono::milliseconds candidate_resolve_timeout{250};
  std::optional<StateJsonCandidateSource> state_json_source;
  StateCandidateExtractor state_extractor;
  std::optional<SkillLibraryCandidateSource> skill_source;
```

> **说明**：将 `CandidateRecallRecord` 定义在 `pre_turn_rules.h`（已被 `pre_turn_accelerator.h` 传递包含），既使所有包含 `pre_turn_accelerator.h` 的调用方直接可见，又避免 `pre_turn_accelerator.h` 反向依赖内部模块 `warmup_candidate_recall.h`。预计 `pre_turn_rules.h` 总行数约 315 行（低于 350 行警戒线）。

#### 3.1.2 `agentflow/accelerator/pre_turn_accelerator.h`

在 `PreTurnResult` 中追加：

```cpp
  // Deterministic audit trail of Phase 0 AsyncCandidateResolver invocations
  // (ordered by declaration index of eligible rules in config_.warmup_rules).
  std::vector<CandidateRecallRecord> candidate_recalls;
```

更新 `PreTurnAccelerator::Run` 注释以体现 `Phase 0 (AsyncCandidateRecall) -> Phase 1 (Evaluate)` 与 `attachment_resolver` 并发扇出。预计 `pre_turn_accelerator.h` 总行数约 275 行（低于 350 行警戒线）。

#### 3.1.3 配置校验边界（`model_route_evaluator.cc`）

- `ToolWarmupRule::candidate_resolve_timeout` 允许 `<= 0ms`（语义：禁用单规则独立计时器，仅受外层 `CancelToken` 约束），因此 `ValidateWarmupRule` 不将 `<= 0ms` 视为非法配置。
- `depends_on` 依赖规则在 Phase 0 召回阶段直接跳过（与 `PrepareWarmupRules` 保持一致）。

---

### 3.2 Phase 0 异步候选召回子模块（`agentflow/accelerator/warmup_candidate_recall.{h,cc}`）

新增独立内部子模块，职责单一、边界清晰：

```cpp
// agentflow/accelerator/warmup_candidate_recall.h
namespace agentflow::accelerator {

struct CandidateRecallBatchResult {
  // Maps warmup_rules index -> recalled candidates (only populated on ok()
  // with non-empty results).
  std::unordered_map<std::size_t, std::vector<WarmupCandidate>> recalled_by_rule;
  // Audit records in rule declaration order for every eligible rule that
  // declared `async_candidate_resolver`.
  std::vector<CandidateRecallRecord> records;
};

// Extracts plain-text query string from DecisionInput:
// empty when `is_raw_json` is true; otherwise non-empty kText parts joined
// with "\n".
std::string ExtractDecisionQueryText(const DecisionInput& input);

// Concurrently executes all eligible ToolWarmupRule::async_candidate_resolver
// callbacks via runtime::FanOutGather with per-rule independent timeout and
// strict Fail-Open isolation.
asio::awaitable<CandidateRecallBatchResult> RecallAsyncCandidates(
    const std::vector<ToolWarmupRule>& warmup_rules,
    const DecisionInput& decision_input, const State* state,
    std::string_view turn_id, const CancelToken& cancel);

}  // namespace agentflow::accelerator
```

#### 核心执行逻辑与生命周期保证

1. **筛选合格规则**：遍历 `warmup_rules`（索引 `i`），筛选同时满足以下条件的规则：
   - `rule.depends_on.empty()`
   - `static_cast<bool>(rule.async_candidate_resolver)`
   - `ValidateWarmupRule(rule, i).ok()`
   若无合格规则，立即 `co_return CandidateRecallBatchResult{}`（零分配、零协程开销）。
2. **共享只读上下文（避免 N 份拷贝与悬空引用）**：
   - 构造一次 `std::shared_ptr<const AsyncCandidateResolverContext>`，保存 `decision_input` 引用（由 `PreTurnRequest` 保证生命周期覆盖 `Run()`）、`ExtractDecisionQueryText(decision_input)`、`state` 指针与 `std::string(turn_id)`。
   - 多个规则的 `FanOutTask` 共享该 `shared_ptr`，零重复字符串拷贝。
3. **单规则独立超时与取消传播**：
   - `FanOutOptions` 设为 `max_concurrency = 0`（全并发）、`timeout = 0ms`（不施加统一全局截止时间，改由每条规则按自身 `candidate_resolve_timeout` 独立控制）、`fail_fast = false`（某条规则失败/超时绝不取消兄弟规则）。
   - 在单条规则任务协程内：
     - 记录起始时间 `const auto start = std::chrono::steady_clock::now();`。
     - 若 `rule.candidate_resolve_timeout > std::chrono::milliseconds::zero()`：
       - 创建独立 `auto rule_cancel = std::make_shared<CancelSource>()`；
       - 通过 `auto parent_reg = fanout_cancel.OnCancelScoped([rule_cancel]() { rule_cancel->Cancel(); });` 双向桥接外层取消（RAII 自动注销）；
       - 启动 `asio::steady_timer`（绑定当前协程执行器）在 `candidate_resolve_timeout` 到期时置位 `timed_out = true` 并调用 `rule_cancel->Cancel()`；
       - 协程结束时立即 `timer->cancel()` 释放计时器。
     - 若 `rule.candidate_resolve_timeout <= std::chrono::milliseconds::zero()`：直接使用 `fanout_cancel`。
     - 在 `try { ... } catch (const std::exception& e) { ... } catch (...) { ... }` 保护下 `co_await resolver(*ctx, effective_cancel)`。
     - **超时裁决规范化**：
       - 若外层 `fanout_cancel.IsCancelled()` 为 `true`：归类为 `absl::CancelledError`（外层主动取消优先于单规则超时）。
       - 否则若 `timed_out->load(std::memory_order_acquire)` 为 `true`：统一归类为 `absl::DeadlineExceededError`（即使慢回调忽略 `CancelToken` 在超时后返回 `ok()`，仍按超时降级处理，严格守住截止时间契约），`degraded = true`，丢弃迟到结果。
       - 否则若返回非 OK `absl::Status` 或捕获异常：`degraded = true`，保留原始 `status`（异常转为 `absl::InternalError`），`recalled_count = 0`。
       - 否则（`ok()` 且未超时）：`degraded = false`，`recalled_count = candidates.size()`，`status = absl::OkStatus()`。
     - 计算 `record.latency_ms = observability::ElapsedMs(start)`。
4. **有序聚合**：`FanOutGather` 严格按输入顺序返回结果，按规则声明顺序填充 `records` 并在 `!degraded && !candidates.empty()` 时写入 `recalled_by_rule[rule_index]`。

---

### 3.3 并发关键路径拓扑（`agentflow/accelerator/pre_turn_accelerator.cc`）

```mermaid
flowchart TD
    Entry["PreTurnAccelerator::Run(request, cancel)"] --> PreCancel{"cancel.IsCancelled()?"}
    PreCancel -- 是 --> EarlyReturn["直接 Fail-Open 返回\n(不调用 resolver / Evaluate)"]
    PreCancel -- 否 --> HasAttach{"attachment_resolver\n已配置?"}

    HasAttach -- 否 --> BranchAOnly["直接执行 Branch A\n(Decision Pipeline)"]
    HasAttach -- 是 --> Gather["runtime::GatherTuple(cancel,\nBranch A, Branch B)"]

    subgraph BranchA["Branch A：Decision Pipeline"]
        A0{"HasValidDecisionInput?"}
        A0 -- 是 --> Recall["Phase 0: RecallAsyncCandidates\n(FanOutGather + 单规则独立超时)"]
        A0 -- 否 --> SkipRecall["跳过 Phase 0 外部检索"]
        Recall --> Assemble["AssembleMergedDecisionRequest\n(合并去重 + 0 候选省略)"]
        SkipRecall --> Assemble
        Assemble --> ShouldEval{"should_eval?\n(backend!=null && !questions.empty() && valid_input)"}
        ShouldEval -- 是 --> Eval["Phase 1: IDecisionBackend::Evaluate"]
        ShouldEval -- 否 --> SkipEval["跳过 Evaluate\n(decision_invoked = false)"]
    end

    subgraph BranchB["Branch B：Attachment Pipeline"]
        Attach["attachment_resolver(branch_cancel)"]
    end

    Gather --> Merge["汇总 Branch A & Branch B 结果\n总耗时 = max(attach_ms, recall_ms + decision_ms)"]
    BranchAOnly --> Merge
    Merge --> Phase2["Phase 2: ModelRouteRule + ModelCatalog 仲裁"]
    Phase2 --> Phase3["Phase 3: Warmup 选型 + FanOutGather 工具执行 + 注入"]
```

关键设计细节：
- `Branch A` 返回值封装为轻量结构体 `DecisionBranchOutcome`（包含 `AssembledDecisionRequest`、`std::vector<CandidateRecallRecord>`、`bool decision_invoked`、`DecisionResult`），不直接跨分支共享可变指针，杜绝异常中止时的状态撕裂。
- `Branch A` 与 `Branch B` 内部均捕获所有异常（Fail-Open），因此 `Branch B` 抛异常或失败不会触发 `GatherTuple` 取消 `Branch A`，反之亦然；而外层 `cancel` 取消时会同时传播到 `Branch A`（含 Phase 0 所有 `async_candidate_resolver` 与 Phase 1 `Evaluate`）和 `Branch B`。
- 当 `HasValidDecisionInput(request.decision_input)` 为 `false` 时：
  - Phase 0 完全跳过，不触发任何 `async_candidate_resolver`（`candidate_recalls` 为空）；
  - `AssembleMergedDecisionRequest` 仍检查是否有静态/路由问题：若有问题但输入无效，维持既有行为（`decision_result.degraded = true`, `kInvalidRequest`）；若无任何问题，正常跳过 `Evaluate`。

---

### 3.4 候选合并、去重顺序与 0 候选跳过（`agentflow/accelerator/warmup_candidates.{h,cc}`）

1. **函数签名向后兼容扩展**：
   ```cpp
   std::vector<WarmupCandidate> CollectRuleCandidates(
       const ToolWarmupRule& rule, const State* state,
       const std::vector<WarmupCandidate>* async_recalled = nullptr);

   PreparedWarmupBatch PrepareWarmupRules(
       const std::vector<ToolWarmupRule>& warmup_rules, const State* state,
       DecisionRequest* decision_req,
       const std::unordered_map<std::size_t, std::vector<WarmupCandidate>>*
           recalled_by_rule = nullptr);
   ```
2. **合并顺序与去重**：
   - `raw` 按严格顺序追加：
     1. `rule.static_candidates`
     2. `*async_recalled`（当非空时）
     3. `rule.state_json_source`
     4. `rule.state_extractor`
     5. `rule.skill_source`
   - 沿用既有 `seen_keys` 稳定去重逻辑：忽略空 `key`、忽略与 `none_option_key` 冲突的 `key`（当启用 `none` 哨兵时）、首次出现优先保留、默认回填 `description = key` 与 `tool_name = fallback_tool_name`、上限截断为 `cap`（`kMaxPreTurnClosedSetItems - 1` 或 `kMaxPreTurnClosedSetItems`）。
3. **0 候选自动省略与空问题集跳过**：
   - `CollectRuleCandidates` 返回空 `vector` 时，`BuildWarmupQuestion` 返回 `std::nullopt`，`PrepareWarmupRules` 不向 `decision_req->questions` 注册问题，也不加入 `batch.prepared_rules`。
   - 若所有规则（含 `model_route_rule` 因 `skip_when_user_locked` 被跳过）均未产生问题，则 `decision_req->questions.empty()` 为 `true`，`assembled.should_eval` 为 `false`，`IDecisionBackend::Evaluate` 完全不调用（`result.decision_invoked == false`）。

---

## 4. 分步实施计划

### Step 1：扩展公共数据契约与头文件依赖
- **改动文件**：
  - `agentflow/accelerator/pre_turn_rules.h`：新增 `AsyncCandidateResolverContext`、`AsyncCandidateResolver`、`CandidateRecallRecord`；在 `ToolWarmupRule` 新增 `async_candidate_resolver` 与 `candidate_resolve_timeout{250}`。
  - `agentflow/accelerator/pre_turn_accelerator.h`：在 `PreTurnResult` 新增 `std::vector<CandidateRecallRecord> candidate_recalls`，更新类文档注释。
  - `agentflow/accelerator/BUILD.bazel`：为 `pre_turn_rules` 添加 `"//agentflow/inference:decision_backend"` 与 `"@abseil-cpp//absl/status"` 依赖。
- **依赖关系**：无前置依赖，后续步骤均依赖本步。

### Step 2：扩展同步候选合并顺序（`warmup_candidates`）
- **改动文件**：
  - `agentflow/accelerator/warmup_candidates.h`：为 `CollectRuleCandidates` 与 `PrepareWarmupRules` 追加带默认 `= nullptr` 的 `async_recalled` / `recalled_by_rule` 参数。
  - `agentflow/accelerator/warmup_candidates.cc`：实现 `static_candidates -> async_recalled -> state_json_source -> state_extractor -> skill_source` 合并与去重顺序。
- **依赖关系**：依赖 Step 1。

### Step 3：新增 Phase 0 异步候选召回子模块（`warmup_candidate_recall`）
- **改动文件**：
  - 新增 `agentflow/accelerator/warmup_candidate_recall.h`
  - 新增 `agentflow/accelerator/warmup_candidate_recall.cc`
  - 更新 `agentflow/accelerator/BUILD.bazel`：新增 `cc_library(name = "warmup_candidate_recall", ...)`，依赖 `:model_route_evaluator`、`:pre_turn_rules`、`//agentflow/core`、`//agentflow/inference:decision_backend`、`//agentflow/observability:json_log`、`//agentflow/runtime:structured_concurrency`、`@abseil-cpp//absl/status`、`@abseil-cpp//absl/status:statusor`、`@abseil-cpp//absl/strings`、`@asio`。
- **关键实现点**：
  - `ExtractDecisionQueryText` 使用 `absl::StrJoin` 拼接非空 `kText` 片段，`is_raw_json` 返回空串。
  - `RecallAsyncCandidates` 使用 `runtime::FanOutGather`（`fail_fast = false`, `timeout = 0ms`）并发执行每条规则，单规则内部用 `CancelSource` + `OnCancelScoped` + `asio::steady_timer` 实现独立超时，并用 `observability::ElapsedMs` 记录单规则延迟。
- **依赖关系**：依赖 Step 1（与 Step 2 可并行）。

### Step 4：接入 `PreTurnAccelerator::Run` 并发编排
- **改动文件**：
  - `agentflow/accelerator/pre_turn_accelerator.cc`：重构 `RunTurnStartFanOut` 为 `RunDecisionBranch`（Phase 0 召回 → `AssembleMergedDecisionRequest` → Phase 1 `Evaluate`）与 `attachment_resolver` 通过 `runtime::GatherTuple` 并发执行；在 `!HasValidDecisionInput` 时跳过 Phase 0；将 `candidate_recalls` 填入 `PreTurnResult`。
  - `agentflow/accelerator/BUILD.bazel`：为 `pre_turn_accelerator` 添加 `:warmup_candidate_recall` 依赖。
- **依赖关系**：依赖 Step 2、Step 3。

### Step 5：编写完备 GTest 单元测试
- **改动文件**：
  - 新增 `tests/unit/accelerator/warmup_candidate_recall_test.cc`
  - 更新 `tests/unit/accelerator/BUILD.bazel`：注册 `cc_test(name = "warmup_candidate_recall_test", ...)`。
- **测试用例矩阵**：
  1. **端到端召回 → 精排 → 预执行注入**：`AsyncCandidateResolver` 返回 Top-K 候选（校验 `ctx.query_text`、`ctx.decision_input`、`ctx.state`、`ctx.turn_id` 透传正确）→ 组装 `ChoiceQuestion` → System 1 命中 → 并发预执行只读工具并注入合成 `ToolExchange` → 校验 `candidate_recalls`（`recalled_count`、`degraded == false`、`latency_ms >= 0`、`status.ok()`）。
  2. **合并顺序与去重上限**：验证 `static_candidates -> async_recalled -> state_json_source -> state_extractor -> skill_source` 优先级（同 `key` 保留先出现的描述与参数）及 `kMaxPreTurnClosedSetItems` 上限截断。
  3. **0 候选自动省略与跳过 `IDecisionBackend::Evaluate`**：
     - 场景 3a：双规则中规则 A 召回 0 候选、规则 B 有候选 → `DecisionRequest::questions` 仅包含规则 B；规则 A 的 `CandidateRecallRecord` 为 `recalled_count == 0, degraded == false, status.ok()`。
     - 场景 3b：`model_route` 被 `skip_when_user_locked` 跳过且唯一 warmup 规则召回 0 候选 → `IDecisionBackend::Evaluate` 调用次数为 `0`（`decision_invoked == false`），`ModelCatalog` 仍正确仲裁 `user_locked_model`。
  4. **严格 Fail-Open 与本地源回退**：
     - 场景 4a：超时（`candidate_resolve_timeout = 30ms`，resolver 等待 `CancelToken` 或慢于阈值）→ `degraded == true`、`absl::IsDeadlineExceeded(status)`，不中断 Turn，且若配置了 `state_json_source` 仍回退使用本地候选完成 System 1 评估与预热；
     - 场景 4b：resolver 返回非 OK `absl::Status`（如 `UnavailableError`）→ `degraded == true`，保留错误状态，回退本地候选或安全省略；
     - 场景 4c：resolver 抛出 `std::runtime_error` / 未知异常 → `degraded == true`、`absl::IsInternalError(status)`，绝不外泄异常；
     - 场景 4d：`candidate_resolve_timeout <= 0ms` 时不受默认 250ms 限制，正常完成或仅受外层 `CancelToken` 取消。
  5. **多规则并发扇出 + `attachment_resolver` 并行关键路径 + 取消传播**：
     - 场景 5a：2 条规则的 `async_candidate_resolver`（如各耗时 60ms，其中一条超时 25ms 不影响另一条）与 `attachment_resolver`（耗时 100ms）并发执行，验证并发重叠（通过原子并发计数 / 屏障或计时证明未串行叠加）且两条规则独立超时互不干扰；
     - 场景 5b：外层 `CancelToken` 在 Phase 0 进行中触发取消 → 取消信号传播到所有运行中的 `async_candidate_resolver` 与 `attachment_resolver`，`Run()` 及时返回且 `Evaluate` 未被调用；
     - 场景 5c：`!HasValidDecisionInput`（空文本）与入口已取消（`cancel.IsCancelled()`）时，`async_candidate_resolver` 调用次数均为 `0`；`is_raw_json == true` 时 `ctx.query_text` 为空且 `ctx.decision_input.raw_json` 可读。
- **依赖关系**：依赖 Step 4。

### Step 6：容器化构建、测试与 CI 门禁验证
- **验证命令**（严格遵守 `forgejo-ci-only` 规则，不在宿主机直接跑 `bazel`）：
  1. 格式与空白检查：`git diff --check`
  2. 受限容器全量复现：`bash deploy/ci/reproduce.sh all`（或在 CI 容器内先针对性验证 `//tests/unit/accelerator/...` 后跑全量 `all`）
  3. 推送双远端（`origin` → `forgejo`）并校验 Forgejo CI（`deploy/ci/checks.sh`）全绿。

---

## 5. 验收标准（Acceptance Criteria）

1. `pre_turn_rules.h` 与 `pre_turn_accelerator.h` 完整暴露 ZEN-31 规定的全部类型、签名与字段，且保持 100% 向后兼容。
2. 多条 `ToolWarmupRule` 的 `async_candidate_resolver` 通过 `runtime::FanOutGather` 并发执行并各自遵守独立的 `candidate_resolve_timeout`；与 `attachment_resolver` 并行执行不串行叠加耗时。
3. 合并去重顺序严格为 `static_candidates -> async_recalled -> state_json_source -> state_extractor -> skill_source`，受 `kMaxPreTurnClosedSetItems` 上限保护。
4. 0 候选规则自动省略对应 `DecisionQuestion`；当本轮无任何有效问题时跳过 `IDecisionBackend::Evaluate`。
5. 超时、非 OK 状态、抛异常、取消均严格 Fail-Open，准确记录 `PreTurnResult::candidate_recalls` 并在存在本地候选源时平滑回退。
6. 无有效输入（`!HasValidDecisionInput`）时不触发 `async_candidate_resolver`。
7. 新增与既有 `//tests/unit/accelerator/...` 及全仓测试在受限容器与 Forgejo CI 中 100% 通过，且满足 `docs/dev-rules/cpp-modularity.md` 全部体量、复用与通用边界红线。
