# ZEN-37：`observation_masker` 降级超出保护窗口的工具注入型 `image_ref` 为文本占位（保留用户原图）FRD 与实施计划

- **工单**：`ZEN-37`
- **日期**：2027-01-02
- **仓库**：`zen`（C++20 / Bazel）
- **需求类型**：框架层上下文压缩与多模态观测遮罩优化（`agentflow/inference/openai`）
- **`needs_design` 判定**：`false` — 纯 C++ 后端上下文压缩与 Observation Masking 逻辑及 GTest 单元测试，不涉及任何前端页面、UI 组件交互、视觉布局或原型设计；Gate 1 审批通过后直接进入 `04-Dev` 实施。

---

## 1. 背景与问题

在 `ZEN-34` 支持 canonical `role: "tool"` 携带 `attached_images` 后，`ToOpenAiMessages`（`agentflow/inference/openai/message_map.cc`）会在该批次全部 `role: "tool"` 消息之后紧跟一条合成 `role: "user"` 消息承载 `image_ref`（发送前经 `SubstituteImageRefs` 替换为 `image_url`）：

```json
{
  "role": "user",
  "content": [
    {"type": "text", "text": "[Tool image attachment: frame_01.png]"},
    {"type": "image_ref", "key": "assets/u/img1.png"}
  ]
}
```

当前 Stage 1 Observation Masking 实现 `agentflow/inference/openai/observation_masker.cc`（L115：`if (role != "tool") continue;`）仅扫描并遮罩 `role == "tool"` 的文本内容，**未处理紧随工具批次的合成 `user` 图片消息**，导致：

1. Agent 经只读工具完成多张产物/首帧视觉验收后，旧工具图片长期滞留在热上下文中（直至触发 Stage 2 摘要压缩或撞 20 图会话上限）；
2. 既在每轮重复消耗高昂的视觉 Token，又使后续纯文本轮次持续命中 `openai_chat_backend.cc` 中的 `ContainsImageUrl(wire_storage)`，被迫停留于 `vision_fallback` 模型路由而无法回退至默认主模型。

---

## 2. 目标、非目标与约束

### 2.1 目标（本单交付范围）

1. **精准识别工具注入型合成 `user` 图片消息，绝不误伤用户原图**：
   - 采用**位置邻接 + 内容结构双因子判定**：仅当 `role == "user"` 消息同时满足（a）紧邻前序 `role == "tool"` 消息（绑定至同一工具批次 `batch_index`）且（b）`content` 为数组、包含至少一个 `image_ref`/`image_url` 块，且所有 `text` 块均以 `[Tool image attachment` 开头（大小写不敏感）、无未知块类型时，才判定为工具注入型图片消息。
   - 用户真实上传的 `role == "user"` 图片消息（无论出现在普通轮次、或包含任意用户文本、或未紧邻 `role == "tool"`）严格保持原样，绝不剥离。
2. **仅在压缩边界触发，按 `protect_recent_tool_batches` 降级旧工具图片为纯文本占位**：
   - 保持 Stage 1 仅在 `CompactContext` 达到软阈值后调用 `ApplyObservationMasking` 时触发，**正常未达阈值轮次 100% 保持 KV Cache 前缀字节级不变**。
   - 工具图片消息的保护窗口严格遵循 `config.protect_recent_tool_batches`（`has_batch && batch_index >= protected_batch_floor`），不因 `EstimateMessageTokens` 对图片的低估（85 tokens/图）而被 `protect_recent_tool_tokens`（默认 32,000）错误豁免。
   - 超出保护窗口的旧工具图片消息，其 `content` 原地替换为轻量纯文本字符串（而非多模态数组，确保退出 `vision_fallback` 后兼容纯文本模型端点），每张图一行，例如：
     `[Tool image masked: <key>, call <tool_name>() again if needed]`（`tool_name` 为 `read` 时即 `[Tool image masked: <key>, call read() again if needed]`；缺省工具名时回退 `[Tool image masked: <key>, re-run tool if needed]`；若为 `image_url` 则取非 `data:` 的截断 URL 或 `image_url`，严禁将 base64 写入占位文本）。
   - 只要存在超出保护窗口的待遮罩工具图片，即在本次 Stage 1 边界执行降级（不受文本专用的 `min_tool_prune_tokens` 阻断，文本 `tool` 遮罩仍严格维持 `text_saved >= min_tool_prune_tokens` 原有合同），释放视觉 Token 并使后续纯文本轮次退出 `vision_fallback`。
