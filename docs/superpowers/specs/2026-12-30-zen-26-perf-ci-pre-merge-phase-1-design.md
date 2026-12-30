# ZEN-26：[Phase 1] C++ CI 切流 `k3s-cpp` 专池、单 Job 浅克隆收敛、并行 GTest 与 Scoped `rdeps` 选测 FRD 与实施计划

- **工单**：`ZEN-26`
- **日期**：2026-12-30
- **仓库**：`zen`（C++20 / Bazel 8.4.2 / Forgejo Actions + K3s `vm-ci`）
- **需求类型**：CI/CD 基础设施与合并前门禁性能优化（`.forgejo/workflows/`、`deploy/ci/`、`docs/ci/`）
- **`needs_design` 判定**：`false` — 纯后端 CI 工作流、K3s Job 调度、Bazel 构建测试编排与 Baton `pre_merge` 门禁脚本改造，不涉及任何前端页面、UI 组件交互、视觉布局或原型设计；Gate 1 审批通过后直接进入 `04-Dev` 实施。

---

## 1. 背景与实测瓶颈

对 `wayne/zenagent`（`zen`）近期 Forgejo CI 与 Merge Queue 运行数据及代码现状调研，存在 4 项核心瓶颈：

1. **跨仓 Runner 槽位踩踏（P0）**：
   - 经 `kubectl` 实测，K3s `vm-ci` 命名空间已运行 `deployment/forgejo-runner-cpp`（`1/1 Running`，`FORGEJO_RUNNER_POOL=cpp`，`FORGEJO_RUNNER_LABELS=k3s-cpp:host,k3s-bazel:host`），且 `RoleBinding/vm-ci-runner` 已将 `Role/vm-ci-runner`（`batch/jobs`、`pods`、`pods/log`、`pods/exec`、`configmaps`、`secrets`、`events`、`networkpolicies`）同时绑定给 `vm-ci/forgejo-runner` 与 `vm-ci/forgejo-runner-cpp`；同命名空间 `vm-ci-deps-cache` PVC（`4Gi`、`Bound`）亦已就绪。
   - 但 `.forgejo/workflows/quality.yml`、`.forgejo/workflows/nightly-coverage.yml` 及 `deploy/ci/pre_merge_gate.py` 默认仍路由至 `k3s-local`（常规池 `capacity=2`），导致耗时 12～22 分钟的 C++ 编译与 `nightly-coverage` 持续占用 `k3s-local`，与 `video_maker` 产生严重跨仓排队踩踏。
2. **多 Job 调度开销与全量重复 `git clone`**：
   - `.forgejo/workflows/quality.yml` 当前拆分为 `classify` → `verify` → `quality`（外加 `master` push 的 `report`），跨 Job 需重复排队并在 `classify` 与 `verify` 中各自执行一次**无 `--depth=1` 的全量 `git clone`**；即便是 `premerge_verified` 或 `skip_all` 秒退场景，也要多调度一次 `quality` 聚合 Job。
   - `quality.yml`（`workflow_dispatch`）单次成功实测耗时 **P50 = `733s`（12.2 分钟）、P90 = `1122s`（18.7 分钟）**。
3. **双次 `--batch` JVM 冷启动、单核串行单测与 `pre_merge` 全量跑测**：
   - `deploy/ci/bazel-ci-config.json` 的 `startup_options` 启用 `--batch`，`deploy/ci/checks.sh all` 先执行 `bazel --batch build //agentflow/...`（退出 JVM），再执行 `bazel --batch test //tests/unit/...`（冷启动 JVM 并重建完整 Skyframe 分析图）。
   - `deploy/ci/bazel-ci-config.json` 的 `test_options` 硬编码 `--local_test_jobs=1`（`deploy/ci/k3s_ci_job.py` 的 diff/nightly coverage 亦为 `--local_test_jobs=1`），在 `4 CPU` 限额的隔离容器内强制所有 GTest 单元测试单线程串行运行。
   - 局部叶子模块改动在 `pre_merge`（`classification_mode=scoped`）下仍执行全量 `//agentflow/...` 与 `//tests/unit/...`。
