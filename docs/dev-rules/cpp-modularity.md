# C++ 模块粒度、复用与代码整洁规范

本规范属于 `zen`（`agentflow/`、`jni/`、`tests/`）C++ 改动与代码审查的**共同必读规则**。所有功能迭代与 `dev/review` 独立审查均须对照本规范逐条核验，命中违例时作为结构/复用 Finding 在当轮审修闭环内直接收敛，不得以“功能已跑通”“留待后续重构”放行。

---

## 1. 模块粒度与“增量叠加必拆”红线

连续多轮特性在同一文件原地追加是单文件失控膨胀的首要诱因（典型反例：`context_compactor.cc` 经三轮叠加至 1,417 行、`pre_turn_accelerator.cc` 叠加至 1,573 行）。

- **单文件体量阈值**：
  - `.cc` 实现文件常规目标 **`<= 500` 行**，警戒上限 **`700` 行**；
  - `.h` 头文件常规目标 **`<= 250` 行**，警戒上限 **`350` 行**（模板实现较重时可将内部细节下沉至 `*_internal.h` / `detail` 子头）。
  - **硬性拦截规则**：当目标文件已超过警戒上限（或本轮改动后将超过警戒上限）且本次需求要引入**新的子阶段、新协议分支或新策略算子**时，**必须先按职责拆分为独立子模块**，严禁继续往原文件原地堆叠。
- **单函数 / 协程体量阈值**：
  - 单个函数或协程（`asio::awaitable`）体量上限 **`120` 行**。
  - 严禁在单个超大 `Run()` / `Compact()` 函数中同时内联“入参校验 + 状态抽取 + 并发扇出 + 结果裁决 + 序列化拼装”；每个阶段必须拆分为输入输出明确的独立纯函数或私有方法。
- **多协议 / 多阶段正交拆分**：
  - 同一组件包含多种传输协议（如 STDIO 子进程管道 vs HTTP+SSE）或多阶段编解码（如 Stage 1 工具输出遮罩 vs Stage 2 摘要文本帧协议）时，各协议/阶段必须独立为单独的 `.cc` / Codec 文件，顶层类仅保留状态机与调度门面。

---

## 2. 跨文件 Helper 单一归属（严禁匿名命名空间复制粘贴）

在 `.cc` 的 `namespace { ... }` 中新增任何辅助函数前，**必须先用 `rg` 搜索全仓是否已有同义实现**。

- **二次出现即上提（Rule of Two）**：任何纯工具函数一旦需要被 **`>= 2` 个 `.cc` 文件**使用，必须提取至对应领域的共享头文件，严禁在多个匿名命名空间里各抄一份：
  - 计时与可观测性辅助（如 `ElapsedMs`）统一归口 `agentflow/observability/`；
  - 概率/置信度 `[0.0, 1.0]` 校验、多模态 `DecisionInputPart` 校验、`DecisionFallbackReason` 映射等统一归口 `agentflow/inference/` 或 `agentflow/accelerator/` 内部共享头；
  - Asio 协程取消槽桥接（如 `op_strand` + `cancellation_signal` 绑定样板）在同一模块内出现两处以上时必须提炼为共享协程 helper。
- **同族算子抽取共享内核**：
  - 同目录下新增第 2 个结构同构的算子（例如同样基于闭集 `ChoiceQuestion` 做规则校验、置信度/概率阈值裁决与 `FallbackReason` 降级映射的分诊器）时，必须抽取共享裁决原语，各算子仅保留自身的输入信封构造与结果枚举映射，禁止整文件复制改名。

---

## 3. 强制复用 Abseil 标准原语，禁止手写基础轮子

仓库已全局依赖 `@abseil-cpp//absl/strings`，**严禁**手写以下轮子：

