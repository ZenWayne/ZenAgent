# ZEN-17：ContextCompactor KV-Cache 友好阶梯式工具输出遮罩（Observation Masking）与重复读取折叠 FRD 与实施计划

- **工单**：`ZEN-17`
- **日期**：2026-12-29
- **仓库**：`zen`（C++20 / Bazel）
- **需求类型**：后端推理与上下文管理性能优化（`agentflow/inference/openai`）
- **`needs_design` 判定**：`false` — 纯 C++ 后端推理上下文压缩库与结构化日志字段扩展，不涉及任何前端页面、UI 组件交互、视觉布局或原型设计；Gate 1 审批通过后直接进入 `04-Dev` 实施。

---

## 1. 背景与问题

在 `video_maker` 真实创作会话中，单次多镜视频编排请求（含沙箱脚本执行、读取 `SKILL.md` 与异步事件续跑）仅经历 7 个计费轮次，累计输入即达到 **2.05M Tokens**（其中 Prompt Cache 命中 1.97M，占比 96.3%）。排查现有 `agentflow/inference/openai/context_compactor.{h,cc}`，发现 `CompactContext` 存在两个结构性盲区：

1. **单 Turn 多步 Tool Loop 盲区**：现有逻辑仅按 `role == "user"` 且 `open_calls.empty()` 切分大轮边界，并在 `turn_starts.size() <= config.keep_recent_turns`（默认 `4` 轮）时直接短路返回。当单轮内部执行 10~24 步 Tool Loop（`max_iter = 24`）或会话大轮数 `<= keep_recent_turns` 时，期间累积的大块 `role == "tool"` 输出（已消费的 `SKILL.md` 全文、沙箱 `stdout`/`result` JSON、报错日志）不会被裁剪，在后续每一步迭代中被全量重发。
2. **缺少 KV-Cache 友好的阶梯式工具输出遮罩与重复读取折叠**：行业实践（Claude Code Micro-compaction、OpenCode `PRUNE_PROTECT`/`PRUNE_MINIMUM`、JetBrains Research *The Complexity Trap*）表明，保留完整 `assistant` 推理与 `tool_calls` 动作轨迹、仅将保护窗口外的陈旧大块 `tool` 观测结果替换为单行结构化占位符，可在不损失任务成功率的前提下显著降低上下文体积；同时必须采用**阶梯式批处理（未达软水位严格 Append-Only，越过软水位且达到最小回收收益阈值才集中遮罩一次）**，避免逐轮改写历史打碎 ~96% 的 Prefix KV Cache。

---

## 2. 目标、非目标与约束

### 2.1 目标（`zen` 仓库本单交付范围）

1. **向后兼容扩展 `ContextCompactionConfig` 与 `CompactionResult`**（`agentflow/inference/openai/context_compactor.h`）：
   - 新增工具输出遮罩配置项（均带开箱即用默认值），旧调用方无需修改即可保持兼容并自动获得优化能力。
   - 新增可观测性指标字段 `masked_tool_messages` 与 `masked_tokens_saved`。
2. **实现两阶段协同压缩管线**（`agentflow/inference/openai/context_compactor.cc`）：
   - **平时严格 Append-Only**：`effective_tokens < SoftCompactionThreshold(config)` 时零字节修改 `messages`，100% 保护 Prefix KV Cache。
   - **Stage 1（阶梯式 Observation Masking + 重复只读覆盖折叠）**：越过软水位后，即使 `turn_starts.size() <= keep_recent_turns`（包括单 Turn 多步 Tool Loop），优先识别并折叠被更新同参成功调用覆盖的重复只读调用，并对保护窗口外的陈旧大块 `role == "tool"` 消息原地替换为紧凑单行占位符；仅当累计可回收 Token 达到 `min_tool_prune_tokens` 时一次性批量提交，**严禁删除 `tool` 消息节点**，100% 满足 `ValidateForkableHistory` 的 `tool_calls` ↔ `tool` 成对约束。
   - **Stage 2（既有 Turn 级 History Digest 宏压缩）**：若执行 Stage 1 后有效上下文仍达到软水位且 `turn_starts.size() > keep_recent_turns`，无缝衔接既有老 Turn 归档与 `BuildStructuredCompactionSummary` 汇总，并保持首条 `role == "system"` 字节级不变。