4. **`pre_merge_gate.py` 信号取消与僵尸停滞回收缺口**：
   - `deploy/ci/pre_merge_gate.py` 尚未注册 `SIGTERM`/`SIGINT` 优雅拦截，被 Baton 中断时无法主动调用 `fj run cancel` 回收在途 Forgejo run 与临时 `refs/pre-merge/*`。
   - 缺少 `running` 状态停滞检测（僵尸 run 卡死直到总超时 `1680s`），且外部取消（`cancelled`/`canceled`）与普通代码失败混为一谈均返回 `1`，未对齐 `EX_TEMPFAIL(75)` 退出码契约，导致 Baton 误耗 CI 修复次数。

---

## 2. 目标、非目标与硬约束

### 2.1 本单交付目标（Phase 1）

1. **切流 C++ Bazel 任务至 `k3s-cpp` 专池**：
   - 将 `.forgejo/workflows/quality.yml`、`.forgejo/workflows/nightly-coverage.yml` 默认 `runner` 从 `k3s-local` 切换为 `k3s-cpp`（保留 `inputs.runner` 覆盖能力）；
   - 在 `deploy/ci/pre_merge_gate.py` 新增 `--runner` / `PRE_MERGE_RUNNER`（默认 `k3s-cpp`），派发 `quality.yml` 时显式传递 `-f runner=<runner>`；
   - 验证 `forgejo-runner-cpp` 调度隔离 K3s Job、挂载 `vm-ci-deps-cache` PVC 及 `zen-bazel-cache` OIDC 读写探针正常。
2. **`quality.yml` 单 Job 浅克隆收敛**：
   - 将原 `classify`、`verify`、`quality` 三个 Job 合并为单一 Job `quality`（`name: quality`、`enable-openid-connect: true`、`runs-on: ${{ inputs.runner || 'k3s-cpp' }}`、`timeout-minutes: 45`）；保留仅在 `master`/`main` push 触发的 `report` Job（`needs: [quality]`）。
   - `quality.yml`（及 `nightly-coverage.yml`）源码克隆收敛为 `--depth=1` 浅克隆 + `--depth=1` 浅拉取 `SOURCE_REF` 与按需浅拉取 `CI_COMPARISON_BASE`（已核实 `change_classifier.py`、`doc_checks.py`、`coverage_diff.py` 均使用双点 `git diff <base>..HEAD`，与浅克隆完全兼容）。
   - 命中 `premerge_verified == 'true'` 或 `skip_all == 'true'` 时跳过后续步骤并直接留存 `ci-log` 与 `ci-source-identity`，零跨 Job 调度与二次 clone。
3. **单次 Bazel 分析图 + GTest 并行执行 + `pre_merge` Scoped `rdeps` 选测**：
   - 移除 `deploy/ci/bazel-ci-config.json` 中 `startup_options` 的 `--batch`，在隔离容器生命周期内复用单个驻留 Bazel Server 并在 `checks.sh` 通过 `trap` 退出时执行 `bazel shutdown`；`checks.sh all` 合并为单次 `bazel test --build_tests_only=false <build_targets...> <test_targets...>`，消除双次 JVM 冷启动与重复 Skyframe 分析；
   - 将 `deploy/ci/bazel-ci-config.json`（及 `k3s_ci_job.py` coverage 命令）中的 `--local_test_jobs` 从 `1` 提升至 `4`；
   - 新增 `deploy/ci/bazel_target_selector.py`，在 `workflow_dispatch` 且 `classification_mode=scoped` 且 `CI_COMPARISON_BASE` 可达、未触及全局构建/工具链/CI 配置时，通过 `bazel query` `rdeps` 精准计算受变更文件影响的 `//agentflow/...` 与 `//tests/unit/...` 目标集，并将选测证据写入 `$CI_RESULTS/target-selection.json` 随 `ci-bazel-evidence` 上传；任何异常、空测试集或全局变更一律 Fail-Closed 回退全量。
4. **`pre_merge_gate.py` 信号清理、停滞检测与 `EX_TEMPFAIL(75)` 对齐**：
   - 补齐 `SIGTERM`/`SIGINT` 优雅拦截，主动调用 `fj run cancel` 取消本批次活跃 Forgejo run 并清理临时 `refs/pre-merge/*`，返回 `75`；
   - 增加 `running` 状态停滞检测（默认 `300s`，结合 Forgejo API `updated` 字段与 `fj run logs` 指纹），确认停滞后取消 run 并返回 `75`；
   - 将外部取消状态（`cancelled`/`canceled`）与代码失败（`1`）区分，统一返回 `75`（`EX_TEMPFAIL`）。

