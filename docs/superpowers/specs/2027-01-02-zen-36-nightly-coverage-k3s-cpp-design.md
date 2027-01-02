# ZEN-36：恢复 ZenAgent `nightly-coverage` 定时调度并在 `k3s-cpp` 专池验收完整 LCOV 采集与趋势归档 FRD 与实施计划

- **工单**：`ZEN-36`
- **日期**：2027-01-02
- **仓库**：`zen`（C++20 / Bazel 8.4.2 / Forgejo Actions + K3s `vm-ci`）
- **需求类型**：CI/CD 覆盖率定时调度恢复、K3s 专池健壮性补齐与端到端实测验收（`.forgejo/workflows/`、`deploy/ci/`、`docs/ci/`）
- **`needs_design` 判定**：`false` — 纯 CI/CD 工作流配置、K3s Job 执行脚本、Python LCOV 覆率聚合与单测改动，不涉及任何前端页面、UI 组件交互、视觉布局或原型设计；Gate 1 审批通过后直接进入 `04-Dev` 实施。

---

## 1. 背景与现状实证调研

### 1.1 前置依赖完成情况

1. **`ZEN-25`（提交 `2f09105`，PR #88）已合入 `master`**：
   - 在 `.bazelrc` 与 `deploy/ci/k3s_ci_job.py` 补齐 `--instrumentation_filter=^//agentflow[/:]`；
   - 在 `deploy/ci/coverage_diff.py` 补齐 `/proc/self/cwd/` 与 `execroot/<repo>/` 路径归一化；
   - 在 `deploy/ci/coverage_nightly.py` 补齐空业务可执行行（`executable_lines == 0`）的 Fail-Closed 校验（返回退出码 `1`，拒绝写入 `0.0%` 基线，仅 `--allow-empty` 可覆盖）。
2. **`ZEN-26`（提交 `8393786`，PR #85）已合入 `master`**：
   - `.forgejo/workflows/nightly-coverage.yml` 默认 `runner` 已切换至 `k3s-cpp`，源码克隆已收敛为 `--depth=1` 浅克隆；
   - `deploy/ci/k3s_ci_job.py` 中 `_nightly_coverage_task_script()` 已提升 `--local_test_jobs=4`。

### 1.2 代码与环境实证发现

对仓库代码、姊妹仓库工作流及 Forgejo `coverage-history` 分支实证核查结果如下：

1. **定时调度仍处于注释关闭状态**：
   - `.forgejo/workflows/nightly-coverage.yml` 第 5–8 行自提交 `f661fbf`（2026-12-23）起将 `schedule: - cron: '0 19 * * *'` 注释关闭，当前仅支持手动 `workflow_dispatch`。
2. **跨仓夜间错峰核查**：
   - `zen`（本仓）：`.forgejo/workflows/nightly-coverage.yml` 路由至 `k3s-cpp` 专池，原计划 `0 19 * * *`（03:00 Asia/Shanghai = 19:00 UTC，与 `docs/ci/README.md` 及 `pipeline-standard §4.2` 一致）。
   - `zen_chat_service`：当前 `.forgejo/workflows/` 仅含 `ci.yml`（路由 `k3s-cpp`）与 `publish-capsule.yml`，尚无独立 `nightly-coverage` 定时工作流；待后续新增时可错峰排至 `30 19 * * *` 或 `0 20 * * *`。
   - `video_maker`：`.forgejo/workflows/nightly-coverage.yml` 路由至 `k3s-local`（与 `k3s-cpp` 池隔离，当前同样处于注释关闭状态，原计划 `0 19 * * *`）。