| 场景 | 禁止手写写法 | 必须使用的标准原语 |
| --- | --- | --- |
| ASCII 大小写转换 | 手写 `AsciiLower` / `ToLowerAscii` 循环 | `absl::AsciiStrToLower` / `absl::AsciiStrToUpper` |
| 大小写无关比较（含 HTTP Header） | 循环内对两端调用 `ToLowerAscii(a) == ToLowerAscii(b)` 分配临时 `std::string` | `absl::EqualsIgnoreCase(a, b)` / `absl::StartsWithIgnoreCase` |
| ASCII 空白裁剪 | 手写 `TrimAscii` / `TrimAsciiWhitespace` | `absl::StripAsciiWhitespace` |
| 前缀 / 后缀匹配 | `s.rfind(prefix, 0) == 0` 或手写 `substr` 比较 | `absl::StartsWith(s, prefix)` / `absl::EndsWith(s, suffix)` |
| 字符串拼接与格式化 | 多段临时 `std::string` `+` 拼接 | `absl::StrCat` / `absl::StrAppend` / `absl::StrJoin` |

---

## 4. `nlohmann::json` 访问与大对象拷贝纪律

- **禁止 `contains` + `operator[]` 双重哈希查找样板**：
  - 严禁成片编写 `if (obj.contains("k") && obj["k"].is_string()) { ... obj["k"] ... }`（既造成代码行数翻倍，又对同一键执行两次查找）。
  - 统一使用基于单次 `obj.find("k")` 的轻量只读 helper（如 `JsonStringView(obj, "k")`、`JsonObjectPtr(obj, "k")`、`JsonArrayPtr(obj, "k")`），读取字符串只做判断/切片时优先通过 `get_ref<const std::string&>()` 获取 `std::string_view`，避免无谓拷贝。
- **嵌套 JSON 信封解包必须表驱动**：
  - 解析多层协议包装（如 MCP `content[].text`、`structuredContent`、`data`、`error`）时，必须使用候选字段表 + 统一递归 helper，禁止对不同字段名复制粘贴多段同构 `if/for` 分支。
- **禁止为低频慢路径无条件深拷贝整棵 JSON 树**：
  - 在可能提前返回的快路径入口（如未达压缩阈值、Stage 1 遮罩后无需触发 Stage 2 归档），**严禁**预先无条件执行 `std::vector<json> backup = messages;` 整树深拷贝；应仅记录被原地修改节点的 `(index, original_value)` 按需回滚/回填，或延迟到确认进入慢路径时再拷贝切片。

---

## 5. 框架通用性边界（全层零业务词硬编码）

作为 [框架与架构边界](architecture.md) 在代码实现层的细化约束：

- `agentflow/` 全目录（涵盖 `core/`、`inference/`、`accelerator/`、`runtime/`、`tools/`、`workflow/`、`observability/`）均为**领域无关的通用 Agent 框架**。
- **严禁**在任何框架层源码中硬编码下游具体产品/业务的字段名、资源类型或工具名（例如 `shot_id`、`scene_id`、`asset_id`、`storyboard`、`issue_id` 等）。
- 凡涉及启发式匹配（如提取工具入参定位指针、识别只读工具、识别机器合成事件），必须采用**「`Config` 显式注入白名单/前缀 + 领域无关的通用模式（如 `id` / `path` / `uri` 及 `*_id` / `*_path` 通用后缀）」**。

---

## 6. 代码审查（`dev/review`）必查清单

每轮独立审查对涉及 C++ 的 diff 必须逐项核对并在审查报告中给出结论：

1. **体量与职责核查**：检查被改动的 `.cc` / `.h` 行数与修改函数行数；若向 `>700` 行的 `.cc`（或 `>350` 行的 `.h`、`>120` 行的函数）继续堆叠新职责而未拆分，直接报结构 Finding。
2. **全仓查重核查**：对 diff 新增的每个匿名命名空间 helper 和算子类，用 `rg` 检查仓库内是否已有同名/同义函数或同构算子，命中重复即报复用性 Finding。
3. **Abseil 与 JSON 样板核查**：用 `rg` 检查 diff 是否新增了手写大小写/空白/前缀函数、`ToLower` 临时字符串比较或成片的 `contains(...) && ...[...]` 双重查找。
4. **拷贝与分配核查**：检查热路径/长会话历史路径是否存在无条件整树 `std::vector<json>` 深拷贝或循环内多余堆分配。
5. **通用边界核查**：检查 `agentflow/` 新增字符串字面量是否夹带具体产品/业务专属字段名。
