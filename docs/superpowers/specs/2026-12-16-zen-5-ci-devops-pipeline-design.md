# ZEN-5：ZenAgent 端到端 CI 门禁管线 FRD 与技术设计

- **工单**：`ZEN-5`
- **日期**：2026-12-16
- **参考基线**：`video_maker` 成熟 Forgejo CI/CD 体系 + `ZenAgent` 现有容器化 Bazel CI（`.forgejo/workflows/ci.yml`、`deploy/ci/*`）
- **阶段目标**：完成 `02-Plan-Req` 需求规格与技术架构设计，供 Gate 1 评审后进入 `04-Dev` 实施（纯 DevOps/CI 管线与文档变更，无需 UI/前端设计）。

---

## 1. 背景与现状缺口

`ZenAgent`（GitHub `ZenWayne/ZenAgent`，Forgejo `wayne/zenagent`）已完成基础的 Forgejo 一次性任务容器编译与单元测试验证（`localhost/zen-ci:ubuntu24.04-bazel8.4.2`、`deploy/ci/checks.sh`、`deploy/ci/verify-results.py`），并建立起“禁止宿主机编译 + BEP/GTest XML 证据唯一性”硬红线。

但对照 `video_maker` 的 DevOps 交付闭环，仍存在以下 6 项核心缺口：

| 缺口领域 | ZenAgent 现状 | 目标能力（参考 `video_maker`） |
| --- | --- | --- |
| 主干同步 | 依赖人工 `git push forgejo` | GitHub `master` push 自动经 Tailscale 同步至 Forgejo `wayne/zenagent` |
| 合并前门禁 | Baton `zen` 项目未挂载 `hooks.pre_merge` | 接入 `deploy/ci/pre_merge_gate.py`，合并前自动门禁 + 主干红灯熔断 |
| 变更短路 | 改文档/README 也触发 ~15 分钟全量 C++ 编译测试 | `deploy/ci/change_classifier.py` 纯非业务改动秒级短路并留存审计日志 |
| 主干同树去重 | 合并前跑完、合入 `master` 后重复跑同一棵树 | `refs/ci-verified/ci/<tree_sha>` + `check_premerge_verified.py` 秒级短路 |
| 并发与可观测性 | 并发组未按事件隔离；缺内存预检与阶段耗时指标；`identity.json` 缺镜像 digest | `push` / `workflow_dispatch` 并发隔离；内存+磁盘预检；JSONL 阶段指标；记录容器镜像 ID/digest |
| 失败闭环 | `master` 变红无自动告警建单 | `deploy/ci/report_ci_issue.py` 自动创建/更新/恢复关闭脱敏 `ci-failure` GitHub Issue |

---

## 2. 约束与红线（严守 `AGENTS.md`）

1. **绝对禁止宿主机编译**：任何宿主机 checkout/worktree 均不得执行 `bazel`、`cmake`、`make`、`g++`、`gradle`；宿主残留产物不可作为验证证据。
2. **禁止放宽验证门槛**：不得为通过而放宽 `--jobs=2`、`--local_resources=memory=2048`、`--local_test_jobs=1`、`min_disk_gib`（≥ 6），不得删减 `//agentflow/...` / `//tests/unit/...` 测试目标或开启 `--cache_test_results`。
3. **证据唯一性**：非短路运行的结论必须以 `ci-source-identity`（`identity.json`）、`ci-bazel-evidence`（BEP + 非空 GTest XML + `test-report.json`）、`ci-log` 为唯一依据；短路运行同样必须产出可审计的 `ci-log` 与 `ci-source-identity`。
4. **范围边界**：Android arm64 交叉编译不纳入普通 CI；所有新增 CI 编排脚本统一使用 **Python 3 标准库**实现，不引入第三方 Python 依赖，不新增复杂 Shell 编排。
5. **凭据安全**：所有 Token、Basic Auth Header 严禁落盘、严禁打印明文；工作流中对派生 Base64 Header 使用 `::add-mask::`；Issue 报告日志必须脱敏 ANSI/Bearer/Basic/Key-Value 凭据。

---

## 3. 总体架构与端到端数据流