3. **`k3s_ci_job.py --mode nightly-coverage` 资源、缓存与协调核查**：
   - **资源配额**：`build_job_manifest()` 固定 `ci-task` 为 `requests: {cpu: 500m, memory: 1Gi}`、`limits: {cpu: 4, memory: 3Gi}`，Bazel 参数 `--host_jvm_args=-Xmx1g --host_jvm_args=-XX:ActiveProcessorCount=4 --jobs=2 --local_resources=memory=2048 --local_test_jobs=4`，工作流 `timeout-minutes: 60`（`--timeout-seconds 3600`），与 `docs/ci/platform.md` 预算一致。
   - **远端缓存只读复用**：`nightly-coverage.yml` 启用了 `enable-openid-connect: true`；`deploy/ci/bazel_remote_cache.py` 中 `_WORKFLOW_REF_RE` 仅允许 `quality.yml` 写入，因此 `nightly-coverage` 自动以 `readonly_oidc` 模式接入 `zen-bazel-cache` 并执行 `403` 防投毒 `PUT` 探针，零投毒风险；`cache_governance.py` 复用 `/ci-coordination/bazel-repo-cache`（默认上限 `3072 MiB`、`min_disk_gib=6`、80%/85% 水位预检，超水位返回非零退出码）。
   - **发现两处可改进缺口**：
     1. `_nightly_coverage_task_script()` 未获取 `/ci-coordination/compile.lock` 独占 `flock`（而 `deploy/ci/checks.sh` 在 `quality` 模式下已加锁），夜间若恰逢同宿主机 `quality` 任务编译，可能产生物理内存/CPU 竞争；
     2. `nightly-coverage.yml` 的 `actions/upload-artifact@v3` 产物清单未包含 `results/remote-cache-status.json`，不利于验收时直接核对远端缓存只读复用与 `403` 探针证据。
4. **LCOV 摘要与 `coverage-history` 分支现状**：
   - `forgejo` 远端 `coverage-history` 分支（当前提交 `bd1c2921`）仅有 3 条 `ZEN-25` 之前的旧记录（2026-12-17/19/21），均为空覆盖率（`covered_lines: 0, executable_lines: 0, coverage_pct: 0.0`）。首次真实非空归档时 `drop = 0.0 - current < 0`，不会触发误告警；从次日起自动以真实非空基线执行 `> 1.0%` 回归检测。
   - `deploy/ci/coverage_diff.py` 的 `parse_lcov_text()` 当前仅解析 `SF:` 与 `DA:`（行覆盖率），`deploy/ci/coverage_nightly.py` 的 `aggregate_lcov_coverage()` 与 `render_summary_md()` 尚未统计并展示 LCOV 函数覆盖率（`FNDA:` / `FNF:` / `FNH:`）。

---

## 2. 目标、非目标与硬约束

### 2.1 本单交付目标

1. **恢复定时调度与确认错峰**：
   - 取消 `.forgejo/workflows/nightly-coverage.yml` 中 `schedule`（`cron: '0 19 * * *'`，每日 03:00 CST）注释；
   - 保留 `concurrency: { group: zenagent-nightly-coverage, cancel-in-progress: false }` 与 `runs-on: ${{ inputs.runner || 'k3s-cpp' }}`；
   - 将 `results/remote-cache-status.json` 纳入 `nightly-coverage-report` artifact 上传清单（保留 30 天）。
2. **补齐 `nightly-coverage` 跨仓编译锁与 LCOV 行/函数覆盖率摘要**：
   - 在 `deploy/ci/k3s_ci_job.py` 的 `_nightly_coverage_task_script()` 中补齐可选 `/ci-coordination/compile.lock` 独占 `flock`（与 `checks.sh` 保持一致：仅当 `CI_COORDINATION_DIR` 在 `CI_WORKSPACE` 之外、目录可写且 `flock` 可用时加锁，无 PVC 时平滑降级）；
   - 在 `deploy/ci/coverage_diff.py` 与 `deploy/ci/coverage_nightly.py` 中向后兼容地补齐 LCOV 函数覆盖率解析与摘要输出（行覆盖率保持为 Fail-Closed 与回归告警主指标，函数覆盖率作为新增可选指标同步写入 `nightly-summary.json`、`nightly-summary.md` 与 `coverage-history.jsonl`）；
   - 核验 `coverage_nightly.py` 的 Fail-Closed（`executable_lines == 0` 退出码 `1`）、`coverage-history` 归档及超阈值（`> 1.0%`）回归告警逻辑。