3. **`OpenAiChatBackend` 日志透传**（`agentflow/inference/openai/openai_chat_backend.cc`）：
   - 在 `llm.context_compacted` 结构化日志中增加 `masked_tool_messages` 与 `masked_tokens_saved` 字段。
4. **完备单测覆盖**（`tests/unit/inference/openai/context_compactor_test.cc`、`tests/unit/inference/openai/openai_chat_backend_test.cc`）。

### 2.2 非目标（Non-Goals）

- 不修改 `video_maker` 或其他下游仓库的 `ContextCompactionConfig` 配置注入代码（下游按需透传或直接使用本单默认值，属于下游独立变更）。
- 不引入 LLM 异步摘要调用或外部第三方依赖（`MODULE.bazel` 零新增依赖）。
- 不更改 `IConversation` / `IChatBackend` 公共虚接口、Wire JSON 协议格式或 `ExportHistory`/`ImportHistory` 序列化格式。
- 不对非字符串类型的 `tool` 消息 `content`（如潜在的多模态数组载荷）执行盲目遮罩，仅处理字符串 `content`。
- 不涉及任何前端/UI/原型设计变更。

### 2.3 硬约束

- **宿主编译隔离红线**：严禁在宿主机执行 `bazel`/`cmake`/`g++`/`clang`；所有编译与单测验证统一通过 `bash deploy/ci/reproduce.sh all`（受限容器入口）与 Forgejo CI（`deploy/ci/checks.sh`）完成。
- **Layering Check 与跨平台兼容**：遵守 `.bazelrc` 的 `layering_check`，仅使用 C++20 标准库、Abseil 与 `nlohmann/json`；无平台特定系统调用。
- **既有契约不回归**：
  - 首条 `role == "system"` 消息字节级不变；
  - 输出的非 system 消息序列必须通过 `ValidateForkableHistory`；
  - 所有既有 `context_compactor_test` 与 `openai_chat_backend_test` 用例保持通过。

---

## 3. 详细技术设计

### 3.1 公共数据结构扩展（`agentflow/inference/openai/context_compactor.h`）

在 `ContextCompactionConfig` 中追加以下带默认值的成员（向后兼容）：

```cpp
struct ContextCompactionConfig {
  // === 既有字段（保持不变）===
  long long max_context_tokens = 0;
  double soft_threshold_ratio = 0.6;
  std::size_t keep_recent_turns = 4;
  std::size_t max_snippet_chars = 240;
  std::vector<std::string> key_constraints;

  // === ZEN-17 新增：Observation Masking 配置 ===
  // 随 max_context_tokens > 0 生效；false 时完全跳过 Stage 1，退化为既有行为。
  bool enable_observation_masking = true;

  // 倒序绝对保护的最近工具输出 Token 预算（默认 32000）。
  long long protect_recent_tool_tokens = 32000;

  // 无条件保护的最近工具批次数量（一个携带 tool_calls 的 assistant 消息及其紧随的
  // tool 结果为一个批次，默认 2），确保当前/上一步刚执行的工具结果绝不被误遮罩。
  std::size_t protect_recent_tool_batches = 2;

  // 保护区外可回收旧工具输出（含可折叠重复只读输出）累计达到该最小收益阈值时
  // 才触发一次性批量遮罩（默认 16000），避免小碎步频繁破坏 Prefix KV Cache。
  long long min_tool_prune_tokens = 16000;

  // 单条 tool 消息 content 字节长度低于该阈值时保持原样，仅遮罩大块载荷（默认 512）。
  std::size_t min_maskable_tool_chars = 512;

  // 可选：允许执行“重复只读覆盖折叠”的工具名白名单。
  // 为空时启用内置只读工具判定规则（见 §3.2.3）；非空时仅对列表中的工具名生效。
  std::vector<std::string> deduplicatable_read_tools;
};
```

在 `CompactionResult` 中追加可观测性指标：

```cpp
struct CompactionResult {
  bool compacted = false;
  long long estimated_tokens_before = 0;
  long long estimated_tokens_after = 0;
  std::size_t compacted_message_count = 0;
  std::size_t preserved_recent_turns = 0;
  std::size_t masked_tool_messages = 0;
  long long masked_tokens_saved = 0;
  std::string archive_ref;
  std::vector<nlohmann::json> archived_messages;
  std::vector<nlohmann::json> messages;
};
```