3. **用户上传历史图片分级淘汰（追加需求）**：
   - 在 `ContextCompactionConfig`（`agentflow/inference/openai/context_compactor.h`）新增 `std::size_t protect_recent_user_image_turns = 2;`；
   - 在 Stage 1 压缩/遮罩边界，按真实人类 `user` 轮次（排除 `IsCompactionSummaryMessage`、`IsSyntheticUserMessage` 与工具注入型图片消息）计算 `protected_user_turn_floor`：保留最近 `protect_recent_user_image_turns` 轮人类 `user` 消息中的原始 `image_ref` / `image_url`；
   - 超出该热窗口的更早人类 `user` 消息中的 `image_ref` / `image_url` 块原地降级为纯文本占位 `[User image archived: <key>, call read() if you need to re-inspect pixels]`，同时**完整保留该消息中的原始用户文字**（按原顺序拼接为纯字符串），既释放视觉 Token 又允许后续纯文本轮次退出 `vision_fallback`，且不改变其“人类轮次”身份。
4. **Stage 2 归档无损还原与合成轮次隔离兼容**：
   - 将 `MaskedOriginalContent::original_content` 从 `std::string` 升级为 `nlohmann::json`（零拷贝 `std::move`），使 Stage 2 归档时可无损还原被 Stage 1 遮罩的 `image_ref` 数组内容（包括工具图片与用户归档图片），`context_compactor.cc` 无需额外分支。
   - 在 `compaction_common.cc` 的 `IsSyntheticUserMessage` 内置前缀表中补充 `"[tool image masked"`，确保被遮罩后的工具合成 `user` 消息继续被识别为机器合成消息（`isolated_synthetic_turns`），不会在 `ScanTurnBoundaries` 中被误判为人类轮次而挤占 `keep_recent_turns`（而用户归档图片占位 `[User image archived:` 不加入合成前缀表，保持其人类轮次身份）。
5. **完备 C++ 单元测试（通过 Forgejo CI / 容器复现验证）**：
   - `tests/unit/inference/openai/context_compactor_test.cc`：覆盖工具图片保护窗口内保留、超窗口降级、用户原图在最近 `protect_recent_user_image_turns` 轮内保留、超出最近 2 轮的用户原图降级（保留用户文字）且不再含 `image_ref`/`image_url`、多图/混合 `image_url`、未达软阈值不破坏前缀、幂等重入与 Stage 2 无损归档及 `isolated_synthetic_turns` 隔离。
   - `tests/unit/inference/openai/openai_chat_backend_test.cc`：端到端验证旧工具图片与超窗口用户图片经 Stage 1 遮罩后 `wire_storage` 不再命中 `ContainsImageUrl`，后续纯文本轮次退出 `vision_fallback` 回到 `default` 路由；最近 2 轮内用户原图存在时仍保持 `vision_fallback`。

### 2.2 非目标（Non-Goals）

- 不修改 `ToOpenAiMessages`（`message_map.cc`）的 `attached_images` 生成格式与 4 图上限。
- 不修改 `openai_chat_backend.cc` 的 `SendAsync` 主流程、`image_ref_resolver` 契约或 20 图会话上限逻辑（经调研，现有 `CompactContext` 后重跑 `SubstituteImageRefs` → `ContainsImageUrl` 链路已天然闭环）。
- 除 `ContextCompactionConfig::protect_recent_user_image_turns`（默认 `2`）外，不新增其余公共配置字段，复用既有 `enable_observation_masking` 与 `protect_recent_tool_batches`。
- 不修改任何上游 MCP 工具或下游业务服务代码；框架层不硬编码任何业务字段名或业务工具名。

### 2.3 硬约束与工程规范