```mermaid
flowchart TD
    PR["GitHub PR 进入 Baton Merge Queue\n(behind_by == 0)"] --> Gate["Baton hooks.pre_merge\ndeploy/ci/pre_merge_gate.py"]
    Gate --> Health{"主干红灯熔断检查\nForgejo master status"}
    Health -- "红灯且无 ci-fix/hotfix" --> BlockRed["阻断合并 (exit 2)"]
    Health -- "绿灯或豁免" --> Diff["计算 base_sha..head_sha 差异\nchange_classifier.py"]
    Diff -- "纯 non_business / 空差异" --> ShortGate["秒级放行 (exit 0)\n不推 verified ref"]
    Diff -- "含 ci_contract / cpp / 未知路径" --> SyncRef["推送 refs/pre-merge/{pr,base}-*"]
    SyncRef --> Dispatch["复用或派发 Forgejo ci.yml\nclassification_mode=scoped"]
    Dispatch --> Poll{"轮询终态\n(fail-fast + 清理临时 ref)"}
    Poll -- "失败/超时" --> BlockFail["取消在途任务并阻断合并 (exit 1/124)"]
    Poll -- "通过" --> MarkTree["推送 refs/ci-verified/ci/<tree_sha>"]
    MarkTree --> Merge["Baton Squash Merge 至 GitHub master"]
    Merge --> SyncGH["GitHub Actions\nsync-master-to-forgejo.yml"]
    SyncGH --> ForgejoPush["Forgejo master push 触发 ci.yml"]
    ForgejoPush --> PremergeCheck{"check_premerge_verified.py\nHEAD^{tree} 命中?"}
    PremergeCheck -- "命中" --> ShortMaster["秒级绿灯 + 上传审计日志/identity"]
    PremergeCheck -- "未命中 (人工直合/未标记)" --> ClassifyMaster{"change_classifier.py"}
    ClassifyMaster -- "纯 non_business" --> ShortMaster
    ClassifyMaster -- "ci_contract only" --> QualityOnly["仅执行 quality\n(contract-check + unittest)"]
    ClassifyMaster -- "含 cpp / 未知路径" --> FullCI["执行 quality + verify\n(Bazel build + unit test + BEP/XML)"]
    ShortMaster --> Report["report job\nreport_ci_issue.py"]
    QualityOnly --> Report
    FullCI --> Report
    Report --> Issue["失败创建/更新 ci-failure Issue\n恢复自动关闭 / 忽略 cancelled"]
```

---

## 4. Phase 1 详细功能规格（必须交付）

### 4.1 GitHub → Forgejo 主干自动同步

- **文件**：`.github/workflows/sync-master-to-forgejo.yml`
- **触发条件**：`push`（`branches: [master]`）与 `workflow_dispatch`
- **权限**：`contents: read`
- **并发控制**：`group: sync-master-to-forgejo`，`cancel-in-progress: false`（串行推送，避免乱序覆盖）
- **关键步骤**：
  1. `actions/checkout@v4`（`fetch-depth: 0`，显式设置 `submodules: false` 避免触碰 gitlink）。
  2. `tailscale/github-action@v3`（`oauth-client-id: ${{ secrets.TS_OAUTH_CLIENT_ID }}`、`oauth-secret: ${{ secrets.TS_OAUTH_SECRET }}`、`tags: tag:gh-sync`）。
  3. 推送 `HEAD:refs/heads/master` 至 `http://100.121.231.24:3001/wayne/zenagent.git`：
     - 构造 `AUTH_HEADER=$(printf '%s:%s' "$FORGEJO_USER" "$FORGEJO_TOKEN" | base64 -w0)`；
     - 必须先执行 `echo "::add-mask::${AUTH_HEADER}"` 掩码，再通过 `git -c "http.${FORGEJO_HOST}/.extraHeader=Authorization: Basic ${AUTH_HEADER}" push` 推送。

### 4.2 变更分类与纯非业务短路（`deploy/ci/change_classifier.py`）

- **实现约束**：纯 Python 3 标准库，支持作为模块被 `pre_merge_gate.py` 导入，也支持 CLI 在容器内运行。
- **差异获取**：
  - 校验 `base_sha` 为 40 位小写十六进制且非全零 `0000...`；
  - 执行 `git -c core.quotePath=false -C <source> rev-parse --verify --quiet <base>^{commit}`；
  - 执行 `git -c core.quotePath=false -C <source> diff --no-renames --name-only <base>..HEAD`。