### 3.2 两阶段压缩流程与算法细节（`agentflow/inference/openai/context_compactor.cc`）

```mermaid
flowchart TD
    A["CompactContext(messages, config, ...)"] --> B{"effective_tokens >= SoftCompactionThreshold?"}
    B -- 否 --> Z0["零字节改动返回 compacted=false\n(100% Append-Only 保护 KV Cache)"]
    B -- 是 --> C["剥离首条 system，拷贝 body\n执行 RepairToolCallPairing(&body)"]
    C --> D{"enable_observation_masking == true?"}
    D -- 否 --> S2Check
    D -- 是 --> S1Plan["Stage 1 规划：\n1. 构建 tool_call_id -> ToolCallMeta 映射与批次列表\n2. 倒序划定保护窗口 (batches + token budget)\n3. 识别重复只读覆盖候选 (优先)\n4. 识别保护窗口外陈旧大块 tool 候选\n5. 计算总可回收 Token 收益 total_savings"]
    S1Plan --> S1Gate{"total_savings >= min_tool_prune_tokens\n且候选数 > 0?"}
    S1Gate -- 否 --> S2Check
    S1Gate -- 是 --> S1Apply["原地替换候选 tool 消息的 content 为单行占位符\n记录 masked_tool_messages & masked_tokens_saved"]
    S1Apply --> S2Check{"Stage 2 触发判定：\neffective_after_s1 >= threshold\n且 turn_starts.size() > keep_recent_turns?"}
    S2Check -- 是 --> S2Run["Stage 2 Turn 级 History Digest 宏压缩\n(archive_cb 接收未遮罩原始 archived 切片)\nValidateForkableHistory 校验"]
    S2Run --> Done["返回 compacted=true\n(含 Stage 1 + Stage 2 合并指标)"]
    S2Check -- 否 --> S1Applied{"Stage 1 是否实际修改?"}
    S1Applied -- 否 --> Z0
    S1Applied -- 是 --> V1["ValidateForkableHistory(body)"]
    V1 --> Done1["返回 compacted=true\ncompacted_message_count=0\npreserved_recent_turns=turn_starts.size()"]
```

#### 3.2.1 工具批次识别与元信息关联

在 `body[scan_start .. body.size())` 上顺序扫描：
- 每遇到一条携带非空 `tool_calls` 数组的 `role == "assistant"` 消息，分配递增的 `batch_id`；解析其 `tool_calls` 数组中每个调用的 `id`、`function.name`、`function.arguments`，记录映射 `call_id -> ToolCallMeta{tool_name, canonical_args, batch_id}`。
- 紧随其后的连续 `role == "tool"` 消息按 `tool_call_id` 关联到对应 `ToolCallMeta`（若未命中则 `tool_name = "unknown"`，不参与重复只读折叠，仍可参与保护区外常规遮罩）。
- **幂等性识别**：定义固定前缀常量：
  - `kMaskedToolPrefix = "[Tool Output Masked"`
  - `kSupersededToolPrefix = "[Superseded by newer identical tool read"`
  - 若 `tool` 消息的 `content` 不是字符串，或已以任一前缀开头，直接标记为 `already_masked` 并跳过，确保多次触发压缩时不会重复遮罩或重复计入收益。

#### 3.2.2 倒序保护窗口判定

从最后一个工具批次向最早批次倒序扫描：
1. **最近批次无条件保护**：若批次距末尾的序号 `< config.protect_recent_tool_batches`（即最近的 `protect_recent_tool_batches` 个工具批次），该批次内所有 `tool` 消息均标记为 `protected = true`，并将其 `EstimateMessageTokens(msg)` 累加到 `protected_tokens`。
2. **Token 预算保护**：继续向前扫描更早的批次（批次内从后向前扫描每条 `tool` 消息）：
   - 若 `protected_tokens + msg_tokens <= config.protect_recent_tool_tokens`，则标记 `protected = true` 并累加 `protected_tokens += msg_tokens`；
   - 否则标记 `protected = false`（进入可遮罩候选区），并停止后续更早消息的预算保护（防止单条超大旧结果之后的小结果又被重新保护，保证前缀裁剪边界单调连续，最大化后续 Prefix KV Cache 复用）。

#### 3.2.3 重复只读覆盖折叠（优先于常规遮罩）

