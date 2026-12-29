# ZEN-18：ContextCompactor 真人用户原话保护预算、机器事件轮次隔离与 MCP 遮罩指针提取 FRD 与实施计划

- **工单**：`ZEN-18`
- **日期**：2026-12-29
- **仓库**：`zen`（C++20 / Bazel）
- **需求类型**：后端推理与上下文管理增强（`agentflow/inference/openai`）
- **`needs_design` 判定**：`false` — 纯 C++ 后端推理上下文压缩库与结构化日志字段扩展，不涉及任何前端页面、UI 组件交互、视觉布局或原型设计；Gate 1 审批通过后直接进入 `04-Dev` 实施。

---

## 1. 背景与问题

在 `ZEN-11`（软水位宏压缩）与 `ZEN-17`（KV-Cache 友好阶梯式 Observation Masking）落地后，对照长任务 Agent 上下文工程实践审视现行 `agentflow/inference/openai/context_compactor.{h,cc}`，仍存在 3 个结构性失忆隐患：

1. **Stage 2 对真人用户原话无差别按 `max_snippet_chars`（240 字节）硬截断**：
   - `BuildStructuredCompactionSummary` 将归档切片中的早期 `role == "user"` 消息统一调用 `Snippet(text, max_snippet_chars)` 折叠空白并截断为 ~240 字节（约 80~100 个汉字）。
   - 文件可以重读、命令可以重跑，但用户在会话早期提出的长需求说明、剧本设定、风格规范与**否定约束**（如“绝对不要白色背景”“不要生成文字字幕”）一旦被截断，没有外部途径可恢复；且多次连续压缩时会继续遗失或无法保真传递。
2. **机器异步完成事件（`async_event`）作为普通 `user` 消息挤占 `keep_recent_turns`**：
   - 下游异步任务回调以无未闭合 `tool_calls` 的 `role == "user"` 消息进入 `CompactContext`，当前 `turn_starts` 扫描将所有 `role == "user" && open_calls.empty()` 等价计入对话轮次。
   - 连续数条机器回调（如渲染完成通知、子任务状态推送）即可把真人用户的全部原始消息挤出 `keep_recent_turns`（默认 `4`）保护窗口并触发截断。
3. **Stage 1 遮罩占位符被 MCP JSON 协议外壳占满且缺少可恢复入参指针**：
   - 现行 `FormatMaskedToolPlaceholder` 直接对原始 `content` 取 `FirstNonEmptyLine` 并硬钳制为 `std::min(max_snippet_chars, 160)` 字节。
   - 面对 FastMCP / MCP `CallToolResult` 嵌套信封（如 `{"content":[{"type":"text","text":"..."}]}` 或 `structuredContent`），前 160 字节几乎全是 JSON 协议外壳，丢失内层真实业务摘要；同时占位符未携带配对 `assistant.tool_calls` 中的关键定位入参（如 `path`、`uri`、`id`），导致模型后续难以判断是否需要按原参重读。
   - 此外，`IsToolErrorContent` 尚未识别 MCP 标准 camelCase 字段 `"isError": true`。
4. **Stage 2 摘要缺少显式省略范围标注（Gap Annotation）**：
   - 现行 `BuildStructuredCompactionSummary` 仅输出 `Compacted Messages: <N>`，未显式说明被省略的消息范围、各角色与工具调用统计以及通过 `Archive Ref` 检索完整原始历史的提示，不利于接手模型感知信息缺口。

---

## 2. 目标、非目标与约束

### 2.1 目标（`zen` 仓库本单交付范围）

1. **向后兼容扩展 `ContextCompactionConfig` 与 `CompactionResult`**（`agentflow/inference/openai/context_compactor.h`）：
   - 新增 `preserve_user_message_tokens`（默认 `16000`）、`synthetic_user_prefixes`（默认空，启用内置机器事件识别规则）、`max_masked_tool_summary_chars`（默认 `240`）；
   - 在 `CompactionResult` 新增可观测性字段 `preserved_user_messages`、`preserved_user_tokens`、`isolated_synthetic_turns`；
   - 保留既有 4 参数 `BuildStructuredCompactionSummary` 重载，新增配置感知重载以支持原话保护预算、机器事件分类与省略范围标注。