### 2.2 非目标（Non-Goals）

- 不修改 K3s 集群侧 `forgejo-runner-cpp` / `vm-ci-runner` RBAC / `zen-bazel-cache` 基础设施配置（已通过 `kubectl` 验证全部就绪）。
- 不调整隔离 K3s Job 容器资源上限（保持 `3Gi` 内存、`4` CPU、`--jobs=2`、`--local_resources=memory=2048`、JVM `-Xmx1g`）。
- 不修改 `video_maker` 仓库或其他下游仓库的 workflow / Baton 配置。
- 不调整 `nightly-coverage.yml` 的全量覆盖率范围或定时触发策略（仅切流 `k3s-cpp`、浅克隆与 `--local_test_jobs=4`）。
- 不涉及任何前端页面、UI 或视觉改动。

### 2.3 硬约束与红线

- **`forgejo-ci-only` 宿主禁编红线**：严禁在宿主机运行 `bazel`/`cmake`/`g++`；所有 C++ 编译与单测仅在 Forgejo CI 隔离 K3s Job 或 `bash deploy/ci/reproduce.sh` 容器内执行。
- **主干与门禁契约零回归**：
  - `quality.yml` 必须保留名称精确为 `quality` 的 Job，且 `master`/`main` push 保持 `cancel-in-progress: false`，禁止 workflow 级 `paths`/`paths-ignore`；
  - 保持 `--nocache_test_results`、`--modify_execution_info=^TestRunner$=+no-cache`、`--disk_cache=`、`verify-results.py` 非空 GTest XML 与防缓存校验；
  - 保持 `refs/ci-verified/quality/<tree_sha>` 主干同树短路契约。

---

## 3. 详细技术设计

### 3.1 切流 `k3s-cpp` 专池

- `.forgejo/workflows/quality.yml`：
  - `on.workflow_dispatch.inputs.runner.default` 由 `k3s-local` 改为 `k3s-cpp`；
  - `quality` 与 `report` Job 的 `runs-on` 均为 `${{ inputs.runner || 'k3s-cpp' }}`。
- `.forgejo/workflows/nightly-coverage.yml`：
  - `on.workflow_dispatch.inputs.runner.default` 由 `k3s-local` 改为 `k3s-cpp`；
  - `nightly-coverage` Job 的 `runs-on` 改为 `${{ inputs.runner || 'k3s-cpp' }}`。
- `deploy/ci/pre_merge_gate.py`：
  - 新增 `DEFAULT_RUNNER = "k3s-cpp"`；
  - `GateConfig` 新增 `runner: str = DEFAULT_RUNNER`；
  - `build_parser()` 新增 `--runner`（默认 `os.environ.get("PRE_MERGE_RUNNER") or DEFAULT_RUNNER`）；
  - `_dispatch_workflow()` 在 `fj workflow run quality.yml ...` 中追加 `-f runner={cfg.runner}`（非空时传递）。

### 3.2 `quality.yml` 单 Job 浅克隆收敛

将原 `classify` + `verify` + `quality` 三个 Job 收敛为单一 Job `quality`：

```yaml
jobs:
  quality:
    name: quality
    enable-openid-connect: true
    runs-on: ${{ inputs.runner || 'k3s-cpp' }}
    timeout-minutes: 45
    outputs:
      premerge_verified: ${{ steps.premerge.outputs.premerge_verified || 'false' }}
      skip_all: ${{ steps.classify.outputs.skip_all || 'false' }}
      run_verify: ${{ steps.classify.outputs.run_verify || 'true' }}
      domains: ${{ steps.classify.outputs.domains || 'all' }}
      reason: ${{ steps.premerge.outputs.premerge_verified == 'true' && steps.premerge.outputs.reason || steps.classify.outputs.reason || '' }}
```

