# ZEN-34：OpenAI `message_map` 支持 `tool` 消息携带 `attached_images` 并输出尾随 `user` `image_ref` 多模态消息 FRD 与实施计划

- **工单**：`ZEN-34`
- **日期**：2027-01-01
- **仓库**：`zen`（C++20 / Bazel）
- **需求类型**：框架层 OpenAI 消息映射、会话多模态链路与上下文压缩兼容（`agentflow/inference/openai`）
- **`needs_design` 判定**：`false` — 纯 C++ 后端消息转换逻辑、会话历史回滚守卫、上下文压缩分类规则与 GTest 单元测试，不涉及任何前端页面、UI 组件交互、视觉布局或原型设计；Gate 1 审批通过后直接进入 `04-Dev` 实施。

---

## 1. 背景与问题

当前 `agentflow/inference/openai` 已具备完整的 `image_ref` → `image_ref_resolver` → `image_url` 多模态链路（含 `CollectImageRefKeys`、`SubstituteImageRefs`、`MarkImageRefsExpired`、会话 20 图上限以及 `ContainsImageUrl` 触发的 `vision_fallback` 模型路由），但该链路目前仅在 `role == "user"` 消息上生效（`ToOpenAiMessages` 仅对 `user` 消息调用 `UserContentWithImages`）。

当 MCP 工具（如只读 `read` 等）需要将素材库或沙箱中的图片透传给 Chat LLM 观察时，OpenAI `/v1/chat/completions` 协议的 `role: "tool"` 消息仅接受纯文本 `content`，不支持直接内嵌 `image_url`；若将 base64 编码进工具文本输出，会严重污染会话历史与 SSE 帧并迅速耗尽上下文预算。

本单在 `agentflow/inference/openai` 中支持 canonical `role: "tool"` 消息携带顶层 `attached_images` 数组，在保持 `assistant.tool_calls` 与 `role: "tool"` 严格配对的前提下，于该批次全部 `role: "tool"` 消息之后追加一条合成 `role: "user"` 消息承载 `image_ref`，全链路零 base64 落盘/传输，完整复用既有 `image_ref_resolver`、`SubstituteImageRefs`、`vision_fallback`、`MarkImageRefsExpired` 与 `CompactContext` 基础设施。

---

## 2. 目标、非目标与约束

### 2.1 目标（本单交付范围）

1. **`agentflow/inference/openai/message_map.cc`（`ToOpenAiMessages`）**：
   - 处理 `role == "tool"` 时，先按既有逻辑输出该批次全部 `{"role": "tool", "tool_call_id": ..., "content": ...}` 消息，严格保证与前序 `assistant.tool_calls` 的紧邻配对。
   - 若 canonical `role: "tool"` 消息包含顶层 `attached_images` 数组（元素形态 `{"key": "<non-empty>", "label": "<optional>"}`，单批最多 4 张，按 `key` 去重保序），在所有 `role: "tool"` 消息**之后**追加一条合成 `role: "user"` 消息，携带对应的 `text` 标签与 `image_ref` 对象。
   - 对 `attached_images` 非法类型、空数组、非对象元素、缺失/空/纯空白 `key` 及非法 `label` 做好静默容错，不抛出异常、不阻塞 `tool` 结果输出。
2. **`agentflow/inference/openai/openai_chat_backend.cc`（`OpenAiConversation`）**：
   - **20 图上限 tool-loop 安全回滚**：当 `SendAsync` 收到带 `attached_images` 的 `role: "tool"` 批次且触发 `CollectImageRefKeys(messages_).size() > 20` 时，仅撤回尾随合成 `user` 图片消息、保留已配对的 `role: "tool"` 消息（不回退到含未配对 `assistant.tool_calls` 的 `previous`），返回 `InvalidArgumentError("too many images in session (max 20)")` 且保持 `ValidateForkableHistory(messages_)` 通过。
   - **`image_ref_resolver` 失败/失效 tool-loop 安全回滚**：同样在 tool-loop 场景下不破坏已配对的 `role: "tool"` 消息，同时对 `missing` 执行 `MarkImageRefsExpired`。
   - **`AppendToolResults` 兼容**：允许 `ToOpenAiMessages` 返回的 `[role=="tool"+, 可选尾随合成 role=="user"(含 image_ref)]` 批次通过校验（同时继续拒绝空批次、纯 `user` 消息或非 `tool` 前缀）。