2. **Stage 2 真人用户原话免截断保护预算与跨多轮保真传递**（`agentflow/inference/openai/context_compactor.cc`）：
   - 对跌出最近窗口的早期消息，倒序在 `preserve_user_message_tokens` 预算内原样保留真人 `user` 原话（保留换行、标点、否定约束，跳过以往 `[Compacted Conversation Summary]` 与机器事件消息），不经 `max_snippet_chars` 有损截断；
   - 使用字节长度前缀分隔块（`<<<USER_MESSAGE bytes=N>>>`）写入摘要中的 `Preserved User Messages:` 区块，保证任意 UTF-8 内容（含换行与特殊文本）在连续多次压缩中零失真、防注入、不嵌套摘要头。
3. **机器事件轮次隔离（`keep_recent_turns` 优先保护真人用户轮次）**：
   - 识别合成/机器事件 `user` 消息，在 Stage 2 切分时优先按真人用户轮次边界保留最近 `keep_recent_turns` 轮，避免纯机器回调挤出全部真人指令；
   - 保留纯机器事件会话兜底与触及硬上限（`>= max_context_tokens`）时的防死锁溢出回退（此时真人原话仍通过 `Preserved User Messages` 原样保底）。
4. **Stage 1 可恢复压缩占位符增强（MCP JSON 解包 + 关键入参指针 + 配置化摘要上限）**：
   - `FormatMaskedToolPlaceholder` 自动解包 MCP `content[].text` / `structuredContent` 及常见 JSON 包装字段（支持最多 3 层嵌套），提取内层真实首行摘要；
   - 从配对 `assistant.tool_calls` 参数中提取轻量定位指针（`ref=k1=v1,k2=v2`）写入单行占位符；
   - 取消 160 字节硬钳制，改为由 `max_masked_tool_summary_chars` 受控；同步在 `IsToolErrorContent` 补充识别 MCP `"isError": true`。
5. **Stage 2 显式省略范围标注（Gap Annotation）**：
   - 在 `BuildStructuredCompactionSummary` 头部输出 `Omitted Range:` 行，显式标注省略消息区间、角色/工具调用统计及 `Archive Ref` 检索提示。
6. **`OpenAiChatBackend` 日志透传与全面单测验证**：
   - 在 `agentflow/inference/openai/openai_chat_backend.cc` 的 `llm.context_compacted` 日志中透传新增可观测性指标；
   - 在 `tests/unit/inference/openai/context_compactor_test.cc` 与 `tests/unit/inference/openai/openai_chat_backend_test.cc` 补齐全部场景单测。

### 2.2 非目标（Non-Goals）

- 不修改 `video_maker` 或其他下游仓库的配置注入、异步事件协议或归档检索工具实现（下游可直接使用本单默认值或按需覆盖 `synthetic_user_prefixes` / `preserve_user_message_tokens`）。
- 不引入外部 LLM 摘要调用、不新增第三方库依赖（`MODULE.bazel` 零变更）。
- 不更改 `IConversation` / `IChatBackend` 公共虚接口、OpenAI Wire JSON 消息结构（不注入额外的伪 `role == "user"` 消息节点，保持 `messages[0] == system`、`messages[1] == [Compacted Conversation Summary]`、`messages[2..] == recent` 的结构稳定）。
- 不涉及前端/UI/视觉设计变更。

### 2.3 硬约束

- **宿主编译隔离红线**：严禁在宿主机运行 `bazel`/`cmake`/`g++`/`clang`；所有构建与单测通过受限容器脚本 `bash deploy/ci/reproduce.sh all` 与 Forgejo CI（`deploy/ci/checks.sh`）验证。
- **既有契约零回归**：
  - 首条 `role == "system"` 消息字节级不变；
  - 压缩结果非 system 序列严格满足 `ValidateForkableHistory`；
  - 既有 `context_compactor_test` 与 `openai_chat_backend_test` 全部用例保持通过；
  - 遵守 `.bazelrc` 的 `layering_check` 与 C++20 跨平台标准。

---

## 3. 详细技术设计