顺序 Steps 设计：
1. **浅克隆源码**：`git clone --quiet --no-tags --depth=1` + `git -C source fetch --quiet --no-tags --depth=1 origin "$SOURCE_REF"` + `checkout --detach "$SOURCE_REF"`。
2. **按需浅拉取比较基线**：当 `CI_COMPARISON_BASE` 非空且非全零时，`timeout 60 git -C source fetch --quiet --no-tags --depth=1 -- origin "$CI_COMPARISON_BASE" || true`。
3. **主干同树去重**（`id: premerge`，仅 `push` 到 `master`/`main` 执行 `check_premerge_verified.py`）。
4. **变更分类**（`id: classify`，当 `premerge_verified != 'true'` 执行 `change_classifier.py`）。
5. **纯文档短路检查**（当 `premerge_verified != 'true' && skip_all == 'true'` 执行 `doc_checks.py`）。
6. **静态契约与 Python 单测**（当 `premerge_verified != 'true' && skip_all != 'true'` 执行 `contract-check.sh --lite` 与 `unittest discover -s deploy/ci/tests`）。
7. **隔离 K3s Job 执行 Bazel 构建与单测**（当 `premerge_verified != 'true' && skip_all != 'true' && run_verify == 'true'` 执行 `k3s_ci_job.py --mode quality --scope "$SCOPE"`）：
   - 透传 `CI_CLASSIFICATION_MODE`（`${{ inputs.classification_mode || 'conservative' }}`）与 `CI_TARGET_SELECTION_MODE`（当 `github.event_name == 'workflow_dispatch' && inputs.classification_mode == 'scoped'` 时为 `scoped`，否则 `full`）。
8. **写入 `identity.json`（短路或未执行 `k3s_ci_job.py` / 提前失败时兜底）**：仅当 `results/identity.json` 不存在时写入，避免覆盖容器内产出的带镜像摘要的 `identity.json`。
9. **上传 Artifacts（`if: always()`）**：
   - `ci-log`（`results/ci.log`）
   - `ci-source-identity`（`results/identity.json`）
   - `ci-bazel-evidence`（仅当执行了 `verify` 或对应文件存在时上传，新增 `results/target-selection.json` 与 `results/all.bep.jsonl` / `results/all-cache-report.json`，保留既有 `build.bep.jsonl`、`test.bep.jsonl`、`test-report.json`、`phase-metrics.jsonl`、`testlogs/`、`diff-coverage.*`）。

`report` Job 调整：
- `needs: [quality]`，`if: always() && github.event_name == 'push' && (github.ref == 'refs/heads/master' || github.ref == 'refs/heads/main')`；
- 依据 `needs.quality.result`、`needs.quality.outputs.premerge_verified`、`needs.quality.outputs.skip_all`、`needs.quality.outputs.run_verify` 精确映射 `overall`（`failure` / `cancelled` / `success` / `skipped`），保持“非业务或纯 `ci_contract` 短路不误关既有 `master` 红灯 issue”的语义不变。

### 3.3 单次 Bazel 分析图 + GTest 并行执行 + Scoped `rdeps` 选测

#### 3.3.1 `deploy/ci/bazel-ci-config.json` 与 `deploy/ci/checks.sh`

- `bazel-ci-config.json`：
  - `startup_options`：移除 `"--batch"`，保留 `"--nosystem_rc"`、`"--nohome_rc"`、`"--host_jvm_args=-Xmx1g"`、`"--host_jvm_args=-XX:ActiveProcessorCount=4"`；
  - `test_options`：将 `"--local_test_jobs=1"` 提升至 `"--local_test_jobs=4"`，保留 `--jobs=2`、`--local_resources=memory=2048`、`--nocache_test_results`、`--modify_execution_info=^TestRunner$=+no-cache`、`--runs_per_test=1`、`--flaky_test_attempts=1`、`--test_output=errors`、`--test_summary=detailed`。
- `checks.sh` 驻留 Server 与退出回收：
  - 在配置好 `bazel_cmd` 后注册 `trap cleanup_bazel_server EXIT`（同时在 `compile_lock_fd` 释放前执行 `bazel --output_user_root="$scratch/bazel" ... shutdown >/dev/null 2>&1 || true`），确保隔离容器退出前干净释放 JVM 且不泄露锁。