3. **`agentflow/inference/openai/compaction_common.cc`（`IsSyntheticUserMessage`）**：
   - 在默认内置合成消息前缀表 `kBuiltinPrefixes` 中新增 `"[tool image attachment"`，确保 `CompactContext` 的 `ScanTurnBoundaries` 与 `BuildStructuredCompactionSummaryWithStats` 将尾随工具图片附件消息识别为机器合成消息（`isolated_synthetic_turns`），不计入真实人类轮次 `keep_recent_turns`，避免误压缩真实用户意图。
4. **验证下游链路无回归**：
   - `RepairToolCallPairing`、`DropDanglingToolCalls`、`ValidateForkableHistory`；
   - `CollectImageRefKeys`、`SubstituteImageRefs`、`MarkImageRefsExpired`；
   - `ContainsImageUrl` 触发 `vision_fallback`（含跨模型族 `AdaptToolHistory` 兼容）；
   - `CompactContext`（Stage 1 Observation Masking 与 Stage 2 摘要压缩）。
5. **完备 GTest 单元测试**：
   - `tests/unit/inference/openai/message_map_test.cc`
   - `tests/unit/inference/openai/openai_chat_backend_test.cc`
   - `tests/unit/inference/openai/context_compactor_test.cc`

### 2.2 非目标（Non-Goals）

- 不修改 MCP 工具实现（如上游 `read` 工具如何生成 `attached_images`）、`AgentNode` 工具执行循环或任何下游业务服务（`zen_chat_service` / `zen_mobile`）。
- 不新增图片上传、COS 签名、base64 解码或新的 `IConversation` / `IChatBackend` 公共接口。
- 不修改 `MODULE.bazel` 或引入新第三方依赖。
- 不在 `agentflow/` 框架层硬编码任何下游业务字段名、资源类型或工具名。

### 2.3 硬约束与工程规范

- **宿主编译隔离红线**（`docs/dev-rules/build.md`）：严禁在宿主机执行 `bazel` / `cmake` / `make` / `g++` / `clang`；唯一验证入口为受限容器复现脚本（`bash deploy/ci/reproduce.sh all`）与 Forgejo CI（`deploy/ci/checks.sh`）。
- **C++ 模块粒度与整洁红线**（`docs/dev-rules/cpp-modularity.md`）：
  - `message_map.cc` 当前 544 行，新增 ~35 行后约 580 行（`< 700` 行警戒线）；提取独立静态辅助函数 `BuildToolAttachedImagesMessage`（`< 40` 行），确保 `ToOpenAiMessages` 保持 `< 120` 行。
  - `openai_chat_backend.cc` 当前 666 行，改动控制在 ~20 行内（`< 700` 行警戒线），抽取轻量纯辅助函数避免膨胀 `SendAsync`。
  - 统一复用 `agentflow/core/json_text.h` 单次查找原语（`JsonArrayPtr`、`JsonStringOpt`、`JsonStringView`）与 Abseil 原语（`absl::StripAsciiWhitespace`、`absl::StrCat`），严禁 `contains` + `operator[]` 双重查找或手写空白裁剪循环。
  - 全仓零业务词硬编码；禁止为低频路径增加多余的整树 `std::vector<json>` 深拷贝。

---

## 3. 详细技术设计

### 3.1 Canonical `role: "tool"` 输入契约与转换规则（`message_map.cc`）

#### 输入形态