- **只读工具判定（`IsDeduplicatableReadTool(tool_name, config)`）**：
  - 若 `config.deduplicatable_read_tools` 非空：精确匹配列表元素。
  - 若为空：使用内置只读白名单（精确匹配 `read`、`read_file`、`view_file`、`open_file`、`load_file`、`read_skill`、`load_skill`、`list_dir`、`list_files`、`glob`、`grep`、`grep_search`、`find_by_name`、`search_files`，或前缀匹配 `read_`、`view_`、`list_`、`get_`）。写/执行类工具（如 `write_*`、`edit_*`、`run_*`、`bash`、`exec_*`、`delete_*`）绝不参与重复覆盖折叠。
- **入参规范化（`CanonicalizeArguments(args_raw)`）**：
  - 使用 `nlohmann::json::parse(args_raw, nullptr, false)` 解析；若为有效 JSON，利用 `nlohmann::json` 对象键默认按字典序排列的特性直接 `dump()` 得到与键序/空白无关的规范串；若非合法 JSON，则退化为 `CollapseWhitespace(args_raw)`。
- **错误输出判定（`IsToolErrorContent(content)`）**：
  - 若 `content` 可解析为 JSON 对象，检查是否存在非空 `"error"` 字段、`"is_error": true`、`"ok": false`、`"success": false` 或非零整数 `"exit_code"`/`"returncode"`；
  - 否则检查首条非空行（忽略大小写）是否以 `error:`、`fatal:`、`exception:`、`traceback` 开头。
- **覆盖判定**：
  - 在 `body` 中从后向前遍历所有具备有效 `tool_name`（满足 `IsDeduplicatableReadTool`）且 `content.is_string()`、未已遮罩、且 `!IsToolErrorContent(content)` 的 `tool` 消息；
  - 以 `(tool_name, canonical_args)` 为 key 记录最新一次成功调用的 `latest_call_id`；
  - 当更早位置出现相同 key 的旧成功调用、且该旧调用 `content.size() >= config.min_maskable_tool_chars` 时，即使该旧调用位于 `protect_recent_tool_tokens` 窗口内，也将其优先标记为 **Superseded 候选**（因为更新的完整同参成功结果仍原样保留在上下文更靠后位置，折叠旧副本零信息损失）。

#### 3.2.4 占位符格式与最小收益门控

- **Superseded 占位符**（单行）：
  ```text
  [Superseded by newer identical tool read | tool=<tool_name> | call_id=<call_id> | superseded_by=<newer_call_id> | orig_chars=<N>]
  ```
- **常规遮罩占位符**（单行）：
  ```text
  [Tool Output Masked | tool=<tool_name> | call_id=<call_id> | orig_chars=<N> | status=<ok|error> | summary="<first_line_snippet>"]
  ```
  - `first_line_snippet`：提取原内容首个非空行，经 `CollapseWhitespace` 并以 `observability::TruncateUtf8(line, std::min<std::size_t>(config.max_snippet_chars == 0 ? 160 : config.max_snippet_chars, 160))` 截断，并将内部双引号 `"` 替换为 `'` 以保持结构清晰；保证 UTF-8 合法且单行紧凑。
- **单条净收益校验**：仅当候选替换后 `EstimateMessageTokens(masked_msg) < EstimateMessageTokens(orig_msg)` 时计入候选集，防止极端短内容被替换后反而变长。
- **批量门控（KV-Cache 阶梯阀）**：
  - 累加所有候选的 `delta = orig_tokens - masked_tokens` 得到 `total_reclaimable_tokens`；
  - 仅当 `total_reclaimable_tokens >= config.min_tool_prune_tokens`（若配置 `<= 0` 则视为 `1`）时，一次性应用全部候选替换，设置 `masked_tool_messages` 与 `masked_tokens_saved = total_reclaimable_tokens`；否则 Stage 1 不修改 `body` 的任何字节。

#### 3.2.5 Stage 1 与 Stage 2 协同逻辑