- **宿主零编译红线**（`docs/dev-rules/build.md`）：严禁在宿主机执行 `bazel` / `cmake` / `make` / `g++` / `clang`；唯一验证入口为容器复现脚本（`bash deploy/ci/reproduce.sh all`）与 Forgejo CI（`deploy/ci/checks.sh`）。
- **C++ 模块粒度与整洁红线**（`docs/dev-rules/cpp-modularity.md`）：
  - `observation_masker.cc` 当前 256 行，改动后控制在 `<= 400` 行（低于 500 行常规目标 / 700 行警戒线）；
  - `ApplyObservationMasking` 当前约 198 行，本轮同步抽取清晰静态辅助函数（`IsToolAttachedImageMessage`、`FormatMaskedToolImagePlaceholder`、扫描/保护辅助），确保每个新增或修改函数 `<= 120` 行；
  - 统一复用 `compaction_common.h` 共享前缀常量、`agentflow/core/json_text.h` 单次查找原语（`JsonArrayPtr`、`JsonObjectPtr`、`JsonStringOpt`、`JsonStringView`）及 Abseil 原语（`absl::StartsWithIgnoreCase`、`absl::StripAsciiWhitespace`、`absl::StrCat`、`absl::StrAppend`）。

---

## 3. 详细技术设计

### 3.1 共享前缀常量（`agentflow/inference/openai/compaction_common.h` & `.cc`）

在 `agentflow/inference/openai/compaction_common.h` 新增共享常量（单一事实来源，供 `compaction_common.cc` 与 `observation_masker.cc` 共用）：

```cpp
inline constexpr std::string_view kToolImageAttachmentPrefix =
    "[Tool image attachment";
inline constexpr std::string_view kMaskedToolImagePrefix =
    "[Tool image masked";
```

在 `agentflow/inference/openai/compaction_common.cc` 的 `IsSyntheticUserMessage` 内置前缀表 `kBuiltinPrefixes` 中补充 `"[tool image masked"`：

```cpp
static constexpr std::string_view kBuiltinPrefixes[] = {
    "[async_event",         "[async event",  "[system_event",
    "[system event",        "<async_event",  "<system_event",
    "async_event:",         "[tool image attachment",
    "[tool image masked",
};
```

> **必要性**：`CompactContext` 在调用 `ApplyObservationMasking` 之后执行 `ScanTurnBoundaries`。将 `"[tool image masked"` 纳入内置合成消息前缀后，被遮罩的合成 `user` 消息仍被判定为 `is_human = false`，不会误占 `keep_recent_turns` 或 `preserve_user_message_tokens`。

### 3.2 `MaskedOriginalContent` 支持多模态数组无损归档（`observation_masker.h`）

```cpp
struct MaskedOriginalContent {
  std::size_t msg_index = 0;
  nlohmann::json original_content;
};
```

- 文本 `tool` 消息与合成 `user` 图片消息均通过 `std::move((*body)[r.msg_index]["content"])` 零拷贝移出原值。
- `context_compactor.cc` 中既有的 `archived[orig.msg_index]["content"] = std::move(orig.original_content);` 无需任何修改即可同时兼容字符串与 JSON 数组。

### 3.3 工具注入型图片识别与占位生成（`observation_masker.cc`）

#### 双因子识别规则

1. **内容判定 `IsToolAttachedImageMessage(const json& msg)`**：
   - `RoleOf(msg) == "user"`；
   - `const json* content = JsonArrayPtr(msg, "content");` 非空指针且非空数组；
   - 遍历 `*content`：
     - 非对象元素直接返回 `false`；
     - `type == "image_ref"` 且 `JsonStringOpt(part, "key")` 非空字符串 → `has_image = true`；
     - `type == "image_url"` → `has_image = true`；
     - `type == "text"` → 取 `trimmed = absl::StripAsciiWhitespace(JsonStringView(part, "text"))`，必须满足 `absl::StartsWithIgnoreCase(trimmed, kToolImageAttachmentPrefix)`（若不满足则立即返回 `false`，避免任何含人类自由文本的混合消息被误判），置 `has_attachment_marker = true`；
     - 其余未知 `type` → 立即返回 `false`（保守不碰）；
   - 仅当 `has_image && has_attachment_marker` 时返回 `true`。