- **路径分类矩阵**（按业务优先于非业务白名单顺序判定）：

| 类别 | 匹配规则 | 产出域 (`domains`) | 执行范围 |
| --- | --- | --- | --- |
| 构建输入级 CI 文件 | `.forgejo/workflows/ci.yml`、`deploy/ci/Containerfile`、`deploy/ci/bazel-ci-config.json`、`deploy/ci/checks.sh`、`deploy/ci/container-guard.sh`、`deploy/ci/proxy-bazelrc.sh`、`deploy/ci/verify-results.py` | `ci_contract`, `cpp` | `quality` + `verify` |
| 其他 CI 编排与契约文件 | `deploy/ci/**`（除上述外，如 `contract-check.sh`、`change_classifier.py`、`check_premerge_verified.py`、`pre_merge_gate.py`、`report_ci_issue.py`、`reproduce.sh`、`deploy/ci/tests/**`）与 `.forgejo/workflows/**` | `ci_contract` | 仅 `quality`（静态契约 + Python `unittest`） |
| C++/Bazel/核心代码 | `agentflow/`、`tests/`、`proto/`、`jni/`、`kotlin/`、`third_party/`、`bazel/`、`.bcr-override/`、`cmake/`、`examples/`、`android-inference/`、`LiteRT-LM/`、`BUILD.bazel`、`MODULE.bazel`、`MODULE.bazel.lock`、`.bazelrc`、`.bazelversion`、`CMakeLists.txt`、`build_jni_arm64.sh` | `cpp` | `quality` + `verify` |
| 纯非业务白名单 | 前缀：`docs/`、`design/`、`.github/`、`.claude/`、`.agents/`、`.devcontainer/`；精确文件：`AGENTS.md`、`CLAUDE.md`、`README.md`、`TODO.md`、`.gitignore`、`.gitmodules`；根目录后缀（不含 `/`）：`.md`、`.png` | `non_business` | 短路绿灯（`skip_all=true`） |
| 未知路径 | 不命中以上任何规则 | `ci_contract`, `cpp`（`fallback=true`） | 保守回退全量（`quality` + `verify`） |

- **Fail-Safe 保守回退条件**（任一满足即回退全量 `ci_contract,cpp`）：
  - `event_name != "push"` 且非（`event_name == "workflow_dispatch"` 且 `allow_dispatch_classification=true`）；
  - `forced == true`（force-push）；
  - `comparison_base` 缺失、全零、格式非法或提交不可达；
  - 存在任意未知路径。
- **输出约定**：
  - `GITHUB_OUTPUT`：`skip_all`（`true`/`false`）、`run_verify`（`true`/`false`）、`domains`（`none`/`ci_contract`/`cpp`/`ci_contract,cpp`/`all`）、`reason`；
  - `--skip-log <path>`：短路时写入 UTC 时间、`source_sha`、`base_sha`、`reason`、`changed_files_count` 与变更文件清单；
  - `stdout`：结构化 JSON（便于调试与单测断言）。

### 4.3 主干同树去重（`deploy/ci/check_premerge_verified.py`）

- **实现约束**：纯 Python 3 标准库。
- **标记引用规范**：`refs/ci-verified/ci/<tree_sha>`（`<tree_sha>` 为 40 位小写 `HEAD^{tree}`）。
- **激活条件**：仅当 `event_name == "push"` 且 `ref in ("refs/heads/master", "refs/heads/main")` 时检查；`workflow_dispatch` 与其他分支一律返回 `premerge_verified=false`。
- **检查逻辑**：
  1. 本地解析 `HEAD` 与 `HEAD^{tree}`；
  2. 通过 `git -C <source> ls-remote -- <remote> refs/ci-verified/ci/<tree_sha>` 查询远端（使用 `FORGEJO_FETCH_TOKEN` + `FORGEJO_SERVER_URL` 构造 `GIT_CONFIG_COUNT=1` 认证头并 `::add-mask::`）；
  3. 命中合法 40 位 SHA → 输出 `premerge_verified=true`、`tree_sha`、`verified_commit`、`reason`，并在 `--skip-log` 写入审计日志；
  4. 未命中或网络/命令失败 → Fail-Safe 返回 `premerge_verified=false`，继续正常 CI。