- **Stage 2 重评估水位**：
  - 若 Stage 1 未触发（`masked_tokens_saved == 0`），沿用原 `effective_tokens` 进入 Stage 2 判定（与既有行为 100% 一致）。
  - 若 Stage 1 已触发（`masked_tokens_saved > 0`），重新估算遮罩后历史 Token 数 `estimated_after_s1 = (has_system ? EstimateMessageTokens(messages[0]) : 0) + EstimateHistoryTokens(body)`；若调用方提供了 `observed_prompt_tokens`，则按已节省量扣减：`adjusted_observed = std::max<long long>(0, *observed_prompt_tokens - masked_tokens_saved)`，取 `effective_after_s1 = std::max(estimated_after_s1, adjusted_observed)`。
  - 若 `ShouldTriggerSoftCompaction(effective_after_s1, config)` 为 `false` 或 `turn_starts.size() <= config.keep_recent_turns`：
    - 校验 `ValidateForkableHistory(body)`（失败则返回错误状态）；
    - 组装 `[system?, body...]`，返回 `compacted = true`、`compacted_message_count = 0`、`preserved_recent_turns = turn_starts.size()`、`masked_tool_messages`、`masked_tokens_saved`、`estimated_tokens_after = EstimateHistoryTokens(result.messages)`。
  - 若仍超阈值且 `turn_starts.size() > config.keep_recent_turns`：
    - 进入既有 Stage 2 Turn 级切分与 `History Digest` 压缩；
    - `archive_cb` 与 `result.archived_messages` 使用**遮罩前**的原始（已修复配对的）`archived` 切片，确保持久化归档保留完整原始工具载荷供按需检索；
    - `recent` 切片使用 Stage 1 遮罩后的 `body[split_index .. end)`，同时在结果中保留 `masked_tool_messages` 与 `masked_tokens_saved`。

### 3.3 `OpenAiChatBackend` 日志透传（`agentflow/inference/openai/openai_chat_backend.cc`）

在 `OpenAiConversation::SendAsync` 的 `llm.context_compacted` 日志 `compact_fields` 中新增两个字段：

```cpp
json compact_fields = {
    {"estimated_tokens_before", compacted->estimated_tokens_before},
    {"estimated_tokens_after", compacted->estimated_tokens_after},
    {"compacted_messages", compacted->compacted_message_count},
    {"preserved_recent_turns", compacted->preserved_recent_turns},
    {"masked_tool_messages", compacted->masked_tool_messages},
    {"masked_tokens_saved", compacted->masked_tokens_saved},
};
```

当仅触发 Stage 1 Observation Masking 时，`compacted->compacted == true`，`messages_` 同步更新、`last_prompt_tokens_` 归零等待下一次服务端实测值回填，并输出 `llm.context_compacted` 事件，便于线上统计裁剪收益与 KV Cache 重建频次。

---

## 4. 实施计划（分步清单）

| 步骤 | 改动文件 | 改动内容 | 依赖 |
| :--- | :--- | :--- | :--- |
| Step 1 | `agentflow/inference/openai/context_compactor.h` | 在 `ContextCompactionConfig` 中新增 `enable_observation_masking`、`protect_recent_tool_tokens`、`protect_recent_tool_batches`、`min_tool_prune_tokens`、`min_maskable_tool_chars`、`deduplicatable_read_tools`；在 `CompactionResult` 中新增 `masked_tool_messages`、`masked_tokens_saved`；更新头文件注释。 | 无 |
| Step 2 | `agentflow/inference/openai/context_compactor.cc` | 实现 `CanonicalizeArguments`、`IsToolErrorContent`、`IsDeduplicatableReadTool`、`FormatMaskedToolPlaceholder`、`FormatSupersededToolPlaceholder` 与 `ApplyObservationMasking`；在 `CompactContext` 中串联 Stage 1（阶梯式遮罩 + 重复只读折叠）与 Stage 2（既有 Turn 级 History Digest 宏压缩），保证归档无损、幂等与 `ValidateForkableHistory` 约束。 | Step 1 |
| Step 3 | `agentflow/inference/openai/openai_chat_backend.cc` | 在 `llm.context_compacted` 结构化日志中透传 `masked_tool_messages` 与 `masked_tokens_saved`。 | Step 1, Step 2 |
| Step 4 | `tests/unit/inference/openai/context_compactor_test.cc`<br>`tests/unit/inference/openai/openai_chat_backend_test.cc` | 补充全面单测覆盖全部验收场景（详见 §5）。 | Step 2, Step 3 |
| Step 5 | CI 容器与 Forgejo CI 验证 | 遵守宿主禁编红线：执行 `git diff --check`，通过 `bash deploy/ci/reproduce.sh all`（受限容器）及推送双远端（`origin` → `forgejo`）触发 Forgejo CI 验证 `//agentflow/...` 构建与 `//tests/unit/...` 全量单测。 | Step 4 |