```json
{
  "role": "tool",
  "content": [
    {"id": "call_1", "name": "read", "response": {"value": "{\"ok\":true}"}},
    {"id": "call_2", "name": "read", "response": {"value": "{\"ok\":true}"}}
  ],
  "attached_images": [
    {"key": "assets/u/img1.png", "label": "frame_01.png"},
    {"key": "assets/u/img2.png"}
  ]
}
```

#### 输出形态

1. 先按现有逻辑为 `content` 中每个有效对象产出一条 `{"role": "tool", "tool_call_id": "<id>", "content": "<value>"}`（缺 `id` 仍立即返回 `absl::InvalidArgumentError`）。
2. 调用内部纯函数 `std::optional<json> BuildToolAttachedImagesMessage(const json& canonical_tool_msg)` 解析顶层 `attached_images`：
   - 定义常量 `constexpr std::size_t kMaxToolAttachedImages = 4;` 与前缀常量 `constexpr std::string_view kToolImageAttachmentPrefix = "[Tool image attachment";`（可在 `message_map.h` 中仅暴露或保持私有约定，不破坏现有公共 API）。
   - `const json* attached = JsonArrayPtr(canonical_tool_msg, "attached_images");` 若为空指针或空数组，返回 `std::nullopt`。
   - 顺序遍历 `*attached`：
     - 非对象元素直接跳过。
     - 通过 `JsonStringOpt(item, "key")` 提取 `key`；若缺失或 `absl::StripAsciiWhitespace(*key).empty()`，直接跳过。
     - 按原始 `*key` 去重保序（因上限仅 4 张，用 `std::vector<std::string_view> seen` 线性去重零堆开销）。
     - 提取可选 `label = JsonStringOpt(item, "label")`，并对其执行 `absl::StripAsciiWhitespace`：
       - 若非空，生成文本片段 `{"type": "text", "text": absl::StrCat("[Tool image attachment: ", clean_label, "]")}`；
       - 若缺失、非字符串或纯空白，生成兜底文本片段 `{"type": "text", "text": "[Tool image attachment]"}`。
     - 紧随其后追加 `{"type": "image_ref", "key": std::string(*key)}`。
     - 一旦收集满 `kMaxToolAttachedImages`（4 张）唯一图片即停止遍历。
   - 若最终 `parts` 非空，返回：
     ```json
     {
       "role": "user",
       "content": [
         {"type": "text", "text": "[Tool image attachment: frame_01.png]"},
         {"type": "image_ref", "key": "assets/u/img1.png"},
         {"type": "text", "text": "[Tool image attachment]"},
         {"type": "image_ref", "key": "assets/u/img2.png"}
       ]
     }
     ```
   - 将该消息 `push_back` 到 `out` 末尾（所有 `role: "tool"` 消息之后）。

#### 与配对及校验函数的交互验证

| 函数 | 交互行为 | 结论 |
| --- | --- | --- |
| `RepairToolCallPairing` | 从 `assistant.tool_calls` 后扫描连续 `role == "tool"` 段，在尾随合成 `user` 消息处自然停止；所有 `tool` 已紧邻 `assistant`，若某个 `tool_call_id` 缺失，占位 `tool` 仍插入在合成 `user` 之前 | 天然兼容，零改动 |
| `DropDanglingToolCalls` | 同样扫描紧邻 `assistant.tool_calls` 的连续 `tool` 段：全部配对时保留全部 `tool` 与尾随合成 `user`；未配对时从 `assistant` 起整段丢弃 | 天然兼容，零改动 |
| `ValidateForkableHistory` | `open_calls` 被前序 `tool` 全部消除后遇到合成 `user` 消息，`open_calls.empty()` 为真 | 天然通过，零改动 |
| `CollectImageRefKeys` | 遍历所有消息数组型 `content` 中的 `image_ref` | 自动收集，去重保序，零改动 |
| `SubstituteImageRefs` | 在 `wire` 副本中将 `image_ref` 替换为 `image_url`，不修改历史 `messages_` | 天然兼容，零改动 |
| `MarkImageRefsExpired` | 将指定 `key` 的 `image_ref` 原地替换为 `{"type": "text", "text": "[图片已失效]"}` | 天然兼容，零改动 |