3. **补充静态契约与 Python 单元测试**：
   - 在 `deploy/ci/tests/test_k3s_ci_job.py` 与 `deploy/ci/tests/test_coverage.py` 中补充 `compile.lock`、LCOV 函数覆盖率汇总、`push_history_entry` 本地裸仓库归档、回归告警生成及 `nightly-coverage.yml` 定时触发防回退单测。
4. **在 Forgejo `k3s-cpp` 专池完成端到端实测验收**：
   - 推送分支至 `origin` 与 `forgejo`（验证双远端 SHA 一致）；
   - 在 Forgejo `k3s-cpp` 上实测跑通一次完整 `nightly-coverage.yml`（启用 `push_history=true`、`send_alert=true`）及 `quality.yml`；
   - 下载并核验 `nightly-coverage-report` artifact：确认 `nightly.lcov` 非空、`nightly-summary.json` 与 `nightly-summary.md` 包含非空行/函数覆盖率摘要、`remote-cache-status.json` 显示只读复用 + `403` 探针正常、`forgejo/coverage-history` 分支成功写入本次真实基线记录。

### 2.2 非目标（Non-Goals）

- 不修改 K3s 集群侧 `forgejo-runner-cpp`、`vm-ci-deps-cache` PVC 或 `zen-bazel-cache` Envoy/OIDC 基础设施配置。
- 不修改 `zen_chat_service` 或 `video_maker` 仓库的工作流文件（跨仓夜间错峰由后续对应仓库独立工单推进；本单仅确认现有配置无冲突并记录错峰约定）。
- 不调整隔离 K3s Job 资源配额（保持 `3Gi` 内存、`4` CPU、`--jobs=2`、`--local_resources=memory=2048`、`--local_test_jobs=4`、JVM `-Xmx1g`）。
- 不主动向生产飞书群发送人工构造的伪造回归告警（回归告警链路通过单元测试 + 实测非回归路径验证）。
- 不修改 `agentflow/` C++ 业务源码，不涉及任何前端页面或 UI 变更。

### 2.3 硬约束与红线

- **`forgejo-ci-only` 宿主禁编红线**：严禁在宿主机运行 `bazel`/`cmake`/`g++`；所有 C++ 编译、单元测试与 LCOV 覆盖率采集仅在 Forgejo CI 隔离 K3s Job 中执行。
- **主干与缓存安全边界**：
  - `nightly-coverage` 必须保持对 `zen-bazel-cache` 只读（绝不放宽 `_WORKFLOW_REF_RE` 写权限），保持 `--nocache_test_results` 与 `--modify_execution_info=^TestRunner$=+no-cache`；
  - `coverage-history` 仅写入独立分支 `coverage-history`，绝不写入 `master`；
  - `coverage_nightly.py` 空覆盖率 Fail-Closed（`executable_lines == 0` 返回 `1`）不得削弱。

---

## 3. 详细技术设计

### 3.1 `.forgejo/workflows/nightly-coverage.yml` 恢复定时调度与产物补齐

1. 取消 `on.schedule` 注释：
   ```yaml
   on:
     schedule:
       # 03:00 Asia/Shanghai (UTC+8) = 19:00 UTC (pipeline-standard §4.2)
       # Dedicated k3s-cpp pool; staggered from daytime quality runs and future zen_chat_service nightly runs.
       - cron: '0 19 * * *'
   ```
2. 在 `Retain nightly coverage report artifact (30 days)` 步骤的 `path` 中补充 `results/remote-cache-status.json`，确保每次 nightly 运行均可追溯远端缓存只读复用状态。