- `checks.sh all` 单次合并执行（`run_all`）：
  - 合并 `build_options` 与 `test_options`（去重，确保同时携带 `--verbose_failures`、所有防缓存参数、`--disk_cache=`、`--repository_cache=...` 与 `--build_tests_only=false`）；
  - 单次执行：
    ```bash
    "${bazel_cmd[@]}" test --build_tests_only=false \
      "${all_targets[@]}" \
      "${all_options[@]}" \
      "${extra_opts[@]}" \
      "--build_event_json_file=$bep"
    ```
  - 证据与校验兼容：
    - BEP 输出至 `$results/test.bep.jsonl`（同时建立 `$results/build.bep.jsonl` 指向/复制同一文件，兼容所有下游读取两份 BEP 的工具）；
    - 执行日志汇总写入 `$results/test-cache-report.json`（及 `$results/build-cache-report.json` 兼容副本）；
    - 对同一份 BEP 依次运行 `verify-results.py build` 与 `verify-results.py test --testlogs=... --xml-out=... --report=$results/test-report.json`，同时校验 `buildFinished` + `targetCompleted` + 编译动作 + 非空 GTest XML + 非缓存测试结果；
    - 保留 `checks.sh build` 与 `checks.sh test` 独立入口兼容（复用同一目标选择结果与驻留 Server）。

#### 3.3.2 `deploy/ci/bazel_target_selector.py`（Scoped `rdeps` 选测引擎）

新增纯 Python 3 标准库模块 `deploy/ci/bazel_target_selector.py`，暴露 CLI 与可单测函数 `select_targets(...)`：

- **输入**：`--workspace`、`--base-sha`、`--mode`（`full` | `scoped`）、`--scope`（`build` | `test` | `all`）、`--bazel-cmd-json`（供执行 `bazel query` 复用同一 `output_user_root` 与 `bazelrc`）、`--output`（输出 `$CI_RESULTS/target-selection.json`）。
- **全局回退规则（Fail-Closed）**：
  - `mode != "scoped"`、`base_sha` 缺失/非法/不可达、或 `git diff --no-renames --name-only <base>..HEAD` 失败/为空 → 回退全量（`//agentflow/...`、`//tests/unit/...`）。
  - 任一变更路径命中全局触发集合 → 回退全量：
    - 精确路径：`MODULE.bazel`、`MODULE.bazel.lock`、`WORKSPACE`、`WORKSPACE.bazel`、`.bazelrc`、`BUILD`、`BUILD.bazel`、`.bazelversion`
    - 前缀：`bazel/`、`.bcr-override/`、`third_party/`、`deploy/ci/`、`.forgejo/`
    - 任意 `*.bzl` 文件
  - 过滤 `change_classifier.classify_path()` 判定的 `non_business` 路径；若剩余业务文件为空 → 回退全量（正常情况下已被 `classify` 短路，此处作为防呆兜底）。
- **文件到 Bazel 标签映射**：
  - 对于每个业务变更文件 `p`：
    - 若 basename 为 `BUILD` 或 `BUILD.bazel`：映射为 `//<dir>:all`（根目录已在全局规则回退）；
    - 若文件存在于 `HEAD`：向上查找最近含 `BUILD`/`BUILD.bazel` 的目录作为 `pkg`，映射为 `//<pkg>:<rel_to_pkg>`；
    - 若文件在 `HEAD` 已被删除：若其原所在目录（或最近祖先）仍存在 `BUILD`/`BUILD.bazel`，映射为 `//<pkg>:all`；否则回退全量。
- **`rdeps` 查询**：
  - 使用单次或两次受限查询（带 `query_timeout_sec=90`）：
    - `kind("rule", rdeps(//agentflow/..., set(<labels...>)))`
    - `kind(".*_test rule", rdeps(//tests/unit/..., set(<labels...>)))`
  - **兜底与验证**：
    - 任一 `bazel query` 非零退出或超时 → 回退全量；
    - 当 `scope in ("test", "all")` 且受影响测试目标集为空 → 回退全量（确保 `verify-results.py test` 始终观测到真实 GTest 执行，同时覆盖缺乏直接单测依赖的变更）；
    - 当 `scope == "build"` 且受影响构建目标集为空 → 回退全量；
    - 若仅改动 `tests/unit/**` 导致 `build_targets` 为空但 `test_targets` 非空（`scope == "all"`）：单次 `bazel test --build_tests_only=false <test_targets...>` 会自动编译被测 `//agentflow` 依赖与测试本身，满足 `verify-results.py build` 与 `test` 双重校验。