2. **位置邻接判定（扫描阶段）**：
   - 仅当 `i > scan_start` 且前一条紧邻消息已作为 `role == "tool"` 录入 `tool_infos`（即 `!tool_infos.empty() && tool_infos.back().msg_index == i - 1`）时，才对 `role == "user"` 消息调用 `IsToolAttachedImageMessage(msg)`；
   - 命中后记录 `ToolImageMsgInfo`：
     - `msg_index = i`
     - `batch_index = tool_infos.back().batch_index`
     - `has_batch = tool_infos.back().has_batch`
     - `tool_name = tool_infos.back().tool_name`
     - `orig_tokens = EstimateMessageTokens(msg)`

#### 保护窗口与降级策略

- **保护窗口**：
  - `protected_batch_floor = (config.protect_recent_tool_batches >= batch_count) ? 0 : (batch_count - config.protect_recent_tool_batches);`
  - `ToolImageMsgInfo` 仅在 `info.has_batch && info.batch_index >= protected_batch_floor` 时受保护；不受 `protect_recent_tool_tokens` 延长保护。
- **占位文本格式 `FormatMaskedToolImagePlaceholder(const json& content, std::string_view tool_name)`**：
  - 遍历 `content` 数组中的每个 `image_ref` / `image_url` 块，提取引用标识 `ref`：
    - `image_ref`：取 `key`；
    - `image_url`：取 `image_url.url`（若非空且不以 `data:` 开头则用 `Snippet(url, 96)` 截断；否则回退为 `"image_url"`，防止 base64 data URI 泄露到历史文本）；
  - 每张图生成一行：
    - `!tool_name.empty()`：`[Tool image masked: <ref>, call <tool_name>() again if needed]`
    - `tool_name.empty()`：`[Tool image masked: <ref>, re-run tool if needed]`
  - 多张图以 `"\n"` 拼接，整体作为纯字符串写入 `(*body)[msg_index]["content"]`。
- **阈值与应用规则**：
  - 文本 `tool` 替换集合 `text_replacements` 继续严格受 `text_saved >= min_prune`（`std::max<long long>(1, config.min_tool_prune_tokens)`）控制；
  - 超出 `protect_recent_tool_batches` 的工具图片替换集合 `image_replacements` 只要非空即在本次 Stage 1 边界生效，单条节省量 `delta = std::max<long long>(0, info.orig_tokens - EstimateMessageTokens(replaced_msg))`；
  - 若 `apply_text` 与 `apply_images` 均为空，返回空 `MaskingOutcome{}`；否则统一按 `msg_index` 应用原地替换，累计 `masked_count` 与 `tokens_saved`，并将原 `json` `content` 移入 `original_contents`。

### 3.4 与下游链路交互确认

| 下游环节 | 行为 | 是否需改动 |
| --- | --- | --- |
| `ValidateForkableHistory` | 被遮罩消息仍为 `role: "user"`（字符串 `content`），且位于完整配对的 `tool` 段之后，`open_calls` 为空 | 无需改动 |
| `CollectImageRefKeys` / `SubstituteImageRefs` | 被遮罩消息 `content` 为纯字符串，不再收集/解析已遮罩图片 key | 无需改动 |
| `ContainsImageUrl` & `vision_fallback` | `CompactContext` 返回后 `openai_chat_backend.cc` 用新 `messages_` 重建 `wire_storage`；若无残留图片（无用户原图且无保护窗口内工具图），`ContainsImageUrl` 返回 `false`，自动回退 `default` 路由 | 无需改动 |
| 重复触发压缩（幂等性） | 已遮罩消息 `content` 为字符串（无数组、`image_ref`/`image_url`），再次扫描直接跳过 | 天然幂等 |

---

## 4. 分步实施计划

