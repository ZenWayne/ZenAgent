# ZEN-5：ZenAgent 端到端 CI 门禁管线实施计划

- **关联规格**：[2026-12-16-zen-5-ci-devops-pipeline-design.md](../specs/2026-12-16-zen-5-ci-devops-pipeline-design.md)
- **分支**：`feat/zen-5-ci-devops-video-maker-zenagent-c`
- **红线提醒**：全程严禁在宿主机执行 `bazel` / `cmake` / `make` / `g++` / `gradle`；Python 单元测试（纯标准库 `unittest`）不涉及编译，最终全量验收必须通过 Forgejo CI `scope=all` 并核验全部 artifacts。

---

## 实施里程碑与任务拆分

### Task 1：GitHub → Forgejo 主干自动同步工作流
- **新增文件**：`.github/workflows/sync-master-to-forgejo.yml`
- **实现要点**：
  - 触发：`on.push.branches: [master]` + `workflow_dispatch`；
  - `permissions: { contents: read }`；
  - `concurrency: { group: sync-master-to-forgejo, cancel-in-progress: false }`；
  - `actions/checkout@v4`（`fetch-depth: 0`, `submodules: false`）；
  - `tailscale/github-action@v3`（`TS_OAUTH_CLIENT_ID` / `TS_OAUTH_SECRET` / `tags: tag:gh-sync`）；
  - 使用 `::add-mask::` 掩码 Base64 `AUTH_HEADER` 后推送 `HEAD:refs/heads/master` 至 `http://100.121.231.24:3001/wayne/zenagent.git`。

### Task 2：变更分类器与主干同树去重脚本
- **新增文件**：
  - `deploy/ci/change_classifier.py`
  - `deploy/ci/check_premerge_verified.py`
  - `deploy/ci/__init__.py`（确保 `python3 -m unittest` 及 `from deploy.ci...` 导入稳定）
- **实现要点**：
  - `change_classifier.py`：
    - 定义 `ALL_DOMAINS = ("ci_contract", "cpp")`、`NON_BUSINESS_DOMAIN = "non_business"`；
    - 精确区分“构建输入级 CI 文件”（触发 `ci_contract` + `cpp`）、“其他 CI 编排/单测文件”（仅触发 `ci_contract`）、“C++/Bazel 业务文件”（触发 `cpp`）与“纯非业务白名单”（触发短路）；
    - 实现 `detect_changed_files`、`classify_changes`、`GITHUB_OUTPUT` 写入（`skip_all` / `run_verify` / `domains` / `reason`）与 `--skip-log` 审计日志；
    - 严格 Fail-Safe：非 `push`（除非 `workflow_dispatch` + `allow_dispatch_classification=true`）、`forced=true`、`base_sha` 缺失/全零/不可达、或任意未知路径，一律回退全量。
  - `check_premerge_verified.py`：
    - 规范引用 `refs/ci-verified/ci/<tree_sha>`；
    - 仅 `event_name == "push"` 且 `ref in ("refs/heads/master", "refs/heads/main")` 时检查；
    - 支持 `FORGEJO_FETCH_TOKEN` + `FORGEJO_SERVER_URL` 掩码认证，失败一律 Fail-Safe 返回 `premerge_verified=false`；
    - 命中时写 `GITHUB_OUTPUT` 与 `--skip-log`。

### Task 3：Baton Merge Queue 合并前门禁脚本
- **新增文件**：`deploy/ci/pre_merge_gate.py`
- **实现要点**：
  - 复用 `deploy.ci.change_classifier` 与 `deploy.ci.check_premerge_verified`；
  - 默认指向 `wayne/zenagent`、`ZenWayne/ZenAgent`、`127.0.0.1:3001`、`master`、`timeout_sec=1680.0`；
  - 主干红灯熔断（查询 Forgejo `branches/<base>` + `commits/<sha>/status`，支持 `--allow-red-master` 与 PR 标签 `ci-fix`/`hotfix` 放行，阻断返回 `exit 2`）；
  - 只读拉取 `origin` 并计算 `base_sha`、`tree_sha`、`changed_files`，纯非业务变更直接返回 `0`；
  - 同步 `refs/pre-merge/pr-<tag>` 与 `refs/pre-merge/base-<tag>`（`finally` 必清理）；
  - 复用同 SHA 已有成功/运行中 `ci.yml` 或派发 `ci.yml`（`classification_mode=scoped`、`comparison_base=<base_sha>`、`scope=all`）；
  - 轮询终态，失败/超时取消在途任务并返回非 0；成功后推送 `refs/ci-verified/ci/<tree_sha>`，支持可选 `--report-github-status`。

### Task 4：主干 CI 失败自动建单与恢复关单脚本
- **新增文件**：`deploy/ci/report_ci_issue.py`
- **实现要点**：
  - 默认目标仓库 `ZenWayne/ZenAgent`，默认标签 `ci-failure`；
  - 脱敏 ANSI 转义序列、`Bearer`/`Basic` 令牌、`token|secret|password|passwd|api_key|authorization` 键值对、三反引号，并限制日志行数/字符数；
  - 按隐藏标记 `<!-- ci-failure-workflow:<workflow> -->` 去重查找 open Issue：失败创建或评论，成功自动评论并关闭，忽略 `cancelled` 与缺失 `GH_ISSUE_TOKEN`。