- **构建证据输出（`$CI_RESULTS/target-selection.json`）**：
  ```json
  {
    "schema_version": 1,
    "requested_mode": "scoped",
    "effective_mode": "scoped",
    "scope": "all",
    "base_sha": "<40-char>",
    "changed_files": ["agentflow/core/cancel.cc"],
    "mapped_labels": ["//agentflow/core:cancel.cc"],
    "build_targets": ["//agentflow/core:cancel", "..."],
    "test_targets": ["//tests/unit/core:cancel_test"],
    "fallback": false,
    "fallback_reason": "",
    "query_duration_sec": 1.42
  }
  ```
- **透传链路**：
  - `deploy/ci/k3s_ci_job.py` 的 `PASSTHROUGH_ENV_KEYS` 新增 `"CI_CLASSIFICATION_MODE"`、`"CI_TARGET_SELECTION_MODE"`；
  - `deploy/ci/change_classifier.py` 的 `BUILD_INPUT_CI_FILES` 新增 `"deploy/ci/bazel_target_selector.py"`。

### 3.4 `pre_merge_gate.py` 信号清理、停滞检测与 `EX_TEMPFAIL(75)` 对齐

1. **退出码契约**：
   - `0`：通过；
   - `1`：代码/单测/契约/文档检查真实失败或参数错误；
   - `2`：主干红灯熔断（保持不变）；
   - `75`（`EX_TEMPFAIL`）：外部中断（`SIGTERM`/`SIGINT`）、`running` 僵尸停滞、Forgejo run 外部取消（`cancelled`/`canceled`），供 Baton 退避重试而不消耗 CI 修复次数；
   - `124`：总超时（保持既有契约与单测兼容）。
2. **`SIGTERM`/`SIGINT` 优雅拦截**：
   - 定义内部异常 `_GateInterrupted(Exception)`（携带 `signum: int`）；
   - `execute_gate(..., install_signals: bool = True)` 在进入同步/轮询阶段前安装 `SIGTERM`/`SIGINT` 处理器（防重入），在 `finally` 中恢复原处理器；
   - 捕获 `_GateInterrupted` 时：调用 `_cancel_run_best_effort(cfg, tracked, run_cmd=run_cmd)` 取消当前活跃 run，在 `finally` 中调用 `cleanup_temp_forgejo_refs` 清理临时 `refs/pre-merge/*`，打印清晰诊断并返回 `EX_TEMPFAIL` (`75`)。
3. **`running` 状态停滞检测**：
   - `DEFAULT_STALL_TIMEOUT_SEC = 300.0`，`GateConfig` 新增 `stall_timeout_sec: float = DEFAULT_STALL_TIMEOUT_SEC`（支持 `--stall-timeout` / `PRE_MERGE_STALL_TIMEOUT_SEC`，`<= 0` 表示禁用）；
   - `ForgejoRun` 新增 `updated_at: str = ""`（从 `actions/runs/{api_id}` 解析 `updated` 或 `updated_at`）；
   - 轮询循环中维护停滞跟踪器：
     - 仅在 `tracked.status in {"running", "in_progress"}` 时推进停滞计时（`waiting`/`queued`/`blocked`/`pending` 排队中不误判为停滞，进入 `running` 时初始化 `last_progress_mono = now`）；
     - 若 `tracked.updated_at` 发生变化，重置 `last_progress_mono = now`；
     - 若 `cfg.stall_timeout_sec > 0` 且 `now - last_progress_mono >= cfg.stall_timeout_sec`：调用 `_fetch_run_log_fingerprint(cfg, tracked, run_cmd=run_cmd)` 执行 `fj run logs <index_in_repo> --host ... -R ...` 并计算输出 SHA-256 指纹：
       - 若为首次采样且日志非空，记录指纹并允许下一窗口复核，或与进入停滞探测前的基线指纹比对（具体实现：首次达到 `stall_timeout_sec` 时若基线指纹未记录则先与空/上次指纹对比；为避免单次 `updated` 不刷新的长编译误杀，在进入 `running` 后首次轮询即/或在 `stall_timeout_sec / 2` 采集基线指纹，或者：当 `updated` 停滞达到 `stall_timeout_sec` 时抓取日志指纹，若日志指纹较上次观测有变化则更新指纹并重置 `last_progress_mono`；若与上次观测一致——含连续无日志输出——则判定停滞）；
       - 为确保测试确定性与行为简洁清晰：
         - 在 `running` 态首次进入时采集或初始化 `last_log_fingerprint = None`；
         - 当 `now - last_progress_mono >= cfg.stall_timeout_sec`：抓取当前日志指纹 `fp`；若 `fp` 非空且 `fp != last_log_fingerprint`（说明日志在增长），则更新 `last_log_fingerprint = fp`、`last_progress_mono = now` 继续等待；若 `fp == last_log_fingerprint`（或 `fp` 为空且已无任何进展），则判定僵尸停滞：取消 run、上报可选 GitHub status（`error`）、清理临时 refs 并返回 `EX_TEMPFAIL` (`75`)。
