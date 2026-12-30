# 平台实现与维护

修改工作流、镜像、Bazel 参数、门槛或 Runner 时读本文。日常派发与核验见 [操作手册](operations.md)。

## 目录

- [为什么不允许宿主编译](#为什么不允许宿主编译)
- [Runner 与任务容器](#runner-与任务容器)
- [任务镜像](#任务镜像)
- [Bazel 参数来源](#bazel-参数来源)
- [检查范围与目标选择](#检查范围与目标选择)
- [证据门槛](#证据门槛)
- [缓存策略](#缓存策略)
- [不做的检查](#不做的检查)
- [排障](#排障)

## 为什么不允许宿主编译

宿主机同时承载 Forgejo 服务、Runner 和多个业务栈，磁盘长期处于高位；在宿主 checkout 里编译会：

1. 产生无法归属的 `bazel-out/`、`~/.cache/bazel/` 副产物，占满共享磁盘并拖垮其他栈；
2. 让"这次提交通过了吗"变成"这台机器现在的环境能编过吗"——宿主目录里可能残留旧输出、旧工具链和旧 `bazel-*` 软链；
3. 让一次 `rm -rf` 或缓存清理就能改变结论，且没有任何证据可以复现。

因此编译只发生在 Forgejo 为本次运行新建的一次性容器里：镜像固定、参数固定、输出随容器销毁。宿主机唯一允许的构建动作是 `podman build -f deploy/ci/Containerfile`（只装工具链，不编项目源码）。

## Runner 与任务容器

- Forgejo：`http://100.121.231.24:3001/`（本机回环入口 `http://127.0.0.1:3001/`），仓库 `wayne/zenagent`。
- Runner：K3s `vm-ci` 命名空间内的 `forgejo-runner-cpp`（标签 `k3s-cpp`，与 `k3s-local` 常规池隔离，无 `docker.sock`）。`quality.yml` 收敛为单 Job `quality`（`--depth=1` 浅克隆 + 顺序执行同树去重、分类、静态契约/单测与 K3s Job 派发）；所有 Bazel 编译、单测与覆盖率统一经 `deploy/ci/k3s_ci_job.py` 派发为 `vm-ci` 命名空间内的一次性隔离 K3s Job（镜像 `registry.vm-local-infra.svc.cluster.local:5000/zen-ci-toolchain:ubuntu24-bazel8.4.2`，通过 `initContainer` 上传源码快照到 `emptyDir`、通过 `output-collector` sidecar 回收 `/ci-output` 并在退出/中断时清理 Job）。
- 任务容器上限（由 `deploy/ci/k3s_ci_job.py` 的 K3s Job `resources.limits` 固定）：内存 3 GiB、4 CPU；任务超时 45 分钟（`nightly-coverage` 60 分钟）。
- Runner 代理透传：`k3s_ci_job.py` 仅透传非回环代理地址至 K3s Job 容器（过滤 `127.0.0.1`/`localhost` 避免指向 Pod 自身），并设置 `NO_PROXY`。
- 工作区隔离：K3s Job 将 `emptyDir` 挂在 `/workspace`（设置 `GITHUB_WORKSPACE=/workspace`），源码解压到 `/workspace/source`（`CI_WORKSPACE=/workspace/source`），`CI_SCRATCH=/workspace/.ci`、`CI_RESULTS=/ci-output`。`container-guard.sh` 允许 `/workspace/source` 位于 `/workspace` 之下，拒绝工作区本身成为挂载点或落入其它宿主机挂载之下，且校验 `/opt/zen-ci-toolchain/cxx-abi.sha256` 等容器标记。
- 并发组按事件隔离：`zenagent-quality-${{ ... }}`，`master`/`main` push 保持 `cancel-in-progress: false` 串行排队不取消（防止增量 diff 漏检及 Baton 将 `cancelled` 判红）；`workflow_dispatch` 按 `source_ref` 隔离，与主干队列和其他 PR 解耦。
- 跨仓 `compile.lock` 资源准入与共享仓库缓存：K3s Job 默认挂载 `vm-ci-deps-cache` PVC 至 `/ci-coordination`（设置 `CI_COORDINATION_DIR=/ci-coordination` 与 `CI_BAZEL_REPO_CACHE_DIR=/ci-coordination/bazel-repo-cache`），`checks.sh` 自动对 `/ci-coordination/compile.lock` 加独占 `flock` 与 `video_maker` 串行化 C++ 编译；未挂载时（如本地 `reproduce.sh`）平滑降级为单仓并发组 + 容器内存/磁盘预检，不破坏 `container-guard.sh` 的工作区隔离边界。

Bazel 的运行预算必须装进 3 GiB：`--jobs=2`（编译并发）、`--local_resources=memory=2048`、`--local_test_jobs=4`（GTest 并行测试并发）、JVM `-Xmx1g`。调大任何一个之前先按 [排障](#排障) 复现一次峰值，不要把"能跑完一次"当作余量证明。

### 磁盘、内存门槛与阶段耗时指标

磁盘与内存门槛统一位于 `deploy/ci/bazel-ci-config.json`（`min_disk_gib: 6`、`min_memory_mib: 2048`），`checks.sh` 从该单一来源读取；工作流禁止覆盖 `CI_MIN_DISK_GIB` / `CI_MIN_MEMORY_MIB`（`contract-check.sh` 会直接拒绝）。

`checks.sh` 预检同时校验 `/proc/meminfo` 的 `MemAvailable` 与 cgroup v2 `memory.max - memory.current` 余量，并在每个阶段（`preflight`、可选 `compile_lock`、`build`、`verify_build`、`test`、`verify_test`、`total`）前后采集可用磁盘与内存，写入 `$CI_RESULTS/phase-metrics.jsonl` 随 `ci-bazel-evidence` 上传。

## 任务镜像

主构建镜像使用 K3s 本机 Registry 预烘焙的三仓统一 C++ 工具链镜像 `127.0.0.1:30500/zen-ci-toolchain:ubuntu24-bazel8.4.2`（集群内地址 `registry.vm-local-infra.svc.cluster.local:5000/zen-ci-toolchain:ubuntu24-bazel8.4.2`；本地回退构建定义见 `deploy/ci/Containerfile`）：

- 基础：Ubuntu 24.04 + 确定性 `/opt/zen-ci-toolchain/{packages.txt,cxx-abi-inputs.txt,cxx-abi.sha256}`。
- 工具链：`g++`/`gcc`/`libc6-dev`/`binutils`/`make`/`patch`（`.bazelrc` 与 `rules_cc 0.2.18` 的宿主 C++20 工具链）、`git`、`zlib1g-dev`、`python3`、`lcov`、`tini`、`openjdk-21-jdk-headless`（`@local_jdk` 与 `keytool`）。
- Node 24：供 Forgejo Actions 执行 `actions/upload-artifact@v3`。

工作流不用 `actions/checkout`，改用普通 `git clone` + `git fetch`（见下）。原因：仓库里的 `edge-agent-workspace`、`rig` 是 gitlink，长期没有对应 `.gitmodules` 条目，`actions/checkout` 收尾时无条件执行 `git submodule foreach --recursive`，会以 `fatal: No url found for submodule path` 退出 128，job 在第一步就失败。

`.gitmodules` 已补齐：`rig` 指向 `https://github.com/0xPlaygrounds/rig.git`（索引里的提交 `fdd3757` 在该仓库存在）；`edge-agent-workspace` 的提交 `c97f96e0` 在任何远端都不存在，因此保留路径映射、写占位 url（`example.invalid`）并设 `update = none`，让 `status`/`foreach`/`update --init` 都返回 0 而不去拉取不存在的仓库。补条目前后都实测过全新 clone。

CI 仍然用 `git clone` 而不是 Action：它少依赖一个需要 `node` 的远程 Action，行为完全在本仓库可见。CI 不需要任何子模块；如需改回 `actions/checkout`，先按 [操作手册](operations.md) 的方式验证一次 `git submodule foreach --recursive` 在全新 clone 上返回 0。

> 派发后的 run 只取 `source_ref`；`github.token` 通过 `http.extraHeader` 传给 `git clone`，令牌不出现在 URL 或日志里。
- Bazel 8.4.2 二进制从 `releases.bazel.build` 下载并按 sha256 校验后写入 `/usr/local/bin/bazel`；版本必须等于 `.bazelversion`。
- 镜像自带标记 `CI_CONTAINER=1`、`CI_IMAGE`、`CI_BAZEL_VERSION`，`container-guard.sh` 与 `contract-check.sh` 依赖它们判定"确实在 CI 运行时里"。

更新镜像（宿主执行，只装工具，不编项目）：

```bash
podman build --network host -t localhost/zen-ci:ubuntu24.04-bazel8.4.2 \
  -f deploy/ci/Containerfile .
```

改动 Bazel 版本时三处必须同步：`.bazelversion`、`Containerfile` 的 `ARG BAZEL_VERSION`（含新的 `BAZEL_SHA256`）、以及镜像 tag；`contract-check.sh` 会拒绝不一致。

镜像身份可观测性：`deploy/ci/write_identity.py` 会自动解析 Podman 注入容器的 `/run/.containerenv`（提取 `imageid`）并回退读取 `CI_IMAGE_DIGEST`，将 `image`、`image_id` 与 `image_digest`（`sha256:<image_id>`）写入 `identity.json`，即使本地镜像被重建也能从 `ci-source-identity` 唯一识别。

## Bazel 参数来源

`deploy/ci/bazel-ci-config.json` 是**唯一**的启动/构建/测试参数来源，`checks.sh` 从它读参数，不在工作流里另写一份：

- `startup_options`：`--nosystem_rc`/`--nohome_rc`（不受宿主或镜像里未知 bazelrc 影响）、JVM 堆与 CPU 数（容器生命周期内复用单一驻留 Bazel Server 并在 `checks.sh` 退出时通过 `trap` 执行 `bazel shutdown`，消除 `all` 的双次 `--batch` 冷启动）。
- `build_options`：`--jobs=2`、`--local_resources=memory=2048`、`--verbose_failures`。
- `test_options`：`--nocache_test_results`（必须真实执行）、`--local_test_jobs=4`、`--test_output=errors`、`--test_summary=detailed`。

Bazel 的下载（BCR 模块、`http_archive`、GitHub release、maven）走 Bazel 服务器 JVM，不认 `http_proxy`。`deploy/ci/proxy-bazelrc.sh` 把 Runner 注入的代理环境变量转成 `startup --host_jvm_args=-Dhttps.proxyHost=...`，并始终写入 JVM 下载连接/读取超时参数（`defaultConnectTimeout`/`defaultReadTimeout`），**不把任何机器地址写进仓库**。没有代理时它仅写入超时参数，构建照常进行。

## 检查范围与目标选择

普通 CI 固定两个范围：

| scope | 命令 | 覆盖 |
| --- | --- | --- |
| `build` | `bazel build //agentflow/...` | 框架全部 C++ 库、proto、JNI/Kotlin 目标编译通过 |
| `test` | `bazel test //tests/unit/...` | 单元测试全部执行且通过 |
| `all`（默认） | 容器内驻留 Bazel Server：`build --jobs=2` + `test --jobs=4 --local_test_jobs=4` | 单驻留 Server 零二次 JVM 冷启动与重复 Skyframe 分析，编译保 3Gi 并发红线、单测 4 路并行 |

- **全量兜底（`master` push、`conservative`、`nightly-coverage`）**：始终执行完整 `//agentflow/...` 与 `//tests/unit/...`。
- **`pre_merge` Scoped `rdeps` 选测（`deploy/ci/bazel_target_selector.py`）**：仅当 `workflow_dispatch` 且 `classification_mode=scoped`、`CI_COMPARISON_BASE` 可达且未触及全局构建/工具链/CI 配置（`MODULE.bazel`、`WORKSPACE*`、`.bazelrc`、`.bazelversion`、`bazel/**`、`.bcr-override/**`、`third_party/**`、`deploy/ci/**`、`.forgejo/**`、`*.bzl`）时，通过 `bazel query` `rdeps` 计算受影响的 `//agentflow/...` 与 `//tests/unit/...` 子集；任何异常、空测试集或全局变更均 Fail-Closed 回退全量，完整选测记录写入 `results/target-selection.json` 随 `ci-bazel-evidence` 上传。

新增/移动测试目标不需要改 CI；只要在 `//tests/unit/` 下，就会自动纳入。`//tests/integration`、`//tests/smoke`、`//tests/repro` 依赖模型文件或外部服务，不在普通 CI 范围。

## 证据门槛

`deploy/ci/verify-results.py` 不接受"退出码 0"当作结论：

- build：BEP 必须有 `buildFinished{overallSuccess:true}`，并且存在 `actionCompleted` 事件（否则是"分析通过、什么都没编"）。
- test：对 BEP 中每个 `testSummary`，`bazel-testlogs/<label>/test.xml` 必须存在、非空，`tests > 0`，`failures/errors == 0`，Bazel 状态 `PASSED`；出现 `testResult{cachedLocally:true}` 直接失败。
- 结果写入 `results/identity.json`、`results/*.bep.jsonl`、`results/test-report.json`、`results/testlogs/<package>/<target>/test.xml`（原始 GTest XML，从 Bazel 输出树复制，因为 `bazel-testlogs` 是指向 output base 的符号链接，会随一次性容器消失），工作流始终上传为 `ci-source-identity`、`ci-bazel-evidence`、`ci-log`（保留 7 天）。

`identity.json` 记录 `source_sha`、`configuration_sha`、镜像 tag、`image_id`、`image_digest`、Bazel 版本、run/job/attempt（短路运行附带 `short_circuited` 与原因）。派发时传入的 `source_ref` 只是声明；结论必须同时核对 checkout 出来的 SHA 与 artifacts。

### 变更分类、短路与主干同树去重

- **同树去重（`deploy/ci/check_premerge_verified.py`）**：PR 在 `pre_merge_gate.py` 通过 `quality.yml` 后推送 `refs/ci-verified/quality/<tree_sha>`；合入 `master` 后若 `HEAD^{tree}` 命中即秒级短路并留存审计日志与 `identity.json`。`workflow_dispatch` 及人工绕过 Merge Queue 直合不短路。
- **变更分类（`deploy/ci/change_classifier.py` + `deploy/ci/doc_checks.py`）**：将 `comparison_base..HEAD` 分类为 `cpp`、`ci_contract`、`non_business`（输出 `skip_all` 与 `skip_quality` 兼容字段）。单 Job `quality` 内按步骤短路：纯文档/设计/编排白名单改动运行 `git diff --check` + Markdown 相对链接检查后秒级短路；仅非构建输入 CI 编排脚本改动只跑静态契约与 Python `unittest`；构建输入级 CI 文件（含分类器、选测器与同树校验脚本自身）、C++/Bazel 源码、空 diff、未知路径、force-push、缺失/全零/不可达 `comparison_base` 或默认 `workflow_dispatch`（非 `scoped`）一律 Fail-Closed 保守执行完整静态契约 + 隔离 K3s Job Bazel 构建与测试。

## 缓存策略

每次运行仍使用容器内私有 `--output_user_root`，单测始终强制 `--nocache_test_results` 与 `--modify_execution_info=^TestRunner$=+no-cache`（绝不缓存或从远端读取测试运行结果）；15 GiB 本地 `--disk_cache` 已彻底退役（`checks.sh` 显式传 `--disk_cache=`）。

1. **三仓 Action Key 对齐**：
   - `MODULE.bazel` 固定 `rules_cc 0.2.18`，`.bazelversion` 固定 `8.4.2`；
   - `.bazelrc` 固定 `build --cxxopt=-std=c++20 --host_cxxopt=-std=c++20 --incompatible_strict_action_env --features=layering_check`，确保 `@com_google_protobuf`、`@abseil-cpp`、`@boringssl`、`@googletest` 与 `//agentflow/...` 在三仓之间产出一致的 Action Hash。
2. **K3s `vm-local-infra/zen-bazel-cache` 共享远端编译缓存（`deploy/ci/bazel_remote_cache.py`）**：
   - 校验运行时 `dpkg-query` 清单与 `/opt/zen-ci-toolchain/packages.txt` 一致后，读取 `/opt/zen-ci-toolchain/cxx-abi.sha256` 构建 `/zen-linux-amd64-<cxx_abi_sha256>` 缓存端点；
   - **CI 读写分离**：`quality.yml` 的 `verify` 启用 `enable-openid-connect: true` 连接 `https://host.containers.internal:30843`（K3s Pod 内默认 `:8443`）；仅受保护 `master`/`main` push 与经 `refs/pre-merge/pr-*` 校验的 Merge Queue `pre_merge` 队头启用 `--remote_upload_local_results=true`，其余 PR/分支运行锁定只读并发送无效字节 `PUT` 探针断言 Envoy 返回 `HTTP 403`；
   - **本地容器只读复用**：`deploy/ci/reproduce.py` 检测到宿主机 `~/.config/zen-cache/{ca.pem,readonly.header}` 时只读挂入 `/run/zen-cache` 连接 `https://127.0.0.1:30843`（强制只读 + `403` 探针），零投毒风险。
3. **共享 `--repository_cache`（`deploy/ci/cache_governance.py`）**：
   - 工作流默认挂载受管命名卷 `baton-ci-bazel-repo-cache:/ci-repo-cache`（`CI_BAZEL_REPO_CACHE_DIR=/ci-repo-cache/bazel-repo-cache`），仅缓存外部依赖源码压缩包，配额上限 2048 MiB（磁盘达 80% 警戒线时自动按 mtime LRU 裁剪至 1024 MiB）。

## 不做的检查

- **Android arm64 交叉编译**：需要 NDK r28b（约 4 GiB）与单独工具链注册，超出 3 GiB 任务预算和当前磁盘余量。需要时另建专用镜像与工作流，不与普通 CI 混跑。
- **ASan/UBSan**：`.bazelrc` 已有 `--config=asan/ubsan`，但同机运行会让运行时翻倍。作为独立可选工作流再加。
- **Kotlin/Gradle 全量构建**：`//agentflow/...` 已覆盖 JNI/Kotlin 目标编译；Android 打包不在本仓库 CI 范围。
- **部署、发布、模型调用**：普通 CI 不接触业务凭据，不调用付费模型。

## 排障

| 现象 | 判断 | 处理 |
| --- | --- | --- |
| `Server terminated abruptly (error code: 14 ... recvmsg:Connection reset by peer)` | Bazel 服务器 JVM 被 cgroup OOM kill | 降低 `--jobs` 或 `--local_ram_resources`；不要抬高容器内存上限来"修好"一次运行 |
| `ci preflight: NGiB free, MGiB required` | 容器内可用磁盘不足（M 来自 `bazel-ci-config.json` 的 `min_disk_gib`） | 先在宿主腾出空间（见下），再重跑；不要降低门槛掩盖 |
| 构建进行到一半 `fatal error: error closing /tmp/ccXXXX.s: No space left on device` | 启动时够、跑到中途被写满：本机可用空间低于全量构建的实际峰值 | 先看 `ci-log` 里 `build:` 与 `build finished;` 两次磁盘读数的差值估算峰值，再腾空间；必要时按实测峰值调 `min_disk_gib` |
| `ci contract: ... differs from the job image` | `.bazelversion`、图片 ARG、镜像 tag 不一致 | 同步三处并重建镜像 |
| `missing image localhost/zen-ci:...` | Runner 主机没有该镜像 | 在宿主按 [任务镜像](#任务镜像) 构建；不要改成拉取公网镜像 |
| `container guard: workspace ... is a mount point` | 有人把宿主 checkout 挂进容器编译 | 改为容器内私有副本（`reproduce.sh` 或工作流 checkout） |
| 下载超时 / `Connection reset` 指向 github/BCR | 代理未传入 Bazel JVM | 确认 Runner 注入的 `https_proxy` 存在，`proxy-bazelrc.sh` 输出非空 |
| `no field ... ` / artifact 为空 | 该次运行没跑到该步骤 | 按 artifacts 判断实际执行到哪一步，不要用状态位推断 |
| `fj run logs` 报 `querying Loki for workflow logs` | 本机未部署 Loki 日志后端 | 读 Forgejo 存储里的原始任务日志（只读）：`podman cp forgejo-server:/data/gitea/actions_log/wayne/zenagent/<bucket>/<task>.log.zst /tmp/x.log.zst && zstd -dc /tmp/x.log.zst`；不要为此改造 Forgejo 或另写日志客户端 |
| `Job 'CI contracts' failed` 但日志无错 | 先看任务日志里的第一次错误；`docker exec ... node` 报 `executable file 'node' not found` 是镜像缺 node | 重建镜像并核对 `node --version`；不要在工作流里临时装 node |
| 任务在 `docker pull image=localhost/zen-ci:...` 处报 `Error response from daemon: connection refused` | 宿主 `podman.service` 正在重启（其他栈的 compose 活动也会触发），与 CI 配置无关 | 确认 `podman info` 与 socket `_ping` 恢复后重新派发；不要因此改工作流或镜像 |
| 镜像突然「不存在」/ `image not known`，本机也没人删过 | 其他任务执行了 `podman image prune`（本机曾把 `zen-ci` 和 `ubuntu:24.04` 一起清掉） | 按 [任务镜像](#任务镜像) 重建后再派发；重建后 `identity.json` 会记录新的 `image_id`/`image_digest`，重要结论可通过 `ci-source-identity` 核对实际镜像身份 |

宿主磁盘清理只针对可再生成的内容（镜像缓存、旧容器、悬空卷），清理前确认没有正在运行的 CI 或业务栈；不要删别人的卷来腾空间。