### Task 5：升级 `checks.sh`、`bazel-ci-config.json`、`contract-check.sh` 与 `.forgejo/workflows/ci.yml`
- **修改文件**：
  - `deploy/ci/bazel-ci-config.json`：新增 `min_memory_mib: 2048`（保留既有全部 Bazel 选项不变）。
  - `deploy/ci/checks.sh`：
    - 补齐容器内 `MemAvailable`（`/proc/meminfo`）及 cgroup v2 内存余量预检；
    - 补齐 `identity.json` 的 `image_id` 与 `image_digest`（解析 `/run/.containerenv` 的 `imageid=`，回退 `CI_IMAGE_DIGEST`）；
    - 新增结构化阶段耗时 JSONL 指标写入 `$CI_RESULTS/phase-metrics.jsonl`（覆盖 `preflight`、`build`、`verify_build`、`test`、`verify_test`、`total`）；
    - 支持可选 `CI_COORDINATION_DIR/compile.lock` 互斥锁（显式挂载且位于 `CI_WORKSPACE` 之外时启用，否则平滑降级）；
    - 预留 Phase 2 只读 `--repository_cache`（`CI_BAZEL_REPO_CACHE_DIR`）环境变量开关（默认不启用）。
  - `deploy/ci/contract-check.sh`：
    - 校验 `bazel-ci-config.json` 的 `min_memory_mib`（整数且 `>= 1536`）；
    - 禁止 `.forgejo/workflows/*.yml` 覆盖 `CI_MIN_MEMORY_MIB`；
    - 对 `deploy/ci/*.py` 执行 `python3 -m py_compile` 语法检查。
  - `.forgejo/workflows/ci.yml`：
    - 升级按事件隔离的 `concurrency` 组（`cancel-in-progress: false`）；
    - 新增 `comparison_base` 与 `classification_mode` 输入；
    - `quality` job 集成浅拉取比较基准、`check_premerge_verified.py`、`change_classifier.py`、`contract-check.sh`、Python `unittest`，并在短路时产出 `ci-log` 与 `ci-source-identity`（含 `image_id`/`image_digest`）；
    - `verify` job 按 `needs.quality.outputs` 条件执行，并随 `ci-bazel-evidence` 上传 `phase-metrics.jsonl`；
    - 新增 `report` job（仅 `push` 到 `master`/`main` 执行，`if: always()`，`continue-on-error: true`）调用 `report_ci_issue.py`。

### Task 6：Python 契约单元测试套件
- **新增文件**：
  - `deploy/ci/tests/__init__.py`
  - `deploy/ci/tests/test_change_classifier.py`
  - `deploy/ci/tests/test_check_premerge_verified.py`
  - `deploy/ci/tests/test_pre_merge_gate.py`
  - `deploy/ci/tests/test_report_ci_issue.py`
- **覆盖重点**：
  - 变更分类全矩阵、Fail-Safe 回退、输出文件与审计日志；
  - 同树去重命中/未命中/非主干/`workflow_dispatch`/失败回退；
  - 合并前门禁主干红灯熔断与豁免、非业务短路、派发与复用、失败取消、超时 124、成功打标与临时 ref 清理；
  - Issue 报告脱敏、建单/评论/关单/忽略 `cancelled`/无 token 跳过。

### Task 7：CI 文档更新与运维启用清单
- **修改文件**：
  - `docs/ci/README.md`
  - `docs/ci/operations.md`
  - `docs/ci/platform.md`
- **更新要点**：
  - 修正 `operations.md` 中过时的 `ci/forgejo-ci` 默认分支与纯手动派发描述；
  - 补全端到端门禁流程、短路与去重契约、红灯熔断与 `ci-fix`/`hotfix` 豁免、失败 Issue 闭环、`identity.json` 镜像 digest、`phase-metrics.jsonl`、`compile.lock` 与 Phase 2 缓存演进说明，以及 Baton 宿主机配置 & Secrets 启用清单。

---

## 验证计划

1. **本地轻量静态校验（零宿主机编译）**：
   - `python3 -m unittest discover -s deploy/ci/tests -p 'test_*.py' -v`
   - `bash -n deploy/ci/*.sh`
   - `python3 -m py_compile deploy/ci/*.py`
2. **Forgejo CI 全量验证（目标 SHA）**：
   - 推送分支至 `origin` 与 `forgejo`，确认两端 SHA 一致；
   - 通过 `fj workflow run ci.yml` 在目标 SHA 派发 `scope=all`（`classification_mode=conservative`）；
   - 额外针对纯文档差异测试一次 `classification_mode=scoped` 验证短路行为；
   - 下载并核验 `ci-source-identity`（确认 `source_sha` 匹配且包含非空 `image_id`/`image_digest`）、`ci-bazel-evidence`（BEP + `test-report.json` + 非空 `testlogs/` + `phase-metrics.jsonl`）、`ci-log`（含 `quality` Python 单测全绿记录）。
3. **运维启用与合并后闭环验证（由人工/运维在合入后执行）**：
   - 配置 GitHub Secrets（`TS_OAUTH_CLIENT_ID`、`TS_OAUTH_SECRET`、`FORGEJO_TOKEN`）与 Forgejo Secret（`GH_ISSUE_TOKEN`）；
   - 确认 Forgejo `wayne/zenagent` 默认分支为 `master`；
   - 在宿主机 `~/.config/baton/{config,runner}.yaml` 为 `zen` 挂载 `pre_merge_gate.py`。