### 3.1 公共数据结构与接口扩展（`agentflow/inference/openai/context_compactor.h`）

在 `ContextCompactionConfig` 中向后兼容追加 3 个带默认值的字段：

```cpp
struct ContextCompactionConfig {
  // === 既有字段（保持不变）===
  long long max_context_tokens = 0;
  double soft_threshold_ratio = 0.6;
  std::size_t keep_recent_turns = 4;
  std::size_t max_snippet_chars = 240;
  std::vector<std::string> key_constraints;
  bool enable_observation_masking = true;
  long long protect_recent_tool_tokens = 32000;
  std::size_t protect_recent_tool_batches = 2;
  long long min_tool_prune_tokens = 16000;
  std::size_t min_maskable_tool_chars = 512;
  std::vector<std::string> deduplicatable_read_tools;

  // === ZEN-18 新增 ===
  // Stage 2 倒序原样保留早期真人 `user` 消息的 Token 预算（默认 16000）。
  // 设为 0 时关闭原样保留，退化为既有 max_snippet_chars 截断行为。
  long long preserve_user_message_tokens = 16000;

  // 可选：识别机器/合成 `user` 消息（如异步事件回调）的前缀白名单。
  // 为空时启用内置识别规则（见 §3.2）；非空时仅匹配列表中非空前缀。
  std::vector<std::string> synthetic_user_prefixes;

  // Stage 1 遮罩占位符内层摘要的最大 UTF-8 字节数（默认 240）。
  // 设为 0 时回退至 max_snippet_chars（若两者均为 0 则使用 240 兜底上限）。
  std::size_t max_masked_tool_summary_chars = 240;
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
  std::size_t preserved_user_messages = 0;
  long long preserved_user_tokens = 0;
  std::size_t isolated_synthetic_turns = 0;
  std::string archive_ref;
  std::vector<nlohmann::json> archived_messages;
  std::vector<nlohmann::json> messages;
};
```

在 `BuildStructuredCompactionSummary` 中保留既有 4 参数签名并新增配置感知重载：

```cpp
// 既有签名（保持向后兼容，内部委托配置感知重载）
std::string BuildStructuredCompactionSummary(
    const std::vector<nlohmann::json>& compacted_messages,
    const std::vector<std::string>& key_constraints,
    std::string_view archive_ref = {}, std::size_t max_snippet_chars = 240);

// 配置感知变体：支持真人原话保护预算、机器事件过滤与省略范围标注（避免与 4 参数重载 `{}` 二义性）
std::string BuildStructuredCompactionSummaryWithConfig(
    const std::vector<nlohmann::json>& compacted_messages,
    const ContextCompactionConfig& config,
    std::string_view archive_ref = {},
    std::size_t omitted_start_index = 0,
    std::size_t omitted_end_index = 0);
```

### 3.2 机器事件识别与轮次隔离算法（`agentflow/inference/openai/context_compactor.cc`）

#### 3.2.1 `IsSyntheticUserMessage(const json& message, const ContextCompactionConfig& config)`

- 仅对 `RoleOf(message) == "user"` 且 `!IsCompactionSummaryMessage(message)` 的消息生效。
- 提取可读文本 `text = ExtractReadableContent(message)` 并去除前导 ASCII 空白得到 `trimmed`。
- 若 `!config.synthetic_user_prefixes.empty()`：
  - 当 `trimmed` 以列表中任意非空前缀开头（精确前缀匹配）时返回 `true`，否则返回 `false`。
- 若 `config.synthetic_user_prefixes.empty()`（默认内置规则）：
  1. 大小写不敏感前缀匹配：`[async_event`、`[async event`、`[system_event`、`[system event`、`<async_event`、`<system_event`、`async_event:`；
  2. JSON 对象结构识别：若 `trimmed` 以 `{` 开头且可解析为 JSON 对象，检查 `"type"` 或 `"event_type"` 字符串字段（转小写后）是否为 `"async_event"` 或 `"system_event"`。

#### 3.2.2 Stage 2 真人轮次优先切分逻辑