- **正确性保证**：Baton Merge Queue 仅在 `behind_by == 0` 时调用 `pre_merge_gate.py`，Squash Merge 后 `master` 新提交的 `HEAD^{tree}` 与 PR `head_sha^{tree}` 完全一致；人工绕过 Merge Queue 直合 `master` 时不存在对应 `refs/ci-verified/ci/<tree_sha>`，自动执行完整 CI。

### 4.4 Baton Merge Queue 合并前门禁（`deploy/ci/pre_merge_gate.py`）

- **实现约束**：纯 Python 3 标准库；认证复用宿主机已有 `git`、`fj`、`gh` CLI。
- **默认参数**：
  - `forgejo_host`: `127.0.0.1:3001`
  - `forgejo_repo`: `wayne/zenagent`
  - `github_repo`: `ZenWayne/ZenAgent`
  - `base_branch`: `master`
  - `poll_interval_sec`: `10.0`
  - `timeout_sec`: `1680.0`（28 分钟，低于 Baton `pre_merge_timeout_sec: 1800` 留出 2 分钟清理余量；若后续编译耗时增长可同步调整 Baton 为 `2400`、脚本为 `2280`）
  - `allow_red_master_labels`: `("ci-fix", "hotfix")`
- **核心流程**：
  1. **参数校验**：校验 `BATON_HEAD_SHA` / `--head-sha`、`BATON_PR_NUMBER` / `--pr-number`、`BATON_BASE_BRANCH` / `--base-branch`。
  2. **主干红灯熔断**：调用 `fj api repos/wayne/zenagent/branches/<base_branch>` 与 `commits/<master_sha>/status`。若主干状态或最新上下文包含 `failure`/`failed`/`error`/`timed_out`/`cancelled`/`canceled`：
     - 除非传入 `--allow-red-master`（或 `PRE_MERGE_ALLOW_RED_MASTER=1`）或 PR 带有 `ci-fix` / `hotfix` 标签（`gh pr view --json labels`），否则打印失败上下文并直接返回 `exit 2` 阻断合并。
  3. **拉取差异并分类**：只读 `git fetch --no-tags origin <base_branch>` 及 `head_sha`（回退 `pull/<pr>/head`），计算 `base_sha = merge-base`、`tree_sha = head_sha^{tree}`、`changed_files`，调用 `classify_changes(changed_files, event_name="push", forced=False)`。
     - 若 `skip_all=True`：输出 JSON 摘要（`short_circuited: true`）并直接返回 `0`（不推 `refs/ci-verified`）。
  4. **同步临时引用**：`git push --force forgejo <head_sha>:refs/pre-merge/pr-<tag> <base_sha>:refs/pre-merge/base-<tag>`（`finally` 块始终清理）。
  5. **复用或派发 `ci.yml`**：
     - 查询最近 50 条 runs，若已有同 `head_sha` 的 `workflow_dispatch` `ci.yml`（`scope=all`）处于成功或活跃状态，直接复用；
     - 否则派发：`fj workflow run ci.yml --host <host> -R wayne/zenagent --ref <base_branch> -f source_ref=<head_sha> -f comparison_base=<base_sha> -f classification_mode=scoped -f scope=all`，并在 `30s` 内轮询定位 run ID（兼容 `fj` “could not find the triggered run” 提示）。
  6. **轮询终态（fail-fast）**：
     - 失败 → `fj run cancel` 取消在途任务（若有多任务扩展），可选回写 GitHub Commit Status，打印 run URL 并返回 `1`；
     - 超时 → 取消在途任务并返回 `124`；
     - 成功 → 推送 `refs/ci-verified/ci/<tree_sha>` 指向 `head_sha`（推送失败记 warning 不阻断），可选回写 GitHub Commit Status（`--report-github-status`，`context=forgejo/ci`），打印 JSON 摘要并返回 `0`。

### 4.5 `.forgejo/workflows/ci.yml`、资源准入与证据可观测性升级