### 3.2 `deploy/ci/k3s_ci_job.py` 补齐 `nightly-coverage` 跨仓 `compile.lock`

在 `_nightly_coverage_task_script()` 执行 `cache_governance.py` 之后、`bazel coverage` 之前，增加与 `deploy/ci/checks.sh` 同构的可选跨仓互斥锁逻辑：

```bash
if [[ -n ${CI_COORDINATION_DIR:-} && -d ${CI_COORDINATION_DIR} && -w ${CI_COORDINATION_DIR} ]] && command -v flock >/dev/null 2>&1; then
  coord_dir=$(realpath -- "$CI_COORDINATION_DIR")
  ws_dir=$(realpath -- "$CI_WORKSPACE")
  if [[ $coord_dir != "$ws_dir" && $coord_dir != "$ws_dir"/* ]]; then
    exec 6>>"$coord_dir/compile.lock"
    flock --exclusive 6
    echo "nightly-coverage: acquired shared compile.lock in $coord_dir"
  fi
fi
```

- 挂载 `vm-ci-deps-cache` PVC（`/ci-coordination`）时与 `quality` 及其他同宿主机 C++ 编译任务串行化；
- `deps_cache_pvc=None` 时平滑跳过，不影响无 PVC 场景与既有单元测试。

### 3.3 LCOV 函数覆盖率解析与 `coverage_nightly.py` 摘要增强

1. **`deploy/ci/coverage_diff.py`**：
   - 保持 `parse_lcov_text()` / `parse_lcov()` 签名与返回结构 `{path: {line_no: max_hits}}` 完全不变，保证 `coverage_diff.py` 及既有调用方零破坏；
   - 新增辅助函数 `parse_lcov_functions_text(text: str, repo_root: Path | None = None) -> dict[str, dict[str, int]]` 与 `parse_lcov_functions(path: Path, repo_root: Path | None = None) -> dict[str, dict[str, int]]`：
     - 解析 `SF:` 与 `FNDA:<hits>,<func_name>`（若文件存在 `FN:<line>,<func_name>` 但无对应 `FNDA:`，按 `0` 次命中计入；同一函数多次出现取 `max(hits)`）。
2. **`deploy/ci/coverage_nightly.py`**：
   - `aggregate_lcov_coverage(lcov_data, lcov_functions=None)` 保持向后兼容（`lcov_functions` 默认 `None`）：
     - 原有字段 `covered_lines`、`executable_lines`、`coverage_pct` 与 `modules[mod]` 内行统计字段完全保留；
     - 当传入 `lcov_functions` 时，按 `is_business_cpp_path(path)` 过滤后计算整体及分模块 `covered_functions`、`executable_functions`、`function_coverage_pct`（无函数记录时为 `0 / 0 / 0.0`）。
   - `render_summary_md(entry, regressions)`：
     - 顶部摘要补充 `- Overall Function Coverage`（`executable_functions > 0` 时展示百分比与 `covered/executable`，否则展示 `n/a`）；
     - 模块表补充 `Functions` 列（或仅当存在函数统计时展示），兼容旧格式 JSON。
   - `main()`：
     - 调用 `parse_lcov_functions(args.lcov, repo_root=args.repo_root)` 传入 `aggregate_lcov_coverage()`；
     - 保持 `if agg["executable_lines"] == 0 and not args.allow_empty: return 1` 的 Fail-Closed 门禁不变；
     - 保持 `push_history_entry()` 归档至 `coverage-history` 分支及 `detect_regressions()` 阈值判定不变。

### 3.4 CI 文档同步

- 核对 `docs/ci/README.md` 与 `docs/ci/operations.md`，按需补充 `nightly-coverage.yml` 手动派发验收命令（含 `runner=k3s-cpp`、`push_history`、`send_alert`）及产物清单（含 `remote-cache-status.json`）。

