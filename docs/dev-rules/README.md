# Zen 开发规范索引

本目录承载 `zen` 仓库按领域拆分的项目专属规范，与根目录软链入口 `AGENTS.md`（指向 `.baton/upstream/templates/scaffold/agents_block.md`）配合生效。开始需求、设计、编码或审查前，先读本索引及 `.baton/workflow.yaml`，再按变更涉及的领域展开对应规范。

## 共同必读规范（编码与代码审查必读）

凡涉及本仓代码实现或执行 `dev/review` / `ai-code-review` 独立审查，**必须完整阅读**以下共同规则：

- [构建与验证红线](build.md)：绝对禁止宿主机编译，唯一验证入口为受限容器复现与 Forgejo CI。
- [C++ 模块粒度、复用与代码整洁规范](cpp-modularity.md)：单文件/单函数体量红线与“增量叠加必拆”规则、跨文件 helper 单一归属（`rg` 查重）、强制复用 Abseil 字符串原语、`nlohmann::json` 单次查找与避免整树预拷贝、框架层零业务字段硬编码及代码审查必查清单。

## 领域规则接口索引

| 触发条件 / 领域 | 必读规范 | 说明 |
| --- | --- | --- |
| 任意 C++（`agentflow/`、`jni/`、`tests/`）新增、迭代或代码审查 | [C++ 模块粒度、复用与代码整洁规范](cpp-modularity.md) · [框架与架构边界](architecture.md) | 防止上帝文件膨胀、跨文件复制小轮子、JSON 样板重复与业务词渗入框架层 |
| 任意构建、测试、CI 派发、依赖下载或本地复现 | [构建与验证红线](build.md) · [CI 操作指南](../ci/operations.md) · [CI 平台与门槛](../ci/platform.md) | 绝对禁止宿主机编译，唯一验证入口为 Forgejo CI |
| 修改 `agentflow/`、MCP 回调、上下文压缩、预热分诊、会话续写或 JNI/Kotlin 边界 | [框架与架构边界](architecture.md) | 领域无关通用框架边界、通用 MCP 事件信封、continuation policy、去重与会话隔离 |
| 查看或组装 DevOps 三层工作流 | [本仓工作流文档](../workflow/README.md) · [代码审查规范](../workflow/dev/review.md) | `.baton/upstream` 为只读工作流子模块（初始化：`git submodule update --init .baton/upstream`） |

## 常用工作流命令

- 查看工作流列表：`./scripts/wf --list` / `./scripts/wf --list --json`
- 组装 `04-Dev` 交付流水线（默认绑定 3 轮独立审查）：`./scripts/wf del -- "<task>"`
- 校验 Baton 托管骨架同步状态：`baton workflow sync --check --json`