4. **外部取消识别**：
   - 新增 `_CANCELLED_RUN_STATUSES: frozenset[str] = frozenset({"cancelled", "canceled"})`；
   - 轮询观测到 `tracked.status in _CANCELLED_RUN_STATUSES` 时，输出外部取消诊断日志（不推 `verified_tree_marker`），清理临时 refs 并返回 `EX_TEMPFAIL` (`75`)。

---

## 4. 精简实施计划

按依赖顺序分 5 步实施（均在 `zen` 仓库内完成，无需多子代理并行拆分）：

### Step 1：切流 `k3s-cpp` 与单 Job 浅克隆收敛（Workflow 层）
- **改动文件**：
  - `.forgejo/workflows/quality.yml`
  - `.forgejo/workflows/nightly-coverage.yml`
- **要点**：
  - 默认 `runner` 改为 `k3s-cpp`（保留 `inputs.runner`）；
  - 合并 `classify` + `verify` + `quality` 为单 Job `quality`（保留 `name: quality`、`enable-openid-connect: true`、`cancel-in-progress: ${{ github.event_name == 'pull_request' }}` 与 `report` Job）；
  - 全链路改为 `--depth=1` 浅克隆 + 按需浅拉取 `CI_COMPARISON_BASE`；
  - 透传 `CI_CLASSIFICATION_MODE` 与 `CI_TARGET_SELECTION_MODE`，上传 `target-selection.json` 证据。
- **验证**：`bash deploy/ci/contract-check.sh --lite`、`git diff --check`。

### Step 2：Scoped `rdeps` 选测引擎与 Bazel 配置/执行收敛
- **改动文件**：
  - `deploy/ci/bazel_target_selector.py`（新增）
  - `deploy/ci/bazel-ci-config.json`
  - `deploy/ci/checks.sh`
  - `deploy/ci/k3s_ci_job.py`
  - `deploy/ci/change_classifier.py`
- **要点**：
  - 实现 `bazel_target_selector.py`（全局规则、文件映射、`rdeps` 查询、Fail-Closed 回退与 `target-selection.json` 证据）；
  - `bazel-ci-config.json` 移除 `--batch`、`--local_test_jobs` 改为 `4`；
  - `checks.sh` 接入驻留 Bazel Server + `trap shutdown`、`bazel_target_selector.py`、以及 `scope=all` 单次 `bazel test --build_tests_only=false`（兼容 `build.bep.jsonl` / `test.bep.jsonl` 与双阶段 `verify-results.py` 校验）；
  - `k3s_ci_job.py` 透传 `CI_CLASSIFICATION_MODE` / `CI_TARGET_SELECTION_MODE`，coverage 命令同步 `--local_test_jobs=4`；
  - `change_classifier.py` 将 `deploy/ci/bazel_target_selector.py` 加入 `BUILD_INPUT_CI_FILES`。
- **验证**：`bash deploy/ci/contract-check.sh --lite`、Python 语法与单测。

### Step 3：`pre_merge_gate.py` 信号清理、停滞检测、`k3s-cpp` 与 `EX_TEMPFAIL(75)` 对齐
- **改动文件**：
  - `deploy/ci/pre_merge_gate.py`