```mermaid
flowchart TD
    A["扫描 body[scan_start..] 收集安全轮次边界\nTurnBoundary{msg_index, is_human}"] --> B["分离 human_boundaries\n统计 isolated_synthetic_turns"]
    B --> C{"keep_recent_turns == 0?"}
    C -- 是 --> S0["split_index = body.size()\npreserved_turns = 0"]
    C -- 否 --> D{"human_boundaries.size() > k?"}
    D -- 是 --> S1["split_index = human_boundaries[size - k].msg_index\n保留最近 k 轮真人对话及后续事件"]
    D -- 否 --> E{"!human_boundaries.empty() 且\nhuman_boundaries[0].msg_index > scan_start?"}
    E -- 是 --> S2["split_index = human_boundaries[0].msg_index\n压缩首个真人轮次之前的机器事件"]
    E -- 否 --> F{"human_boundaries.empty() 且\nturn_boundaries.size() > k?"}
    F -- 是 --> S3["纯机器事件会话兜底:\nsplit_index = turn_boundaries[size - k].msg_index"]
    F -- 否 --> G{"触及硬上限\neffective_after_stage1 >= max_context_tokens\n且 turn_boundaries.size() > k?"}
    G -- 是 --> S4["防死锁安全阀:\nsplit_index = turn_boundaries[size - k].msg_index\n(真人原话由 Preserved User Messages 原样保底)"]
    G -- 否 --> S5["不驱逐真人轮次\n返回 finalize_stage1_only()"]
```

关键保证：
- 在常规软水位区间（`soft_threshold <= effective_after_stage1 < max_context_tokens`），连续追加任意数量 `async_event` 回调**绝不会**把真人轮次挤出 `keep_recent_turns` 保护窗口；
- 即使在极端纯异步长流触及 `max_context_tokens` 硬上限时，安全阀允许按总轮次切分防 OOM，同时归档的真人指令仍由 `preserve_user_message_tokens` 预算原样保留在摘要中。

### 3.3 Stage 2 真人原话保护预算与显式省略范围标注

#### 3.3.1 摘要格式与防注入多轮保真编码

```text
[Compacted Conversation Summary]
Compacted Messages: 6
Omitted Range: messages [1..7) omitted (human_user=2, synthetic_events=1, assistant=2, tool_calls=1, tool_results=1); retrieve full raw history via Archive Ref if exact details are needed.
Archive Ref: archive://session-42/chunk-1
Key Constraints:
- Never run bazel on host
Preserved User Messages:
<<<USER_MESSAGE bytes=42>>>
请帮我生成一个30秒暗黑风格短片：
1. 绝对不要使用白色背景
<<<END_USER_MESSAGE>>>
History Digest:
- User: [preserved verbatim above]
- Event: [async_event] render job 1 finished
- Assistant: ...
- ToolCall(read_file): ...
- ToolResult[call_old]: ...
```

设计要点：
1. **向后兼容既有行格式**：`[Compacted Conversation Summary]`、`Compacted Messages: <N>`、`Archive Ref: <ref>`、`Key Constraints:`、`History Digest:` 全部保留原有前缀，不破坏既有测试与调用方解析。
2. **省略范围标注（Gap Annotation）**：
   - `CompactContext` 传入 `omitted_start_index = body_start`（有 `system` 时为 `1`，无 `system` 时为 `0`）与 `omitted_end_index = body_start + split_index`（半开区间 `[start..end)`）；直接调用 `BuildStructuredCompactionSummary` 且未指定区间时默认 `[0..compacted_messages.size())`。
   - 统计 `human_user`（归档中非摘要、非机器事件的真人消息数）、`synthetic_events`、`assistant`、`tool_calls`、`tool_results`。
   - 当 `archive_ref` 非空时追加 `retrieve full raw history via Archive Ref if exact details are needed.`，为空时追加 `earlier details are omitted from active context.`。