1. **按事件隔离的并发组**：
   ```yaml
   concurrency:
     group: zenagent-ci-${{ github.event_name == 'workflow_dispatch' && format('dispatch-{0}', inputs.source_ref || github.sha) || 'push' }}
     cancel-in-progress: false
   ```
   - `master`/`main` push 归入 `zenagent-ci-push` 串行排队不取消，防止增量 diff 漏检及 Baton 将 `cancelled` 判红；
   - `workflow_dispatch` 按 `source_ref || github.sha` 隔离，不同 PR 与主干互不阻塞。

2. **工作流输入与 Job 拓扑**：
   - 新增 `workflow_dispatch.inputs`：`comparison_base`（string）、`classification_mode`（`choice: [conservative, scoped]`，默认 `conservative`）。
   - 保留 plain `git clone` + `git fetch` 绕过 gitlink 问题，并在所有 `git` 认证步骤增加 `::add-mask::`。
   - **Job 1: `quality`**（容器 `localhost/zen-ci:ubuntu24.04-bazel8.4.2`，超时 10 分钟）：
     - 克隆 `SOURCE_REF`，当 `CI_COMPARISON_BASE` 有效且非全零时按需浅拉取 `git -C source fetch --no-tags --depth=1 -- origin "$CI_COMPARISON_BASE" || true`；
     - 执行 `check_premerge_verified.py`（仅 `push` 到 `master`/`main`）与 `change_classifier.py`；
     - 输出 `premerge_verified`、`skip_all`、`run_verify`、`domains`、`reason`；
     - 非短路时执行 `bash deploy/ci/contract-check.sh` 与 `python3 -m unittest discover -s deploy/ci/tests -p 'test_*.py' -v`；
     - 短路或仅 `quality` 时，生成含 `image_id`/`image_digest` 与短路/分类元数据的 `identity.json` 并上传 `ci-log`、`ci-source-identity`。
   - **Job 2: `verify`**（`needs: quality`，`if: needs.quality.outputs.premerge_verified != 'true' && needs.quality.outputs.skip_all != 'true' && needs.quality.outputs.run_verify == 'true'`，超时 45 分钟）：
     - 克隆 `SOURCE_REF`，执行 `bash deploy/ci/checks.sh "$SCOPE"`；
     - 始终上传 `ci-log`、`ci-source-identity`、`ci-bazel-evidence`（含 `phase-metrics.jsonl`、`build.bep.jsonl`、`test.bep.jsonl`、`test-report.json`、`testlogs/`）。
   - **Job 3: `report`**（`needs: [quality, verify]`，`if: always() && github.event_name == 'push' && (github.ref == 'refs/heads/master' || github.ref == 'refs/heads/main')`，`continue-on-error: true`，容器 `localhost/zen-ci:ubuntu24.04-bazel8.4.2`，超时 5 分钟）：
     - 汇总终态：`quality` 或 `verify` 任一 `failure` → `failure`；否则任一 `cancelled` → `cancelled`；否则 `success`；
     - 失败时尽力下载 `ci-log` artifact 提取日志尾部；
     - 调用 `deploy/ci/report_ci_issue.py --workflow ci`。

3. **容器内内存 + 磁盘预检与结构化阶段耗时指标**：
   - `deploy/ci/bazel-ci-config.json` 新增 `min_memory_mib`（建议默认值 `1536` 或 `2048`；结合 3 GiB 容器上限与 `--local_resources=memory=2048`，默认设为 `2048`，`contract-check.sh` 校验其为整数且 `>= 1536`，并禁止工作流覆盖 `CI_MIN_MEMORY_MIB`）。
   - `checks.sh` 预检读取 `/proc/meminfo` 的 `MemAvailable`（MiB）与 cgroup v2 `/sys/fs/cgroup/memory.max` + `memory.current`（若存在且非 `max`），低于门槛立即失败退出。
   - `checks.sh` 在每个阶段（`preflight`、`build`、`verify_build`、`test`、`verify_test`、`total`）前后采集时间戳、可用磁盘（GiB）、可用内存（MiB），以追加 JSONL 形式写入 `$CI_RESULTS/phase-metrics.jsonl`，并随 `ci-bazel-evidence` 上传。

