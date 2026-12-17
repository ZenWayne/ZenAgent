# CI 入口

本项目的源码与 PR 在 GitHub `origin`；**所有编译和测试只在私有 Forgejo 的任务容器里执行**。本页是路由，先确认要选择范围、核验结果、派发检查，还是修改 CI 实现。

> **硬边界：严禁在宿主机编译项目。** 宿主机上只允许编辑源码、`git` 操作，以及构建 CI 镜像（`deploy/ci/Containerfile`）。`bazel`、`cmake`、`g++`、`gradle`、`make` 在任何宿主机 checkout 中执行都被视为违规，产出的 `bazel-*` / `bazel-out` 不能作为验证证据。原因见 [平台实现](platform.md#为什么不允许宿主编译)。

| 当前动作 | 必读内容 |
| --- | --- |
| 选择检查范围、判断能否复用结果 | [平台实现：检查范围与目标选择](platform.md#检查范围与目标选择) |
| 派发、等待、读取运行结果 | [操作手册](operations.md) |
| 本地复现一次 CI 检查 | [操作手册：本地复现](operations.md#本地复现) |
| 修改工作流、镜像、Bazel 参数或门槛 | [平台实现](platform.md) |
| 排障（OOM、磁盘、代理、镜像缺失） | [平台实现：排障](platform.md#排障) |
| 写 PR 说明或审查记录 | 附上 `ci-source-identity` 与 `ci-bazel-evidence` artifacts，不只贴状态 |

## 一次检查包含什么

| 阶段 | 位置 | 门槛 |
| --- | --- | --- |
| 同树去重与变更分类 | `deploy/ci/check_premerge_verified.py` + `deploy/ci/change_classifier.py` + `deploy/ci/doc_checks.py` | `master`/`main` push 命中 `refs/ci-verified/quality/<tree_sha>` 秒级短路；纯非业务改动运行 `git diff --check` + Markdown 相对链接检查后秒级短路并留存审计日志与 `identity.json`；空 diff、未知路径、强推、缺失基准或分类器自身改动一律 Fail-Closed 保守回退全量 |
| 静态契约与 Python 单测 | `deploy/ci/contract-check.sh` + `deploy/ci/tests/` | 镜像版本 = `.bazelversion` = Containerfile ARG；Bazel 参数 JSON（含磁盘/内存门槛与 80%/85% 水位、下载超时）合法；禁用 workflow 级 `paths-ignore`、强制 `cancel-in-progress: false` 与必需聚合 Job `quality`；脚本语法与 Python CI 编排单测全绿；工作流必须在容器里跑 |
| 预检与资源准入 | `deploy/ci/checks.sh` + `deploy/ci/cache_governance.py` | 容器内标识存在；工作区是容器内私有副本而非宿主挂载；分层缓存（`--repository_cache` + 四要素键隔离 `--disk_cache`）强制位于工作区外；80% 水位 LRU 裁剪、85% 红线禁用持久写缓存并结合可用磁盘 ≥ `min_disk_gib`（默认 6 GiB）做预检；可用内存与 cgroup 余量 ≥ `min_memory_mib`（默认 2048 MiB）；可选 `CI_COORDINATION_DIR/compile.lock` 串行 |
| 构建 | `checks.sh build` | `bazel build //agentflow/...`，BEP 出现成功 `buildFinished` 且确有 action 执行 |
| 测试 | `checks.sh test` | `bazel test //tests/unit/...`，每个目标的 GTest XML 非空、用例数 > 0、无失败；结果不得来自测试缓存 |
| 证据与失败闭环 | `deploy/ci/verify-results.py` + `write_identity.py` + `report_ci_issue.py` | 写入 `identity.json`（含 `image_id`/`image_digest`）、`*.bep.jsonl`、`test-report.json`、`phase-metrics.jsonl` 与原始 GTest `testlogs/`；`master` 失败自动建单/恢复自动关单 |

源码克隆用 `git clone` + `git fetch --detach`，不用 `actions/checkout`：本仓库有 gitlink 缺 `.gitmodules` 条目，checkout 的 `git submodule foreach` 会直接失败（见 [平台实现](platform.md#任务镜像)）。

普通 CI 不构建 Android arm64（需要 NDK，见 [平台实现](platform.md#不做的检查)），不部署、不发布、不访问业务凭据。

## 目录

- `.github/workflows/sync-master-to-forgejo.yml` — GitHub `master` push 经 Tailscale 自动同步至 Forgejo `wayne/zenagent`
- `.forgejo/workflows/quality.yml` — 工作流定义（`classify` + `verify` + 聚合门禁 `quality` + `report`，轻量 Job 使用 `localhost/zen-ci:lite-v1`，按事件隔离并发组，与 Baton `ci.required_jobs: ["quality"]` 对齐）
- `.forgejo/workflows/nightly-coverage.yml` — 每日 03:00 CST 错峰全量 Bazel LCOV 覆盖率、趋势归档与劣化告警
- `deploy/ci/Containerfile` — Bazel 任务镜像 `localhost/zen-ci:ubuntu24.04-bazel8.4.2`（含 `tini`/`tzdata`/`lcov`）
- `deploy/ci/Containerfile.lite` — 轻量任务镜像 `localhost/zen-ci:lite-v1`（服务 `classify`/`quality`/`report`）
- `deploy/ci/coverage_diff.py` / `coverage_pr_comment.py` / `coverage_nightly.py` — 双轨 LCOV 代码覆盖率（PR Diff `warn`/`enforce` + Nightly 历史趋势与飞书告警）
- `deploy/ci/Containerfile` — 任务镜像 `localhost/zen-ci:ubuntu24.04-bazel8.4.2`
- `deploy/ci/change_classifier.py` — 单一变更分类器 SSOT（`cpp` / `ci_contract` / `non_business` 短路与 Fail-Closed 回退）
- `deploy/ci/doc_checks.py` — 纯文档短路轻量检查（`git diff --check` + Markdown 相对链接校验）
- `deploy/ci/check_premerge_verified.py` — 主干同树去重（`refs/ci-verified/quality/<tree_sha>`）
- `deploy/ci/pre_merge_gate.py` + `scripts/ops/pre-merge-gate.sh` — Baton Merge Queue 合并前门禁、精确 `BATON_HEAD_SHA` 隔离校验与主干红灯熔断
- `deploy/ci/cache_governance.py` — Bazel 分层缓存四要素键隔离与 80%/85% 磁盘水位 LRU 裁剪治理
- `deploy/ci/report_ci_issue.py` — `master` push 失败自动创建/更新脱敏 `ci-failure` GitHub Issue、恢复自动关单
- `deploy/ci/write_identity.py` — 写入 `identity.json`（含 `/run/.containerenv` 镜像 ID/digest）
- `deploy/ci/contract-check.sh` — 静态契约
- `deploy/ci/container-guard.sh` — 拒绝容器外执行
- `deploy/ci/checks.sh` — 唯一执行入口（磁盘/内存预检、结构化 JSONL 阶段指标、Bazel 构建测试）
- `deploy/ci/bazel-ci-config.json` — 固定 Bazel 启动/构建/测试参数与资源门槛
- `deploy/ci/proxy-bazelrc.sh` — 从环境变量派生 Bazel JVM 代理
- `deploy/ci/verify-results.py` — 结果证据核验
- `deploy/ci/reproduce.sh` — 在临时容器里复现检查，产物不落宿主
- `deploy/ci/tests/` — Python 3 标准库 `unittest` 契约单测套件