3. **倒序 Token 预算与跨多轮保真**：
   - 若 `compacted_messages` 包含前序 `[Compacted Conversation Summary]`，首先解析其 `Preserved User Messages:` 中的 `<<<USER_MESSAGE bytes=N>>>\n<exact N bytes>\n<<<END_USER_MESSAGE>>>` 块得到历史保真原话列表 `prior_preserved`，并严格从 `Preserved User Messages:` 区块**之后**定位 `\nHistory Digest:\n` 提取 `prior_digest`（彻底免疫用户原话中包含 `\nHistory Digest:\n` 或 `<<<END_USER_MESSAGE>>>` 的边界情况）。
   - 将 `prior_preserved` 与本轮新归档的真人 `user` 消息原文按时间顺序合并为候选列表 `candidates`。
   - 当 `config.preserve_user_message_tokens > 0` 时，**倒序（从最新到最旧）**遍历 `candidates`：
     - 计算单条估算 Token `t = EstimateTextTokens(text)`；
     - 若 `used_tokens + t <= config.preserve_user_message_tokens`，标记该条为原样保留并累加 `used_tokens += t`；
     - 若单条超出剩余预算，跳过该条（不中断扫描，确保更早期简短的否定约束仍有机会落入剩余预算），并在 `History Digest:` 中回退为 `- User: <Snippet(text, config.max_snippet_chars)>`。
   - 按原时间顺序输出所有命中的原话至 `Preserved User Messages:`；对已原样保留的本轮真人消息，在 `History Digest:` 中仅输出 `- User: [preserved verbatim above]` 以维持时间线且避免双倍 Token 占用。
   - 当 `config.preserve_user_message_tokens <= 0` 时，不输出 `Preserved User Messages:` 区块，完全回退至既有 `- User: <Snippet(...)>` 截断行为。
   - 机器事件消息（`IsSyntheticUserMessage == true`）不进入 `Preserved User Messages:`，在 `History Digest:` 中记录为 `- Event: <Snippet(text, config.max_snippet_chars)>`。

### 3.4 Stage 1 MCP JSON 信封解包与可恢复入参指针提取

#### 3.4.1 `IsToolErrorContent` 补充 MCP `isError` 识别

在 JSON 对象分支中增加：
```cpp
if (parsed.contains("isError") && parsed["isError"].is_boolean() &&
    parsed["isError"].get<bool>()) {
  return true;
}
```

#### 3.4.2 `ExtractToolOutputSummaryText(std::string_view orig_content, bool is_error, int depth = 0)`

最大递归深度 `kMaxUnwrapDepth = 3`，防止恶意深度嵌套：
1. 去除首尾 ASCII 空白；为空则返回空。
2. 若以 `{` 开头且 `depth < kMaxUnwrapDepth`，尝试 `json::parse(trimmed, nullptr, false)`：
   - 若解析为 JSON 对象：
     - **错误优先（`is_error == true`）**：依次检查 `"error"`（字符串或含 `"message"` 字符串的对象）、`"stderr"`、`"message"`，命中非空字符串则递归解包。
     - **MCP `content` 数组**：若 `parsed["content"]` 为数组，查找首个 `type == "text"`（或含非空字符串 `"text"`）的项，提取 `"text"` 递归解包（支持 FastMCP 返回的 `{"content":[{"type":"text","text":"{\"status\":\"ok\",\"summary\":\"...\"}"}]}` 双层信封）。
     - **MCP `structuredContent`**：若存在 `"structuredContent"`：
       - 字符串则递归解包；
       - 对象则依次提取优先摘要字段（`"summary"`, `"message"`, `"text"`, `"output"`, `"result"`, `"stdout"`, `"stderr"`, `"error"`, `"status"`, `"title"`），均未命中时提取前 3 个标量键值拼接为 `k1=v1, k2=v2`。
     - **通用 JSON 工具包装字段**：依次检查 `"summary"`, `"message"`, `"error"`, `"text"`, `"stdout"`, `"stderr"`, `"output"`, `"result"`, `"content"`（字符串）, `"data"`（字符串或含上述优先字段的对象），命中非空字符串则递归解包。
3. 对非 JSON 文本或解包后的最终文本，返回 `FirstNonEmptyLine(text)`。

#### 3.4.3 `ExtractToolArgPointers(std::string_view canonical_args, std::size_t max_chars = 96)`