---

## 4. 分步实施计划

本需求改动集中且步骤间存在顺序依赖，单代理顺序执行即可（无需多子代理并行拆分）：

| 步骤 | 改动文件 | 关键变更 | 验证命令 |
| --- | --- | --- | --- |
| Step 1 | `.forgejo/workflows/nightly-coverage.yml` | 取消 `schedule`（`0 19 * * *`）注释；在 `nightly-coverage-report` artifact 中补入 `results/remote-cache-status.json` | `git diff --check` + `bash deploy/ci/contract-check.sh --lite` |
| Step 2 | `deploy/ci/k3s_ci_job.py` | 在 `_nightly_coverage_task_script()` 补齐可选 `/ci-coordination/compile.lock` 独占 `flock` | `python3 -m unittest deploy/ci/tests/test_k3s_ci_job.py` |
| Step 3 | `deploy/ci/coverage_diff.py`<br>`deploy/ci/coverage_nightly.py` | 新增 `parse_lcov_functions*()`；在 `aggregate_lcov_coverage()` 与 `render_summary_md()` 兼容增加函数覆盖率统计与展示；保持空行覆盖率 Fail-Closed 与归档/回归检测逻辑 | `python3 -m unittest deploy/ci/tests/test_coverage.py` |
| Step 4 | `deploy/ci/tests/test_k3s_ci_job.py`<br>`deploy/ci/tests/test_coverage.py`<br>`docs/ci/operations.md`（按需） | 补充 `compile.lock`、函数覆盖率解析与摘要、`push_history_entry` 本地裸仓端到端归档、回归告警与 `nightly-coverage.yml` 定时调度防回退单测；按需更新 CI 操作文档 | `bash deploy/ci/contract-check.sh --lite && python3 -m unittest discover -s deploy/ci/tests -v && git diff --check` |
| Step 5 | 双远端推送与 Forgejo `k3s-cpp` 实测验收 | 先推 `origin` 再推 `forgejo` 并核验相同 SHA；通过 `fj workflow run nightly-coverage.yml --ref <branch> --field runner=k3s-cpp --field source_ref=<SHA> --field push_history=true --field send_alert=true` 跑通完整 LCOV 采集，同时触发 `quality.yml`；下载并核验 `nightly-coverage-report` artifacts 与 `forgejo/coverage-history` 新增记录 | `fj run watch <run_number> --host 127.0.0.1:3001 --repo wayne/zenagent --exit-status` + `fj run download` + `git fetch forgejo coverage-history` 核验末条 SHA 与非空指标 |

---

## 5. 验收标准（Acceptance Criteria）

1. `.forgejo/workflows/nightly-coverage.yml` 的 `schedule`（`0 19 * * *`）恢复启用，默认 `runner` 为 `k3s-cpp`，`cancel-in-progress: false`，并上传 `results/remote-cache-status.json`。
2. `bash deploy/ci/contract-check.sh --lite` 与 `python3 -m unittest discover -s deploy/ci/tests` 全部通过，`git diff --check` 零告警。
3. Forgejo `k3s-cpp` 完整跑通一次 `nightly-coverage.yml`（`exit 0`），下载产物核验：
   - `nightly.lcov` 存在且非空；
   - `nightly-summary.json` 中 `executable_lines > 0`、`covered_lines > 0`、`coverage_pct > 0`（且包含函数覆盖率统计），通过 Fail-Closed 校验；
   - `nightly-summary.md` 正确渲染整体及 `agentflow/*` 分模块覆盖率表；
   - `remote-cache-status.json` 显示 `zen-bazel-cache` 只读模式与 `403` 防投毒探针通过；
   - `forgejo` 远端 `coverage-history` 分支成功追加本次实测 SHA 的非空覆盖率记录。
4. PR 对应的 Forgejo `quality.yml` CI 全绿且双远端（`origin` / `forgejo`）SHA 一致。