---

### 3.2 `OpenAiConversation` 会话上限回滚与 `AppendToolResults` 兼容（`openai_chat_backend.cc`）

#### 3.2.1 判定工具批次尾随合成图片消息

新增轻量匿名辅助函数：

```cpp
// Returns true when `incoming` is a tool-result batch with a trailing synthetic
// user message carrying image_ref attachments emitted by ToOpenAiMessages.
bool HasTrailingToolImageAttachment(const std::vector<json>& incoming) {
  if (incoming.size() < 2) return false;
  if (JsonStringView(incoming.front(), "role") != "tool") return false;
  if (JsonStringView(incoming.back(), "role") != "user") return false;
  return !CollectImageRefKeys({incoming.back()}).empty();
}
```

#### 3.2.2 20 图上限与解析失败回滚策略

在 `OpenAiConversation::SendAsync` 中（当前第 120–134 行与第 201–208 行）：

1. 在将 `*incoming` 移入 `messages_` 前，记录：
   ```cpp
   const bool incoming_has_images = !CollectImageRefKeys(*incoming).empty();
   const bool trailing_tool_attachment =
       HasTrailingToolImageAttachment(*incoming);
   ```
2. 执行 `messages_.push_back(...)` 与 `RepairToolCallPairing(&messages_)` 后：
   - **不变式**：当 `trailing_tool_attachment == true` 时，`RepairToolCallPairing` 即使补齐缺失占位 `tool` 消息，也只会插入在 `tool` 段末尾（即尾随合成 `user` 消息之前），因此 `messages_.back()` 必然是该条尾随合成 `user` 消息，且 `messages_[0 .. size-2]` 为严格配对的历史（无额外深拷贝开销）。
3. **20 图上限超限（`CollectImageRefKeys(messages_).size() > 20`）**：
   - 若 `trailing_tool_attachment == true`：`messages_.pop_back();`（仅丢弃导致超限的尾随合成 `user` 图片消息，保留已配对的 `role: "tool"` 消息），返回 `absl::InvalidArgumentError("too many images in session (max 20)")`。
   - 否则（普通 `user` 消息带图超限）：沿用既有 `if (incoming_has_images) messages_ = std::move(previous);`，100% 保持 `SessionImageLimitRejectsTwentyFirstAndRollsBack` 行为。
4. **`image_ref_resolver` 失败或返回 `missing`（第 201–208 行）**：
   - 若 `trailing_tool_attachment == true`：`messages_.pop_back();` 后调用 `MarkImageRefsExpired(&messages_, missing);` 再返回 `fail`。这样既防止解析失败的新图片进入历史、又标记历史中已失效的旧图片，同时绝不把已配对的 `role: "tool"` 消息回滚掉而留下悬空 `assistant.tool_calls`。
   - 否则：沿用既有 `messages_ = std::move(previous); MarkImageRefsExpired(&messages_, missing); co_return fail;`。

#### 3.2.3 `AppendToolResults` 兼容

在 `OpenAiConversation::AppendToolResults`（第 444–456 行）中，校验规则从“所有元素 `role == "tool"`”放宽为：
- `incoming` 非空；
- 若存在尾随合成图片消息（`HasTrailingToolImageAttachment(*incoming)`），检查除末尾外全部元素 `role == "tool"`；
- 否则检查全部元素 `role == "tool"`；
- 继续通过 `ValidateForkableHistory(settled)` 兜底强校验。

#### 3.2.4 `vision_fallback` 与 `AdaptToolHistory` 交互核实