---

## 5. 测试与验收标准

### 5.1 `context_compactor_test.cc` 新增用例

1. **`BelowSoftThresholdKeepsLargeToolOutputsByteIdentical`**：未达软水位时，即便存在大量重复读取与大块工具输出，`compacted == false`、`masked_tool_messages == 0`、`messages` 与输入字节级一致（KV Cache 安全）。
2. **`SingleTurnLongToolLoopMasksStaleOutputsOutsideProtectionWindow`**：单 Turn 内连续 16 步大输出 Tool Loop（`turn_starts.size() == 1 <= keep_recent_turns`），越过软水位且可回收量 `>= min_tool_prune_tokens` 时：
   - 保护窗口外的旧大块 `tool` 输出被批量替换为 `[Tool Output Masked | ...]` 单行占位符（含工具名、`call_id`、`orig_chars`、`status`、首行摘要）；
   - 最近 `protect_recent_tool_batches` 批次与 `protect_recent_tool_tokens` 内的工具结果保持原样；
   - 短于 `min_maskable_tool_chars` 的工具输出保持原样；
   - `ValidateForkableHistory` 校验通过，且再次以相同消息调用 `CompactContext` 保持幂等（不重复遮罩）。
3. **`BatchPruneMinimumThresholdPreventsFrequentCacheInvalidation`**：越过软水位但保护区外可回收 Token 小于 `min_tool_prune_tokens` 且 `turn_starts.size() <= keep_recent_turns` 时，不触发零碎遮罩，`compacted == false` 且 `messages` 零改动。
4. **`DuplicateReadToolCallsFoldOlderSuccessfulResultsFirst`**：同一历史中对相同只读工具（如 `read_file`）传入键序不同但语义等价的 JSON 参数（如 `{"path":"SKILL.md","start":1}` 与 `{"start":1,"path":"SKILL.md"}`）：
   - 旧成功调用被优先折叠为 `[Superseded by newer identical tool read | ...]`，并指向较新的 `tool_call_id`；
   - 若较新调用返回错误（如 `{"error":"permission denied"}`），不覆盖旧成功结果；
   - 非只读工具（如 `run_command`）同参调用不被误折叠为 Superseded。
5. **`TwoStageCompactionMasksThenFallsBackToTurnDigestWhenStillOverThreshold`**：执行完 Stage 1 Observation Masking 后估算 Token 仍高于软阈值，且 `turn_starts.size() > keep_recent_turns` 时，自动继续触发 Stage 2 老 Turn `History Digest` 压缩；验证 `masked_tool_messages > 0`、`compacted_message_count > 0`、`archived_messages` 保留原始未遮罩内容、`system` 消息字节级不变、`ValidateForkableHistory` 通过。
6. **`DisableObservationMaskingRestoresLegacyTurnOnlyBehavior`**：`enable_observation_masking = false` 时跳过 Stage 1，单 Turn 长 Tool Loop 不执行遮罩。

### 5.2 `openai_chat_backend_test.cc` 新增用例

1. **`ObservationMaskingInSingleTurnToolLoopEmitsMetricsAndPreservesPrefix`**：构造单 Turn 多步 Tool Loop 会话，触发 Stage 1 Observation Masking 后：
   - 下一次发出的 HTTP 请求中，首条 `system` 消息字节级不变，旧 `tool` 输出已变为占位符，最近工具结果原样保留；
   - `ExportHistory()` 通过 `ValidateForkableHistory` 校验；
   - `llm.context_compacted` 结构化日志包含 `masked_tool_messages > 0` 与 `masked_tokens_saved > 0` 字段。

### 5.3 验证命令（禁止宿主机直接编译）

- 静态空白/补丁检查：`git diff --check`
- 受限容器全量复现：`bash deploy/ci/reproduce.sh all`
- Forgejo CI 门禁：`deploy/ci/checks.sh all`（包含 `bazel build //agentflow/...` 与 `bazel test //tests/unit/...`，重点关注 `//tests/unit/inference/openai:context_compactor_test` 与 `//tests/unit/inference/openai:openai_chat_backend_test`）。