4. **跨仓 `compile.lock` 评估与资源准入设计**：
   - **现状分析**：`video_maker` 运行在 `k3s-local` 节点并通过宿主挂载 `CI_COORDINATION_DIR` 持有 `compile.lock`；`ZenAgent` 运行在 `linux-small` Podman 容器内，按 `docs/ci/platform.md` 与 `container-guard.sh` 设计当前不挂载额外宿主卷。
   - **落地策略**：
     - `checks.sh` 内建**可选协调锁支持**：当 Runner 显式注入 `CI_COORDINATION_DIR`（且目录位于 `CI_WORKSPACE` 之外、可写）时，在执行 Bazel `build`/`test` 前使用 `flock` 获取 `$CI_COORDINATION_DIR/compile.lock`（记录等待耗时至 `phase-metrics.jsonl`）；未配置时（如当前 `linux-small` 默认态或 `reproduce.sh`）平滑降级为单仓并发控制 + 容器内存/磁盘预检，不破坏 `container-guard.sh` 边界。
     - 在运维清单中给出可选的 `forgejo-runner` 卷挂载方案（将宿主协调目录只挂至容器 `/run/ci-coord`，与 `video_maker` 共享同一 `compile.lock`，避免多仓并发 C++ 编译触发 cgroup OOM）。

5. **`identity.json` 补齐镜像 ID / Digest**：
   - 在 `checks.sh` 与短路 `identity.json` 生成逻辑中，自动解析 Podman 注入容器的 `/run/.containerenv`（提取 `imageid="..."` 字段），辅以环境变量 `CI_IMAGE_DIGEST` 回退：
     - `image`: `CI_IMAGE`（如 `zen-ci:ubuntu24.04-bazel8.4.2`）
     - `image_id`: `/run/.containerenv` 中的 `imageid`（若不可得则 `"unknown"`）
     - `image_digest`: 优先 `CI_IMAGE_DIGEST`，其次当 `image_id` 为 64 位十六进制时规范化为 `sha256:<image_id>`，否则 `"unknown"`
   - 无需重建镜像即可立即生效，彻底消除 `docs/ci/platform.md` 已登记的“镜像静默重建不可观测”缺口。

### 4.6 主干 CI 失败自动建单与恢复自动关单（`deploy/ci/report_ci_issue.py`）

- 纯 Python 3 标准库，默认目标仓库 `ZenWayne/ZenAgent`，默认标签 `ci-failure`，默认日志尾部 60 行 / 4000 字符。
- 隐藏标记 `<!-- ci-failure-workflow:ci -->` 用于查找同工作流未关闭 Issue：
  - `failure`：脱敏 ANSI、`Bearer`/`Basic`、密钥赋值与反引号后，无 open Issue 则创建 `[CI] master ci failed (<short_sha>)`，已有则追加评论；
  - `success`：存在 open Issue 则评论恢复提交与 Forgejo run 链接并关闭（`state_reason=completed`）；无则 noop；
  - `cancelled` 或其他非终态：直接忽略（exit 0）；
  - 缺少 `GH_ISSUE_TOKEN`：打印提示并安全跳过（exit 0）。

### 4.7 契约单测与文档同步

- 新增 `deploy/ci/tests/` 单元测试套件（纯 `unittest` + `unittest.mock`，零外部依赖，零宿主机编译）：
  - `test_change_classifier.py`
  - `test_check_premerge_verified.py`
  - `test_pre_merge_gate.py`
  - `test_report_ci_issue.py`
- 同步更新 `docs/ci/README.md`、`docs/ci/operations.md`、`docs/ci/platform.md`：
  - 修正过时的 `ci/forgejo-ci` 默认分支与纯手动派发说明；
  - 补全自动同步、Merge Queue 门禁、短路/去重规则、Issue 闭环、指标与运维配置说明。

---

## 5. Phase 2：编译加速演进规划（可选独立开关，不阻塞 Phase 1）

在严格守住 `--nocache_test_results` 与 BEP/GTest XML 真实执行门槛的前提下，预留两档演进路径（默认均关闭，由显式环境变量开关控制）：

1. **只读 `--repository_cache` 开关**：
   - 当 Runner 挂载只读外部依赖缓存目录并设置 `CI_BAZEL_REPO_CACHE_DIR` 时，`checks.sh` 追加 `--repository_cache=<dir>`，加速 BCR 模块与预编译依赖拉取，不缓存任何编译/测试动作。