- `ContainsImageUrl(wire_storage)` 遍历所有消息的数组型 `content`，当工具返回的 `attached_images` 经 `SubstituteImageRefs` 替换为 `image_url` 后，返回 `true`。
- 若配置了 `opts_.vision_model` 且未指定 `send_opts.model_override`，`vision == true`，请求自动路由至 `opts_.vision_model` 并记录 `model_route = "vision_fallback"`。
- `AdaptToolHistory` 中 `StartsUserTurn` 将尾随合成 `user` 消息视作新 user turn 边界，因此前序 `assistant.tool_calls` 位于上一轮（`current_turn == false`），与 OpenAI/Gemini 协议对 `tool -> user` 边界的语义一致，不会在 `vision_fallback` 切换至 Gemini 视觉模型时误报 `Gemini tool history is missing a compatible thought signature`。

---

### 3.3 `CompactContext` 合成消息识别兼容（`compaction_common.cc`）

在 `agentflow/inference/openai/compaction_common.cc` 的 `IsSyntheticUserMessage` 中，向默认内置前缀表 `kBuiltinPrefixes` 追加 `"[tool image attachment"`：

```cpp
  static constexpr std::string_view kBuiltinPrefixes[] = {
      "[async_event",         "[async event",  "[system_event",
      "[system event",        "<async_event",  "<system_event",
      "async_event:",         "[tool image attachment",
  };
```

行为效果：
- `ScanTurnBoundaries` 将尾随合成 `user` 消息归类为 `is_human = false`（`isolated_synthetic_turns++`），不占用 `keep_recent_turns` 人类轮次配额；
- `BuildStructuredCompactionSummaryWithStats` 将其隔离为合成事件，不误归入 `preserved_user_messages`；
- 当调用方显式配置 `config.synthetic_user_prefixes` 时，仍严格遵守其覆盖语义（与既有单测 `context_compactor_test.cc:866` 一致）；
- `EstimateMessageTokens`（已对 `image_ref` / `image_url` 计 85 tokens）与 `ExtractReadableContent`（已输出 `[image]`）均无需改动。

---

## 4. 分步实施计划

### Step 1：`message_map.cc` 实现 `attached_images` 映射
- **改动文件**：`agentflow/inference/openai/message_map.cc`
- **内容**：
  - 在匿名命名空间新增 `kMaxToolAttachedImages = 4` 与 `BuildToolAttachedImagesMessage(const json& m)`（使用 `JsonArrayPtr`、`JsonStringOpt`、`absl::StripAsciiWhitespace`、`absl::StrCat`）。
  - 在 `ToOpenAiMessages` 的 `role == "tool"` 分支末尾追加该函数返回的尾随 `role: "user"` 消息（若 `has_value()`）。
- **依赖**：无。

### Step 2：`openai_chat_backend.cc` 加固 tool-loop 回滚与 `AppendToolResults`
- **改动文件**：`agentflow/inference/openai/openai_chat_backend.cc`
- **内容**：
  - 在匿名命名空间新增 `HasTrailingToolImageAttachment(const std::vector<json>& incoming)`。
  - 在 `SendAsync` 的 20 图上限检查与 `image_ref_resolver` 失败回滚分支中，对 `trailing_tool_attachment` 执行 `messages_.pop_back()`，保留已配对的 `role: "tool"` 消息。
  - 更新 `AppendToolResults` 的校验以兼容带尾随合成图片消息的 `tool` 批次。
- **依赖**：Step 1。

### Step 3：`compaction_common.cc` 兼容尾随工具图片合成消息
- **改动文件**：`agentflow/inference/openai/compaction_common.cc`
- **内容**：
  - 在 `IsSyntheticUserMessage` 的 `kBuiltinPrefixes` 中新增 `"[tool image attachment"`。
- **依赖**：Step 1（前缀约定一致）。