从配对 `assistant.tool_calls[].function.arguments` 解析 JSON 对象，按优先级查找定位指针键：
- 路径/文件：`path`, `file_path`, `filepath`, `file`, `target_file`, `dir`, `directory`, `cwd`
- 资源/链接：`uri`, `url`, `endpoint`, `resource`
- 业务标识/动作：`id`, `task_id`, `job_id`, `shot_id`, `scene_id`, `asset_id`, `session_id`, `issue_id`, `name`, `key`, `target`, `query`, `pattern`, `command`, `cmd`

提取最多 3 个非空标量值（字符串/整数/布尔），单值截断至 48 字节、空白折叠并将 `"` 替换为 `'`，拼接为 `k1=v1,k2=v2`，总长截断至 96 字节。

#### 3.4.4 增强后的单行占位符格式

- `FormatMaskedToolPlaceholder`：
  - 摘要上限 `summary_limit`：`config.max_masked_tool_summary_chars > 0 ? config.max_masked_tool_summary_chars : (config.max_snippet_chars > 0 ? config.max_snippet_chars : 240)`（不再硬钳制 160 字节）。
  - 输出格式（存在 `ref` 时包含 `| ref=...`，保证严格单行无 `\n`）：
    ```text
    [Tool Output Masked | tool=<tool_name> | call_id=<call_id> | ref=<pointers> | orig_chars=<N> | status=<ok|error> | summary="<unwrapped_summary>"]
    ```
- `FormatSupersededToolPlaceholder`：
  - 同步在存在 `ref` 时附带 `| ref=<pointers>`，便于接手模型直接确认被覆盖的读取目标：
    ```text
    [Superseded by newer identical tool read | tool=<tool_name> | call_id=<call_id> | ref=<pointers> | superseded_by=<newer_id> | orig_chars=<N>]
    ```

### 3.5 `OpenAiChatBackend` 日志透传（`agentflow/inference/openai/openai_chat_backend.cc`）

在 `llm.context_compacted` 结构化日志 `compact_fields` 中追加：
```cpp
{"preserved_user_messages", compacted->preserved_user_messages},
{"preserved_user_tokens", compacted->preserved_user_tokens},
{"isolated_synthetic_turns", compacted->isolated_synthetic_turns},
```

---

## 4. 实施计划（分步清单）

| 步骤 | 改动文件 | 改动内容 | 依赖 |
| :--- | :--- | :--- | :--- |
| Step 1 | `agentflow/inference/openai/context_compactor.h` | 在 `ContextCompactionConfig` 新增 `preserve_user_message_tokens`、`synthetic_user_prefixes`、`max_masked_tool_summary_chars`；在 `CompactionResult` 新增 `preserved_user_messages`、`preserved_user_tokens`、`isolated_synthetic_turns`；新增配置感知 `BuildStructuredCompactionSummary` 重载声明。 | 无 |
| Step 2 | `agentflow/inference/openai/context_compactor.cc` | 实现 `IsSyntheticUserMessage`、真人轮次优先 `keep_recent_turns` 切分与硬上限安全阀、长度前缀 `Preserved User Messages` 倒序预算编解码、Gap Annotation `Omitted Range` 统计输出、MCP JSON 信封递归解包与 `isError` 识别、`ExtractToolArgPointers` 入参指针提取以及配置化 `max_masked_tool_summary_chars`。 | Step 1 |
| Step 3 | `agentflow/inference/openai/openai_chat_backend.cc` | 在 `llm.context_compacted` 结构化日志中透传 `preserved_user_messages`、`preserved_user_tokens`、`isolated_synthetic_turns`。 | Step 1, Step 2 |
| Step 4 | `tests/unit/inference/openai/context_compactor_test.cc`<br>`tests/unit/inference/openai/openai_chat_backend_test.cc` | 新增覆盖全部验收标准的单元测试用例（详见 §5）。 | Step 2, Step 3 |
| Step 5 | 静态检查与容器/CI 全量验证 | 遵守宿主禁编红线：运行 `git diff --check`，通过 `bash deploy/ci/reproduce.sh all`（受限容器）及双远端推送（`origin` → `forgejo`）触发 Forgejo CI 验证 `//agentflow/...` 与 `//tests/unit/...` 全量通过。 | Step 4 |

---

## 5. 测试与验收标准

### 5.1 `tests/unit/inference/openai/context_compactor_test.cc` 新增用例