- **要点**：
  - 新增 `DEFAULT_RUNNER = "k3s-cpp"`、`--runner` / `PRE_MERGE_RUNNER` 并在派发时传 `-f runner=...`；
  - 新增 `EX_TEMPFAIL = 75`、`SIGTERM`/`SIGINT` 优雅拦截取消 run + 清理临时 refs；
  - 新增 `running` 状态停滞检测（默认 `300s`，结合 `updated` 与 `fj run logs` 指纹）与外部 `cancelled`/`canceled` 识别，统一返回 `75`。
- **验证**：`python3 -m unittest discover -s deploy/ci/tests -p 'test_*.py' -v`。

### Step 4：配套单测与文档同步
- **改动文件**：
  - `deploy/ci/tests/test_bazel_target_selector.py`（新增）
  - `deploy/ci/tests/test_pre_merge_gate.py`（补充 `runner=k3s-cpp`、信号取消返回 `75`、停滞检测日志推进/停滞取消返回 `75`、外部取消返回 `75` 用例）
  - `deploy/ci/tests/test_k3s_ci_job.py`（补充 `CI_TARGET_SELECTION_MODE` / `CI_CLASSIFICATION_MODE` 透传与 `--local_test_jobs=4` 断言）
  - `deploy/ci/tests/test_change_classifier.py`（验证 `deploy/ci/bazel_target_selector.py` 触发全量）
  - `docs/ci/README.md`、`docs/ci/operations.md`、`docs/ci/platform.md`（同步 `k3s-cpp`、单 Job 浅克隆、并行 GTest、scoped `rdeps` 与 `EX_TEMPFAIL(75)` 说明）
- **验证**：
  - `bash deploy/ci/contract-check.sh --lite`
  - `python3 -m unittest discover -s deploy/ci/tests -p 'test_*.py' -v`
  - `git diff --check`

### Step 5：容器复现与 Forgejo CI 端到端实测验证
- **容器复现验证**（严守零宿主机编译红线）：
  - `bash deploy/ci/reproduce.sh all`（验证移除 `--batch` 单次 `bazel test --build_tests_only=false`、`--local_test_jobs=4`、`verify-results.py` 及 `bazel shutdown` 在 3Gi 内存限额内通过）。
- **Forgejo CI 实测验证**（双远端同步后通过 `fj workflow run` 验证）：
  1. `quality.yml` 默认调度至 `k3s-cpp` Runner，日志确认 `zen-bazel-cache` OIDC 命中/写入探针正常且不再占用 `k3s-local`；
  2. `classification_mode=scoped` 模拟局部模块变更（如单叶子文件改动），验证 `target-selection.json` 精准命中受影响子集且端到端耗时显著下降至 2～4 分钟内；
  3. `classification_mode=conservative`（及全局配置变更）验证全量模式单次分析图 + 并行 GTest 通过，BEP/XML 证据与 `refs/ci-verified/quality/<tree_sha>` 契约完整。

---

## 5. 验收标准映射（AC）

| AC | 验证方式 | 预期结果 |
| --- | --- | --- |
| AC1：`quality.yml` 与 `nightly-coverage.yml` 默认走 `k3s-cpp`，不占 `k3s-local`，OIDC 缓存正常 | Forgejo CI 实测 run 日志 + `remote-cache-status.json` | Runner 为 `forgejo-runner-cpp`（`k3s-cpp`），`enabled=true` 且 OIDC 探针通过 |
| AC2：局部模块改动 `pre_merge` 耗时降至 2～4 分钟内；全量模式单次分析图 + 并行 GTest 通过 | Forgejo `workflow_dispatch`（`scoped` 与 `conservative`）+ `phase-metrics.jsonl` + `target-selection.json` | `scoped` 精准选测 2～4 分钟内完成；全量无双次 `--batch` 且 `--local_test_jobs=4` 绿灯 |
| AC3：严守 `forgejo-ci-only`、`--nocache_test_results`、BEP/XML、`refs/ci-verified/quality/<tree_sha>`、`contract-check.sh` 与 Python 单测全绿 | `contract-check.sh --lite`、`unittest discover`、`verify-results.py` 输出 | 全部契约与单测 100% 通过，零宿主机编译产物 |