### Step 4：补充单元测试
- **改动文件**：
  1. `tests/unit/inference/openai/message_map_test.cc`：
     - 多条 `tool` 结果 + `attached_images`（带/不带 `label`）输出顺序：全部 `role: "tool"` 在前、单条合成 `role: "user"` 在后；
     - 单批超过 4 张截断至 4 张、重复 `key` 去重保序；
     - `attached_images` 缺失、空数组、非数组、非对象项、空/纯空白 `key`、非字符串 `label` 容错；
     - 与 `RepairToolCallPairing`、`DropDanglingToolCalls`、`ValidateForkableHistory` 组合验证通过；
     - `CollectImageRefKeys`、`SubstituteImageRefs`、`MarkImageRefsExpired` 对尾随合成 `user` 消息生效且不破坏前序 `tool` 消息。
  2. `tests/unit/inference/openai/openai_chat_backend_test.cc`：
     - tool-loop 中工具返回带 `attached_images` 时，下一轮 `/chat/completions` 请求先包含配对 `tool` 消息、后跟含 `image_url`（由 `image_ref_resolver` 现签替换）的 `user` 消息，且配置 `vision_model`（含 `ModelFamily::kGemini4`）时触发 `vision_fallback` 路由；
     - 会话已有 19/20 张图时，tool-loop 传入带 `attached_images` 触发 20 图上限拒绝，返回 `InvalidArgumentError`，且历史中已配对的 `role: "tool"` 消息完好保留（后续纯文本轮次发送成功，不会产生 `"tool call was not executed"` 占位）；
     - `image_ref_resolver` 失败时，tool-loop 回滚不破坏已配对的 `role: "tool"` 消息；
     - `AppendToolResults` 接受带 `attached_images` 的 `tool` 批次并可正常 `ExportHistory`。
  3. `tests/unit/inference/openai/context_compactor_test.cc`：
     - 含 `[Tool image attachment: ...]` + `image_ref` 尾随合成 `user` 消息的会话在 `CompactContext` 下被识别为合成轮次（`isolated_synthetic_turns`），不挤占 `keep_recent_turns` 人类轮次，且压缩后 `ValidateForkableHistory` 通过。
- **依赖**：Step 1、Step 2、Step 3。

### Step 5：验证与提交（遵循 `forgejo-ci-only` 规则）
- **宿主机轻量检查**：
  - `git diff --check`
- **容器复现 / Forgejo CI 验证**（严禁宿主机执行 `bazel`）：
  - `bash deploy/ci/reproduce.sh all`（或推双远端 `origin` + `forgejo` 触发 Forgejo CI `quality` 全量 `bazel build //agentflow/...` 与 `bazel test //tests/unit/...`，重点确认 `//tests/unit/inference/openai:message_map_test`、`//tests/unit/inference/openai:openai_chat_backend_test`、`//tests/unit/inference/openai:context_compactor_test` 全绿）。

---

## 5. 风险与边界清单

| 风险点 | 缓解措施 |
| --- | --- |
| 20 图上限回滚破坏 `assistant.tool_calls` ↔ `tool` 配对导致会话永久中毒 | 仅 `pop_back()` 移除尾随合成 `user` 图片消息，保留已配对 `tool` 消息，并用专门单测验证后续 turn 正常发送 |
| 工具附带图片被 `CompactContext` 误判为人类轮次导致早期用户提示词被过早压缩 | 将 `"[tool image attachment"` 加入 `IsSyntheticUserMessage` 默认内置前缀表并单测验证 |
| `vision_fallback` 切换模型族（如文本模型 → Gemini 视觉模型）时 `AdaptToolHistory` 报缺少 `thought_signature` | 尾随合成 `user` 消息自然划分新 turn 边界，`AdaptToolHistory` 对前序 `assistant.tool_calls` 走非当前轮分支；单测覆盖跨模型族 `vision_fallback` |
| `attached_images` 脏数据（非数组、空 key、超 4 张、重复 key）引发异常或注入无效 `image_ref` | 全程采用 `JsonArrayPtr` / `JsonStringOpt` 安全读取，去重保序并硬截断至 4 张，0 有效图时不产出合成消息 |
| `openai_chat_backend.cc` 接近 700 行上限 | 仅新增轻量 helper 与小幅回滚分支（控制在 `< 700` 行），避免向 `SendAsync` 堆叠冗余逻辑 |