1. **`PreservesLongHumanConstraintsVerbatimAcrossMultipleCompactions`**：
   - 构造包含多行长需求、剧本设定与否定约束（> 600 字节，含中文与换行，且故意包含 `\nHistory Digest:\n` 与 `<<<END_USER_MESSAGE>>>` 字面量以测试防注入）的早期真人 `user` 消息；
   - 连续触发 2~3 次 Stage 2 压缩；
   - 验证：原话全文跨多轮压缩 100% 字节级保真留存在摘要中、不出现嵌套 `- User: [Compacted Conversation Summary]`、首条 `system` 字节级不变、`ValidateForkableHistory` 通过、`preserved_user_messages > 0` 与 `preserved_user_tokens > 0`；
   - 验证：当单条超大消息超过 `preserve_user_message_tokens` 时回退截断，而较早的简短否定约束仍在剩余预算内保真留存；当 `preserve_user_message_tokens == 0` 时退化为传统截断。
2. **`SyntheticAsyncEventsDoNotEvictHumanTurnsFromRecentWindow`**：
   - 构造 2 轮真人对话（含关键否定约束）后紧跟 5 条 `[async_event]` / JSON `{"type":"async_event",...}` 机器事件回调，`keep_recent_turns = 2`；
   - 在软水位下触发 `CompactContext`，验证真人对话未被机器事件挤出 `recent` 窗口、`isolated_synthetic_turns == 5`；
   - 再追加第 3 轮真人对话后触发 Stage 2 压缩，验证最近 2 轮真人对话留在 `recent`，被归档的第 1 轮真人原话进入 `Preserved User Messages` 原样保留，被归档的机器事件在 `History Digest` 中以 `- Event:` 截断记录且不占用 `preserve_user_message_tokens`；
   - 验证自定义 `synthetic_user_prefixes` 覆盖默认规则与硬上限（`>= max_context_tokens`）安全阀防死锁行为。
3. **`MaskedToolPlaceholderUnwrapsMcpJsonEnvelopeAndExtractsArgPointers`**：
   - 构造 FastMCP 双层嵌套信封 `{"content":[{"type":"text","text":"..."}]}`、`structuredContent` 信封及 `"isError": true` 错误信封，配对 `tool_calls` 携带 `path`、`uri`、`shot_id` 等参数；
   - 验证遮罩占位符单行无换行、不包含 JSON 外壳前缀、提取到内层真实业务首行摘要、包含 `ref=path=...,shot_id=...` 定位指针、`isError: true` 正确标注 `status=error`；
   - 验证调大 `max_masked_tool_summary_chars`（如 `320`）时摘要长度突破旧 160 字节硬上限且受配置控制。
4. **`StructuredSummaryIncludesExplicitGapAnnotationAndArchiveHint`**：
   - 验证 Stage 2 摘要包含 `Omitted Range: messages [start..end) omitted (...)`、准确的 `human_user`/`synthetic_events`/`assistant`/`tool_calls`/`tool_results` 计数，以及有/无 `archive_ref` 时的检索提示文本。

### 5.2 `tests/unit/inference/openai/openai_chat_backend_test.cc` 新增用例

1. **`CompactionPreservesHumanInstructionsIsolatesAsyncEventsAndLogsMetrics`**：
   - 端到端通过 `OpenAiConversation` 发送带长中文约束的真人消息 + 多条 `[async_event]` 回调 + MCP JSON 工具输出；
   - 验证发往上游的请求中首条 `system` 字节级不变、真人长约束未丢失、旧 MCP 工具输出占位符含内层摘要与 `ref=` 指针、`ExportHistory()` 通过 `ValidateForkableHistory`、`llm.context_compacted` 日志包含 `preserved_user_messages` / `preserved_user_tokens` / `isolated_synthetic_turns`。

### 5.3 验证命令（禁止宿主机编译）

- 补丁格式检查：`git diff --check`
- 受限容器全量构建与单测：`bash deploy/ci/reproduce.sh all`
- Forgejo CI 门禁：`deploy/ci/checks.sh all`（重点覆盖 `//tests/unit/inference/openai:context_compactor_test` 与 `//tests/unit/inference/openai:openai_chat_backend_test`）