2. **复用 `video_maker` `zen-bazel-cache`（Envoy OIDC + `bazel-remote`）开关**：
   - 当配置仓库变量 `CI_ZEN_CACHE_URL`、`CI_ZEN_CACHE_CA_B64` 且开启 `enable-openid-connect: true` 时：
     - 普通 `workflow_dispatch` / PR 任务以只读模式（`--remote_upload_local_results=false`）消费远端构建缓存；
     - 仅受保护 `master` push 任务允许写入；
     - `test` 阶段继续强制 `--nocache_test_results` 且 `verify-results.py` 继续拒绝任何 `cachedLocally` / `totalNumCached > 0` 结果。

---

## 6. 宿主机运维启用清单（交付随附，不写明文凭据进仓库）

1. **GitHub 仓库 Secrets（`ZenWayne/ZenAgent`）**：
   - `TS_OAUTH_CLIENT_ID`：Tailscale OAuth Client ID（授权 `tag:gh-sync`）
   - `TS_OAUTH_SECRET`：Tailscale OAuth Client Secret
   - `FORGEJO_TOKEN`：Forgejo `wayne` 用户具有 `wayne/zenagent` 写权限的 Access Token
2. **Forgejo 仓库设置（`wayne/zenagent`）**：
   - 确认默认分支已切换为 `master`（替代历史 `ci/forgejo-ci`）；
   - 配置 Actions Secret：`GH_ISSUE_TOKEN`（GitHub PAT，仅需 `ZenWayne/ZenAgent` `issues: write` 权限）。
3. **Baton 宿主机配置**：
   - `~/.config/baton/config.yaml` 中 `projects[name=zen]` 增加：
     ```yaml
     timeouts:
       pre_merge_timeout_sec: 1800
     hooks:
       pre_merge:
       - python3
       - deploy/ci/pre_merge_gate.py
     ```
   - `~/.config/baton/runner.yaml` 中 `projects.zen` 确认 `pre_merge_timeout_sec: 1800` 并增加：
     ```yaml
     pre_merge_hook:
     - python3
     - deploy/ci/pre_merge_gate.py
     ```
   - 重载/重启 Baton 服务后，通过干跑验证 `python3 deploy/ci/pre_merge_gate.py --help`。
4. **可选 `compile.lock` 共享挂载**：
   - 如需跨仓串行化 `video_maker` 与 `ZenAgent` 的 C++ 编译，在 `forgejo-runner` 的 `linux-small` 容器挂载配置中增加宿主协调目录映射至 `/run/ci-coord` 并注入 `CI_COORDINATION_DIR=/run/ci-coord`。

---

## 7. 验收标准映射

| 验收项 | 对应交付物 | 验证方式 |
| --- | --- | --- |
| 1. 自动同步 | `.github/workflows/sync-master-to-forgejo.yml` | YAML 语法/契约校验 + 合并后验证 GitHub `master` push 自动同步至 Forgejo `wayne/zenagent` 且 SHA 一致 |
| 2. 变更短路 | `deploy/ci/change_classifier.py` + `ci.yml` + `pre_merge_gate.py` | `test_change_classifier.py` 全覆盖 + Forgejo `workflow_dispatch` (`classification_mode=scoped`) 实测 |
| 3. 合并前门禁与同树去重 | `deploy/ci/pre_merge_gate.py` + `deploy/ci/check_premerge_verified.py` + `ci.yml` | `test_pre_merge_gate.py` / `test_check_premerge_verified.py` 全绿 + Baton 挂载后合入实测 |
| 4. 失败闭环 | `deploy/ci/report_ci_issue.py` + `ci.yml` `report` job | `test_report_ci_issue.py` 脱敏/建单/评论/关单/忽略 `cancelled` 全绿 |
| 5. 可观测与契约 | `checks.sh`（内存预检 + JSONL 指标 + `image_id`/`image_digest`）+ `deploy/ci/tests/` | `quality` job 全绿 + 核验 `ci-source-identity` 与 `phase-metrics.jsonl` |
| 6. 全量验证 | 目标 SHA 完整跑通 Forgejo `ci.yml` (`scope=all`) | 核验 `ci-source-identity`、`ci-bazel-evidence`（BEP + GTest XML）、`ci-log`，全程零宿主机编译 |