| 步骤 | 改动文件 | 核心内容 | 依赖 |
| --- | --- | --- | --- |
| Step 1 | `agentflow/inference/openai/compaction_common.h`<br>`agentflow/inference/openai/compaction_common.cc` | 新增 `kToolImageAttachmentPrefix` / `kMaskedToolImagePrefix` 常量；在 `IsSyntheticUserMessage` 内置前缀表中补充 `"[tool image masked"` | 无 |
| Step 2 | `agentflow/inference/openai/observation_masker.h`<br>`agentflow/inference/openai/observation_masker.cc` | 升级 `MaskedOriginalContent::original_content` 为 `nlohmann::json`；抽取 `IsToolAttachedImageMessage`、`FormatMaskedToolImagePlaceholder` 及扫描/保护辅助函数（保证每函数 `<= 120` 行），实现工具注入型图片识别、按 `protect_recent_tool_batches` 降级与文本/图片替换合并应用 | Step 1 |
| Step 3 | `tests/unit/inference/openai/context_compactor_test.cc`<br>`tests/unit/inference/openai/openai_chat_backend_test.cc` | 补齐单元测试与 `OpenAiConversation` 端到端路由回归测试（详见第 5 节验证矩阵） | Step 2 |
| Step 4 | 静态检查 + 容器/CI 验证 | 宿主机执行 `git diff --check` 与代码粒度/规范自查；推送 `origin` 与 `forgejo`（双远端同 SHA），通过容器复现或 Forgejo CI 运行全量单测与检查 | Step 3 |

---

## 5. 验证计划与验收标准

### 5.1 单元测试矩阵

1. **`context_compactor_test.cc`**：
   - **保护窗口内保留**：3 个工具批次均带 `attached_images`，`protect_recent_tool_batches = 2`，触发软阈值后仅 batch 0 的工具图片被降级为 `[Tool image masked: <key>, call read() again if needed]` 纯文本占位，batch 1 与 batch 2 的 `image_ref` 保持完整不变；
   - **超窗口降级后不再含 `image_ref`/`image_url`**：验证降级后的消息 `content` 为纯字符串，经 `SubstituteImageRefs` 后不含任何 `image_url`，`CollectImageRefKeys` 不再包含已遮罩 key，`ValidateForkableHistory` 通过；
   - **保留用户原图（核心安全不变量）**：同一会话中同时存在（a）普通人类轮次上传的用户原图 `image_ref`、（b）即使文本恰好以 `[Tool image attachment]` 开头但位于 `assistant` 之后的用户原图、（c）紧跟在 `tool` 后但含人类自由文本的用户原图；触发 Stage 1 后，上述用户原图全部原封不动保留，仅真正的工具注入型超窗口图片被遮罩；
   - **支持 `image_url` 与多图消息**：单条合成 `user` 消息携带多张 `image_ref` 或已解析的 `image_url`（含 `data:` URI 脱敏场景），全部正确逐行降级；
   - **未达软阈值不破坏 KV Cache 前缀**：历史低于 `SoftCompactionThreshold` 时，即使存在多个旧工具图片，消息序列 100% 字节级不变；
   - **幂等性 + 合成轮次隔离 + Stage 2 无损归档**：重复调用 `CompactContext` 不会重复遮罩；遮罩后的消息仍计入 `isolated_synthetic_turns` 而不挤占 `keep_recent_turns`；触发 Stage 2 归档时 `archived_messages` 中原 `image_ref` 数组完整还原。
2. **`openai_chat_backend_test.cc`**：
   - **退出 `vision_fallback` 端到端验证**：首轮工具返回 `attached_images` 时命中 `vision_fallback`；随后增加工具批次使旧图超出 `protect_recent_tool_batches` 并触发软阈值压缩，验证本轮及后续纯文本轮次请求体中无 `image_url` 且 `model_route` 回退为 `default`；
   - **用户原图存在时保持 `vision_fallback`**：会话首轮含用户上传原图 + 后续旧工具图超窗口被遮罩后，用户原图仍保留且继续命中 `vision_fallback`。

### 5.2 验证命令（严格遵守宿主零编译红线）

- 宿主机格式检查：`git diff --check`
- 受限容器全量复现（如可用）：`bash deploy/ci/reproduce.sh all`
- Forgejo CI 流水线验证（权威门槛）：推送至 `origin` 与 `forgejo` 后由 `deploy/ci/checks.sh` 执行 Bazel 编译与全量单测（含 `//tests/unit/inference/openai:context_compactor_test`、`//tests/unit/inference/openai:openai_chat_backend_test`）。
