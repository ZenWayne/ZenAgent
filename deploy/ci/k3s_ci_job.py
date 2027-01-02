#!/usr/bin/env python3
"""Run ZenAgent Forgejo CI verification inside an isolated, disposable K3s Job.

Designed for the `k3s-cpp` Forgejo runner (which executes inside a K3s Pod
in namespace `vm-ci` without `/var/run/docker.sock`). Guarantees zero host or
runner-pod compilation by dispatching every Bazel build/test/coverage run into
a fresh K3s `batch/v1` Job using the immutable `zen-ci-toolchain` image:

  1. Uses the runner's in-cluster Kubernetes ServiceAccount (or explicit
     `KUBECONFIG`) to target namespace `vm-ci`.
  2. Uploads a tarball snapshot of `source` into an `emptyDir` volume via an
     `initContainer` (`snapshot-loader`) so no host checkout is ever mounted.
  3. Runs `deploy/ci/checks.sh <scope>` (or `nightly-coverage`) inside `ci-task`
     with `3Gi` memory / `4` CPU limits, optional `vm-ci-deps-cache` PVC
     (`/ci-coordination` for cross-repo `compile.lock` and shared
     `bazel-repo-cache`), and K3s `zen-bazel-cache` OIDC remote cache.
  4. Streams `ci-task` logs in real time, collects all artifacts from `/ci-output`
     via the `output-collector` sidecar into `--output`, and deletes the Job on
     exit or SIGTERM/SIGINT.

Uses only the Python 3 standard library.
"""

from __future__ import annotations

import argparse
import atexit
from collections.abc import Callable, Mapping
from dataclasses import dataclass
from datetime import datetime, timezone
import io
import json
import os
from pathlib import Path
import secrets
import signal
import subprocess
import sys
import tarfile
import tempfile
import time
from typing import Any
import urllib.parse

DEFAULT_NAMESPACE = "vm-ci"
DEFAULT_TOOLCHAIN_IMAGE = (
    "registry.vm-local-infra.svc.cluster.local:5000/zen-ci-toolchain:ubuntu24-bazel8.4.2"
)
DEFAULT_K3S_CACHE_ORIGIN = "https://zen-bazel-cache.vm-local-infra.svc.cluster.local:8443"
DEFAULT_DEPS_CACHE_PVC = "vm-ci-deps-cache"
IN_CLUSTER_SA_DIR = Path("/var/run/secrets/kubernetes.io/serviceaccount")
OUTPUT_COLLECTOR_GRACE_SECONDS = 120

VALID_MODES: tuple[str, ...] = ("quality", "nightly-coverage")
VALID_SCOPES: tuple[str, ...] = ("build", "test", "all")

DIRECT_NO_PROXY_DOMAINS: tuple[str, ...] = (
    "maven.aliyun.com",
    ".aliyun.com",
    "mirrors.tencent.com",
    "mirrors.cloud.tencent.com",
    "cdn.azul.com",
    ".azul.com",
    "bcr.bazel.build",
    "releases.bazel.build",
)
DEFAULT_NO_PROXY_ENTRIES: tuple[str, ...] = (
    "127.0.0.1",
    "localhost",
    "host.containers.internal",
    "zen-bazel-cache",
    ".svc",
    ".cluster.local",
    *DIRECT_NO_PROXY_DOMAINS,
)

_LOOPBACK_REGISTRY_PREFIXES: tuple[str, ...] = (
    "127.0.0.1:30500/",
    "localhost:30500/",
)
_IN_CLUSTER_REGISTRY_PREFIX = "registry.vm-local-infra.svc.cluster.local:5000/"
_PROXY_URL_ENV_KEYS = frozenset({"HTTP_PROXY", "HTTPS_PROXY", "http_proxy", "https_proxy"})
_BLOCKED_WAITING_REASONS = frozenset(
    {
        "ImagePullBackOff",
        "ErrImagePull",
        "ErrImageNeverPull",
        "InvalidImageName",
        "CreateContainerConfigError",
        "CreateContainerError",
        "RunContainerError",
    }
)

PASSTHROUGH_ENV_KEYS: tuple[str, ...] = (
    "ACTIONS_ID_TOKEN_REQUEST_URL",
    "ACTIONS_ID_TOKEN_REQUEST_TOKEN",
    "CI_ZEN_CACHE_ORIGIN",
    "CI_ZEN_CACHE_CA_B64",
    "CI_ZEN_CACHE_CAPTURE",
    "CI_ZEN_CACHE_REQUIRED",
    "CI_ZEN_CACHE_DISABLED",
    "CI_COMPARISON_BASE",
    "CI_CLASSIFICATION_MODE",
    "CI_TARGET_SELECTION_MODE",
    "CI_DIFF_COVERAGE_MODE",
    "CI_DIFF_COVERAGE_THRESHOLD",
    "CI_WITH_DIFF_COVERAGE",
    "FORGEJO_FETCH_TOKEN",
    "FORGEJO_SERVER_URL",
    "FORGEJO_ACTIONS",
    "GITEA_ACTIONS",
    "GITHUB_ACTIONS",
    "GITHUB_EVENT_NAME",
    "GITHUB_SHA",
    "GITHUB_REF",
    "GITHUB_REF_NAME",
    "GITHUB_REPOSITORY",
    "GITHUB_RUN_ID",
    "GITHUB_RUN_NUMBER",
    "GITHUB_RUN_ATTEMPT",
    "GITHUB_JOB",
    "GITHUB_WORKFLOW_REF",
    "HTTP_PROXY",
    "HTTPS_PROXY",
    "http_proxy",
    "https_proxy",
    "NO_PROXY",
    "no_proxy",
)


class K3sCiJobError(RuntimeError):
    """Raised on K3s CI Job setup, submission, or runtime failures."""


@dataclass(frozen=True)
class ClusterTarget:
    kubeconfig: str
    context: str
    in_cluster: bool


def _is_loopback_proxy_url(value: str) -> bool:
    stripped = value.strip()
    if not stripped:
        return True
    parsed = urllib.parse.urlsplit(stripped if "://" in stripped else f"http://{stripped}")
    return (parsed.hostname or "").lower() in {"127.0.0.1", "localhost", "::1"}


def normalize_in_cluster_image(image: str) -> str:
    """Rewrite loopback registry tags to the in-cluster K3s registry service."""
    stripped = image.strip()
    if not stripped:
        return DEFAULT_TOOLCHAIN_IMAGE
    for prefix in _LOOPBACK_REGISTRY_PREFIXES:
        if stripped.startswith(prefix):
            return _IN_CLUSTER_REGISTRY_PREFIX + stripped[len(prefix) :]
    return stripped


def _kubectl_env(base_env: Mapping[str, str] | None = None) -> dict[str, str]:
    env = dict(os.environ if base_env is None else base_env)
    for key in ("HTTPS_PROXY", "HTTP_PROXY", "ALL_PROXY", "https_proxy", "http_proxy", "all_proxy"):
        env.pop(key, None)
    env["NO_PROXY"] = "*"
    env["no_proxy"] = "*"
    return env


def build_kubectl_cmd(
    target: ClusterTarget,
    args: list[str],
    *,
    request_timeout: str = "30s",
) -> list[str]:
    cmd = ["kubectl"]
    if target.kubeconfig:
        cmd.extend(["--kubeconfig", target.kubeconfig])
    if target.context:
        cmd.extend(["--context", target.context])
    cmd.append(f"--request-timeout={request_timeout}")
    cmd.extend(args)
    return cmd


def default_kubectl_runner(
    cmd: list[str],
    *,
    input_text: str | None = None,
    input_bytes: bytes | None = None,
    env: Mapping[str, str] | None = None,
) -> subprocess.CompletedProcess[Any]:
    run_env = _kubectl_env(env)
    if input_bytes is not None:
        return subprocess.run(cmd, input=input_bytes, capture_output=True, env=run_env, check=False)
    return subprocess.run(
        cmd,
        input=input_text,
        capture_output=True,
        text=True,
        env=run_env,
        check=False,
    )


def has_in_cluster_env(
    sa_dir: Path = IN_CLUSTER_SA_DIR,
    env: Mapping[str, str] | None = None,
) -> bool:
    source_env = os.environ if env is None else env
    return bool((source_env.get("KUBERNETES_SERVICE_HOST") or "").strip()) and (sa_dir / "token").is_file()


def _write_in_cluster_kubeconfig(sa_dir: Path, api_server: str) -> str:
    ca_file = sa_dir / "ca.crt"
    token_file = sa_dir / "token"
    if not ca_file.is_file():
        raise K3sCiJobError(f"in-cluster ServiceAccount CA certificate missing: {ca_file}")
    cfg = {
        "apiVersion": "v1",
        "kind": "Config",
        "clusters": [
            {
                "name": "in-cluster",
                "cluster": {
                    "server": api_server,
                    "certificate-authority": str(ca_file),
                },
            }
        ],
        "users": [{"name": "in-cluster", "user": {"tokenFile": str(token_file)}}],
        "contexts": [{"name": "in-cluster", "context": {"cluster": "in-cluster", "user": "in-cluster"}}],
        "current-context": "in-cluster",
    }
    fd, path = tempfile.mkstemp(prefix="zen-k3s-ci-", suffix=".kubeconfig")
    try:
        os.chmod(path, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            json.dump(cfg, handle)
    except Exception:
        Path(path).unlink(missing_ok=True)
        raise
    atexit.register(lambda p=path: Path(p).unlink(missing_ok=True))
    return path


def resolve_cluster_target(
    namespace: str,
    *,
    sa_dir: Path = IN_CLUSTER_SA_DIR,
    env: Mapping[str, str] | None = None,
) -> ClusterTarget:
    source_env = os.environ if env is None else env
    if has_in_cluster_env(sa_dir, source_env):
        ns_file = sa_dir / "namespace"
        if ns_file.is_file():
            sa_namespace = ns_file.read_text(encoding="utf-8").strip()
            if sa_namespace and sa_namespace != namespace:
                raise K3sCiJobError(
                    f"in-cluster ServiceAccount namespace {sa_namespace!r} does not match target namespace {namespace!r}"
                )
        host = (source_env.get("KUBERNETES_SERVICE_HOST") or "").strip()
        port = (source_env.get("KUBERNETES_SERVICE_PORT") or "443").strip() or "443"
        host_fmt = f"[{host}]" if ":" in host and not host.startswith("[") else host
        kubeconfig = _write_in_cluster_kubeconfig(sa_dir, f"https://{host_fmt}:{port}")
        return ClusterTarget(kubeconfig=kubeconfig, context="in-cluster", in_cluster=True)

    kubeconfig = (source_env.get("KUBECONFIG") or "").strip()
    if kubeconfig:
        return ClusterTarget(kubeconfig=kubeconfig, context="", in_cluster=False)
    raise K3sCiJobError(
        "neither in-cluster Kubernetes ServiceAccount nor KUBECONFIG is available"
    )


def _merge_no_proxy(existing: str, extra: tuple[str, ...] = DEFAULT_NO_PROXY_ENTRIES) -> str:
    entries: list[str] = []
    seen: set[str] = set()
    for raw in (*existing.split(","), *extra):
        item = raw.strip()
        if not item or item in seen:
            continue
        seen.add(item)
        entries.append(item)
    return ",".join(entries)


def _quality_task_script(scope: str) -> str:
    return (
        "set -euo pipefail\n"
        "trap 'touch /transfer/task-done' EXIT\n"
        "git config --global --add safe.directory '*'\n"
        "mkdir -p /workspace/.ci /ci-output\n"
        "cd /workspace/source\n"
        f"bash deploy/ci/checks.sh {scope} 2>&1 | tee /ci-output/ci.log\n"
        'if [[ "${CI_WITH_DIFF_COVERAGE:-false}" == "true" '
        '&& "${CI_DIFF_COVERAGE_MODE:-warn}" != "off" '
        f'&& ("{scope}" == "all" || "{scope}" == "test") '
        '&& -n "${CI_COMPARISON_BASE:-}" '
        '&& "${CI_COMPARISON_BASE:-}" != "0000000000000000000000000000000000000000" ]]; then\n'
        '  bash deploy/ci/proxy-bazelrc.sh "$CI_SCRATCH/proxy.bazelrc"\n'
        "  rc_extra=()\n"
        '  if [[ -f "$CI_SCRATCH/bazel-remote-cache.rc" ]]; then\n'
        '    rc_extra=("--bazelrc=$CI_SCRATCH/bazel-remote-cache.rc")\n'
        "  fi\n"
        "  unset FORGEJO_FETCH_TOKEN GH_TOKEN ACTIONS_ID_TOKEN_REQUEST_TOKEN ACTIONS_ID_TOKEN_REQUEST_URL CI_ZEN_CACHE_CA_B64\n"
        "  bazel --batch --nosystem_rc --nohome_rc \\\n"
        '    --output_user_root="$CI_SCRATCH/bazel" \\\n'
        '    --bazelrc="$CI_SCRATCH/proxy.bazelrc" \\\n'
        '    "${rc_extra[@]}" \\\n'
        "    coverage //tests/unit/... \\\n"
        "    '--instrumentation_filter=^//agentflow[/:]' \\\n"
        "    --combined_report=lcov \\\n"
        "    --disk_cache= \\\n"
        "    --jobs=2 --local_resources=memory=2048 --local_test_jobs=4 \\\n"
        "    --nocache_test_results --modify_execution_info=^TestRunner$=+no-cache 2>&1 | tee -a /ci-output/ci.log\n"
        '  lcov_file="bazel-out/_coverage/_coverage_report.dat"\n'
        '  if [[ -f "$lcov_file" ]]; then\n'
        '    cp "$lcov_file" /ci-output/coverage.lcov\n'
        "    python3 deploy/ci/coverage_diff.py \\\n"
        '      --repo-root "$PWD" \\\n'
        '      --base-ref "$CI_COMPARISON_BASE" \\\n'
        "      --lcov /ci-output/coverage.lcov \\\n"
        '      --mode "${CI_DIFF_COVERAGE_MODE:-warn}" \\\n'
        '      --threshold "${CI_DIFF_COVERAGE_THRESHOLD:-70.0}" \\\n'
        "      --summary-json /ci-output/diff-coverage.json \\\n"
        "      --summary-md /ci-output/diff-coverage.md 2>&1 | tee -a /ci-output/ci.log\n"
        "  fi\n"
        "fi\n"
    )


def _nightly_coverage_task_script() -> str:
    return (
        "set -euo pipefail\n"
        "trap 'touch /transfer/task-done' EXIT\n"
        "git config --global --add safe.directory '*'\n"
        "mkdir -p /workspace/.ci /ci-output\n"
        "cd /workspace/source\n"
        "source deploy/ci/container-guard.sh\n"
        'bash deploy/ci/proxy-bazelrc.sh "$CI_SCRATCH/proxy.bazelrc"\n'
        "python3 deploy/ci/cache_governance.py \\\n"
        '  --workspace "$CI_WORKSPACE" \\\n'
        '  --scratch "$CI_SCRATCH" \\\n'
        '  --bazel-version "${CI_BAZEL_VERSION:-8.4.2}" \\\n'
        '  --repo-cache-dir "${CI_BAZEL_REPO_CACHE_DIR:-}" > "$CI_SCRATCH/cache-gov.json"\n'
        'repo_cache=$(python3 -c \'import json,sys;print(json.load(open(sys.argv[1]))["repository_cache"])\' "$CI_SCRATCH/cache-gov.json")\n'
        "repo_cache_args=()\n"
        '[[ -n "$repo_cache" ]] && repo_cache_args=("--repository_cache=$repo_cache")\n'
        'if [[ -n ${CI_COORDINATION_DIR:-} && -d ${CI_COORDINATION_DIR} && -w ${CI_COORDINATION_DIR} ]] && command -v flock >/dev/null 2>&1; then\n'
        '  coord_dir=$(realpath -- "$CI_COORDINATION_DIR")\n'
        '  ws_dir=$(realpath -- "$CI_WORKSPACE")\n'
        '  if [[ $coord_dir != "$ws_dir" && $coord_dir != "$ws_dir"/* ]]; then\n'
        '    exec 6>>"$coord_dir/compile.lock"\n'
        '    flock --exclusive 6\n'
        '    echo "nightly-coverage: acquired shared compile.lock in $coord_dir"\n'
        '  fi\n'
        'fi\n'
        "python3 deploy/ci/bazel_remote_cache.py configure \\\n"
        '  --workspace "$CI_WORKSPACE" \\\n'
        '  --scratch "$CI_SCRATCH" \\\n'
        '  --bazelrc-out "$CI_SCRATCH/remote-cache.bazelrc" \\\n'
        "  --status-out /ci-output/remote-cache-status.json >/dev/null\n"
        "unset FORGEJO_FETCH_TOKEN GH_TOKEN ACTIONS_ID_TOKEN_REQUEST_TOKEN ACTIONS_ID_TOKEN_REQUEST_URL CI_ZEN_CACHE_CA_B64\n"
        "bazel --batch --nosystem_rc --nohome_rc \\\n"
        "  --host_jvm_args=-Xmx1g --host_jvm_args=-XX:ActiveProcessorCount=4 \\\n"
        '  --output_user_root="$CI_SCRATCH/bazel-root" \\\n'
        '  --bazelrc="$CI_SCRATCH/proxy.bazelrc" \\\n'
        '  --bazelrc="$CI_SCRATCH/remote-cache.bazelrc" \\\n'
        "  coverage //tests/unit/... \\\n"
        "  '--instrumentation_filter=^//agentflow[/:]' \\\n"
        "  --combined_report=lcov \\\n"
        "  --disk_cache= \\\n"
        '  "${repo_cache_args[@]}" \\\n'
        "  --jobs=2 --local_resources=memory=2048 --local_test_jobs=4 \\\n"
        "  --nocache_test_results --modify_execution_info=^TestRunner$=+no-cache --test_output=errors \\\n"
        "  2>&1 | tee /ci-output/nightly-coverage.log\n"
        "cp bazel-out/_coverage/_coverage_report.dat /ci-output/nightly.lcov\n"
    )


def build_job_manifest(
    *,
    job_name: str,
    namespace: str,
    mode: str,
    scope: str,
    image: str,
    timeout_seconds: int = 2700,
    deps_cache_pvc: str | None = DEFAULT_DEPS_CACHE_PVC,
    env_overrides: Mapping[str, str] | None = None,
) -> dict[str, Any]:
    if mode not in VALID_MODES:
        raise ValueError(f"unsupported mode: {mode!r}")
    if scope not in VALID_SCOPES:
        raise ValueError(f"unsupported scope: {scope!r}")

    resolved_image = normalize_in_cluster_image(image)
    resolved_pvc = (deps_cache_pvc or "").strip()

    env_map: dict[str, str] = {
        "CI": "true",
        "CI_CONTAINER": "1",
        "CI_IMAGE": resolved_image,
        "GITHUB_WORKSPACE": "/workspace",
        "CI_WORKSPACE": "/workspace/source",
        "CI_SCRATCH": "/workspace/.ci",
        "CI_RESULTS": "/ci-output",
        "CI_ZEN_CACHE_ORIGIN": DEFAULT_K3S_CACHE_ORIGIN,
        "CI_ZEN_CACHE_CAPTURE": "1",
        "GIT_TERMINAL_PROMPT": "0",
    }
    if resolved_pvc:
        env_map["CI_COORDINATION_DIR"] = "/ci-coordination"
        env_map["CI_BAZEL_REPO_CACHE_DIR"] = "/ci-coordination/bazel-repo-cache"

    if env_overrides:
        for key in PASSTHROUGH_ENV_KEYS:
            val = env_overrides.get(key)
            if not val:
                continue
            if key in _PROXY_URL_ENV_KEYS and _is_loopback_proxy_url(val):
                continue
            env_map[key] = val

    if not env_map.get("FORGEJO_ACTIONS") and (
        env_map.get("GITEA_ACTIONS") == "true" or env_map.get("GITHUB_ACTIONS") == "true"
    ):
        env_map["FORGEJO_ACTIONS"] = "true"

    merged_no_proxy = _merge_no_proxy(
        ",".join(filter(None, (env_map.get("NO_PROXY", ""), env_map.get("no_proxy", ""))))
    )
    env_map["NO_PROXY"] = merged_no_proxy
    env_map["no_proxy"] = merged_no_proxy

    env_list = [{"name": k, "value": v} for k, v in sorted(env_map.items())]

    labels = {
        "app.kubernetes.io/managed-by": "zen-ci",
        "ci.zenagent.internal/mode": mode,
    }
    security_context = {"allowPrivilegeEscalation": False}

    task_volume_mounts: list[dict[str, Any]] = [
        {"name": "workspace", "mountPath": "/workspace"},
        {"name": "output", "mountPath": "/ci-output"},
        {"name": "transfer", "mountPath": "/transfer"},
    ]
    volumes: list[dict[str, Any]] = [
        {"name": "workspace", "emptyDir": {}},
        {"name": "transfer", "emptyDir": {}},
        {"name": "output", "emptyDir": {}},
    ]
    if resolved_pvc:
        volumes.append(
            {
                "name": "ci-coordination",
                "persistentVolumeClaim": {"claimName": resolved_pvc},
            }
        )
        task_volume_mounts.append({"name": "ci-coordination", "mountPath": "/ci-coordination"})

    script = _quality_task_script(scope) if mode == "quality" else _nightly_coverage_task_script()

    return {
        "apiVersion": "batch/v1",
        "kind": "Job",
        "metadata": {
            "name": job_name,
            "namespace": namespace,
            "labels": labels,
        },
        "spec": {
            "activeDeadlineSeconds": timeout_seconds,
            "backoffLimit": 0,
            "ttlSecondsAfterFinished": 600,
            "template": {
                "metadata": {"labels": labels},
                "spec": {
                    "restartPolicy": "Never",
                    "enableServiceLinks": False,
                    "automountServiceAccountToken": False,
                    "initContainers": [
                        {
                            "name": "snapshot-loader",
                            "image": resolved_image,
                            "imagePullPolicy": "IfNotPresent",
                            "command": [
                                "sh",
                                "-ec",
                                "until test -f /transfer/ready; do sleep 1; done",
                            ],
                            "volumeMounts": [
                                {"name": "workspace", "mountPath": "/workspace"},
                                {"name": "transfer", "mountPath": "/transfer"},
                            ],
                            "securityContext": dict(security_context),
                        }
                    ],
                    "containers": [
                        {
                            "name": "ci-task",
                            "image": resolved_image,
                            "imagePullPolicy": "IfNotPresent",
                            "workingDir": "/workspace",
                            "command": ["bash", "-c", script],
                            "env": env_list,
                            "resources": {
                                "requests": {"cpu": "500m", "memory": "1Gi"},
                                "limits": {"cpu": "4", "memory": "3Gi"},
                            },
                            "securityContext": dict(security_context),
                            "volumeMounts": task_volume_mounts,
                        },
                        {
                            "name": "output-collector",
                            "image": resolved_image,
                            "imagePullPolicy": "IfNotPresent",
                            "command": [
                                "sh",
                                "-ec",
                                (
                                    "waited=0; "
                                    "while [ ! -f /transfer/collected ]; do "
                                    "if [ -f /transfer/task-done ]; then "
                                    "waited=$((waited + 1)); "
                                    f'if [ "$waited" -ge {OUTPUT_COLLECTOR_GRACE_SECONDS} ]; then exit 0; fi; '
                                    "fi; "
                                    "sleep 1; "
                                    "done"
                                ),
                            ],
                            "resources": {
                                "requests": {"cpu": "50m", "memory": "64Mi"},
                                "limits": {"cpu": "200m", "memory": "128Mi"},
                            },
                            "securityContext": dict(security_context),
                            "volumeMounts": [
                                {"name": "output", "mountPath": "/ci-output", "readOnly": True},
                                {"name": "transfer", "mountPath": "/transfer"},
                            ],
                        },
                    ],
                    "volumes": volumes,
                },
            },
        },
    }


def create_source_tarball(source_dir: Path, archive_path: Path) -> None:
    """Pack `source_dir` (including `.git`) into a gzipped tarball for upload."""
    with tarfile.open(archive_path, "w:gz", compresslevel=1) as tf:
        for entry in sorted(source_dir.iterdir()):
            tf.add(entry, arcname=entry.name, recursive=True)


def extract_output_tarball(archive_bytes: bytes, output_dir: Path) -> None:
    """Safely extract `/ci-output` tarball bytes into `output_dir`."""
    output_dir.mkdir(parents=True, exist_ok=True)
    resolved_root = output_dir.resolve()
    extract_kwargs: dict[str, Any] = {"filter": "data"} if sys.version_info >= (3, 12) else {}
    try:
        with tarfile.open(fileobj=io.BytesIO(archive_bytes), mode="r:*") as tf:
            for member in tf.getmembers():
                if not (member.isfile() or member.isdir()):
                    continue
                target = (resolved_root / member.name).resolve()
                if target != resolved_root and resolved_root not in target.parents:
                    raise K3sCiJobError(f"unsafe path in CI output archive: {member.name!r}")
                tf.extract(member, path=resolved_root, **extract_kwargs)
    except tarfile.TarError as exc:
        raise K3sCiJobError(f"invalid CI output archive: {exc}") from exc


def _poll_pod_status(
    target: ClusterTarget,
    namespace: str,
    job_name: str,
    runner: Callable[..., subprocess.CompletedProcess[Any]],
) -> tuple[str, str]:
    res = runner(
        build_kubectl_cmd(
            target,
            ["get", "pods", "-n", namespace, "-l", f"job-name={job_name}", "-o", "json"],
        )
    )
    if res.returncode != 0:
        return "", "pending"
    try:
        items = json.loads(res.stdout or "{}").get("items") or []
    except json.JSONDecodeError:
        return "", "pending"
    if not items:
        return "", "pending"

    pod = items[0]
    pod_name = str(pod.get("metadata", {}).get("name") or "")
    status = pod.get("status") or {}

    for init_st in status.get("initContainerStatuses") or []:
        if init_st.get("name") != "snapshot-loader":
            continue
        state = init_st.get("state") or {}
        if "running" in state:
            return pod_name, "load"
        if "terminated" in state:
            term = state["terminated"] or {}
            exit_code = int(term.get("exitCode", 1))
            if exit_code != 0:
                reason = str(term.get("reason") or "InitFailed")
                return pod_name, f"blocked:{reason}:exitCode={exit_code}"
        waiting = state.get("waiting") or {}
        reason = str(waiting.get("reason") or "")
        if reason in _BLOCKED_WAITING_REASONS:
            return pod_name, f"blocked:{reason}:{waiting.get('message', '')}"

    for cont_st in status.get("containerStatuses") or []:
        if cont_st.get("name") != "ci-task":
            continue
        state = cont_st.get("state") or {}
        if "terminated" in state:
            exit_code = int(state["terminated"].get("exitCode", 1))
            return pod_name, f"exit:{exit_code}"
        if "running" in state:
            return pod_name, "running"
        waiting = state.get("waiting") or {}
        reason = str(waiting.get("reason") or "")
        if reason in _BLOCKED_WAITING_REASONS:
            return pod_name, f"blocked:{reason}:{waiting.get('message', '')}"

    if status.get("phase") == "Failed":
        reason = str(status.get("reason") or "PodFailed")
        message = str(status.get("message") or "")
        return pod_name, f"blocked:{reason}:{message}"

    return pod_name, "pending"


def _collect_output(
    target: ClusterTarget,
    namespace: str,
    pod_name: str,
    output_dir: Path,
    runner: Callable[..., subprocess.CompletedProcess[Any]],
) -> None:
    cmd = build_kubectl_cmd(
        target,
        ["exec", pod_name, "-n", namespace, "-c", "output-collector", "--", "tar", "-czf", "-", "-C", "/ci-output", "."],
        request_timeout="120s",
    )
    res = runner(cmd, input_bytes=b"")
    if res.returncode == 0 and res.stdout:
        extract_output_tarball(res.stdout, output_dir)
    else:
        stderr = res.stderr.decode("utf-8", errors="replace") if isinstance(res.stderr, bytes) else (res.stderr or "")
        print(f"warning: failed to collect /ci-output from {pod_name}: {stderr.strip()}", file=sys.stderr)

    runner(
        build_kubectl_cmd(
            target,
            ["exec", pod_name, "-n", namespace, "-c", "output-collector", "--", "touch", "/transfer/collected"],
            request_timeout="15s",
        )
    )


def _delete_job(
    target: ClusterTarget,
    namespace: str,
    job_name: str,
    runner: Callable[..., subprocess.CompletedProcess[Any]],
) -> None:
    runner(
        build_kubectl_cmd(
            target,
            ["delete", "job", job_name, "-n", namespace, "--ignore-not-found=true", "--propagation-policy=Background"],
            request_timeout="30s",
        )
    )


def run_k3s_ci_job(
    *,
    mode: str,
    scope: str,
    source_dir: Path,
    output_dir: Path,
    image: str = DEFAULT_TOOLCHAIN_IMAGE,
    namespace: str = DEFAULT_NAMESPACE,
    deps_cache_pvc: str | None = DEFAULT_DEPS_CACHE_PVC,
    timeout_seconds: int = 2700,
    runner: Callable[..., subprocess.CompletedProcess[Any]] = default_kubectl_runner,
    target: ClusterTarget | None = None,
    install_signals: bool = True,
) -> int:
    if not source_dir.is_dir():
        raise K3sCiJobError(f"source directory does not exist: {source_dir}")

    cluster_target = target or resolve_cluster_target(namespace)
    output_dir.mkdir(parents=True, exist_ok=True)
    run_id = secrets.token_hex(6)
    job_name = f"zen-ci-{mode[:7]}-{run_id}"

    manifest = build_job_manifest(
        job_name=job_name,
        namespace=namespace,
        mode=mode,
        scope=scope,
        image=image,
        timeout_seconds=timeout_seconds,
        deps_cache_pvc=deps_cache_pvc,
        env_overrides=os.environ,
    )

    cancelled_signal: list[int] = []
    log_proc_holder: list[subprocess.Popen[str] | None] = [None]
    prev_handlers: dict[int, Any] = {}
    cleaning_up = False

    def _on_signal(signum: int, _frame: Any) -> None:
        if not cancelled_signal:
            cancelled_signal.append(signum)
        if cleaning_up:
            return
        proc = log_proc_holder[0]
        if proc is not None and proc.poll() is None:
            proc.terminate()
        raise KeyboardInterrupt(f"received signal {signum}")

    if install_signals:
        for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
            prev_handlers[sig] = signal.getsignal(sig)
            signal.signal(sig, _on_signal)

    archive_path: Path | None = None
    job_created = False

    try:
        with tempfile.NamedTemporaryFile(prefix=f"{job_name}-", suffix=".tar.gz", delete=False) as tf:
            archive_path = Path(tf.name)
        create_source_tarball(source_dir, archive_path)
        size_kib = max(1, archive_path.stat().st_size // 1024)
        print(f"k3s-ci: created source snapshot ({size_kib} KiB) for job {namespace}/{job_name}", flush=True)

        job_created = True
        create_res = runner(
            build_kubectl_cmd(cluster_target, ["create", "-f", "-"]),
            input_text=json.dumps(manifest),
        )
        if create_res.returncode != 0:
            raise K3sCiJobError(f"failed to create K3s Job {job_name}: {(create_res.stderr or '').strip()}")

        deadline = time.monotonic() + timeout_seconds
        transferred = False
        fallback_log_name = "ci.log" if mode == "quality" else "nightly-coverage.log"
        streamed_log_lines: list[str] = []
        logs_attached_once = False
        last_log_utc: str | None = None

        while time.monotonic() < deadline:
            if cancelled_signal:
                break
            pod_name, state = _poll_pod_status(cluster_target, namespace, job_name, runner)
            if state.startswith("blocked:"):
                raise K3sCiJobError(f"K3s Job {namespace}/{job_name} blocked: {state}")
            if state == "load" and pod_name and not transferred:
                exec_cmd = build_kubectl_cmd(
                    cluster_target,
                    [
                        "exec",
                        "-i",
                        pod_name,
                        "-n",
                        namespace,
                        "-c",
                        "snapshot-loader",
                        "--",
                        "sh",
                        "-ec",
                        "mkdir -p /workspace/source && tar -xzf - -C /workspace/source && touch /transfer/ready",
                    ],
                    request_timeout=f"{max(60, int(deadline - time.monotonic()))}s",
                )
                exec_res = runner(exec_cmd, input_bytes=archive_path.read_bytes())
                if exec_res.returncode != 0:
                    stderr = (
                        exec_res.stderr.decode("utf-8", errors="replace")
                        if isinstance(exec_res.stderr, bytes)
                        else (exec_res.stderr or "")
                    )
                    raise K3sCiJobError(f"failed to upload source snapshot: {stderr.strip()}")
                transferred = True
                print(f"k3s-ci: uploaded snapshot to {pod_name}; waiting for ci-task...", flush=True)
                continue

            if state == "running" and pod_name and log_proc_holder[0] is None:
                log_args = ["logs", "-f", pod_name, "-n", namespace, "-c", "ci-task"]
                if logs_attached_once:
                    if last_log_utc:
                        log_args.append(f"--since-time={last_log_utc}")
                    else:
                        log_args.append("--tail=0")
                logs_attached_once = True
                logs_cmd = build_kubectl_cmd(cluster_target, log_args, request_timeout="0s")
                proc = subprocess.Popen(
                    logs_cmd,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    text=True,
                    env=_kubectl_env(),
                )
                log_proc_holder[0] = proc
                assert proc.stdout is not None
                for line in proc.stdout:
                    sys.stdout.write(line)
                    sys.stdout.flush()
                    streamed_log_lines.append(line)
                    last_log_utc = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
                proc.wait()
                last_log_utc = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
                log_proc_holder[0] = None
                time.sleep(1.0)
                continue

            if state.startswith("exit:"):
                exit_code = int(state.split(":", 1)[1])
                if pod_name:
                    _collect_output(cluster_target, namespace, pod_name, output_dir, runner)
                log_path = output_dir / fallback_log_name
                if not log_path.exists():
                    if streamed_log_lines:
                        log_path.write_text("".join(streamed_log_lines), encoding="utf-8")
                    elif pod_name:
                        logs_res = runner(
                            build_kubectl_cmd(
                                cluster_target,
                                ["logs", pod_name, "-n", namespace, "-c", "ci-task"],
                            )
                        )
                        if logs_res.returncode == 0 and logs_res.stdout:
                            log_path.write_text(logs_res.stdout, encoding="utf-8")
                if not streamed_log_lines and log_path.exists():
                    sys.stdout.write(log_path.read_text(encoding="utf-8", errors="replace"))
                    sys.stdout.flush()
                return exit_code

            time.sleep(1.0)

        if cancelled_signal:
            return 128 + cancelled_signal[0]
        raise K3sCiJobError(f"K3s Job {namespace}/{job_name} timed out after {timeout_seconds}s")
    except KeyboardInterrupt:
        sig = cancelled_signal[0] if cancelled_signal else signal.SIGINT
        return 128 + sig
    finally:
        cleaning_up = True
        proc = log_proc_holder[0]
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        if job_created:
            try:
                _delete_job(cluster_target, namespace, job_name, runner)
            except Exception as exc:  # pragma: no cover - best-effort cleanup
                print(f"warning: failed to delete K3s Job {job_name}: {exc}", file=sys.stderr)
        if archive_path is not None and archive_path.exists():
            archive_path.unlink(missing_ok=True)
        if install_signals:
            for sig, handler in prev_handlers.items():
                signal.signal(sig, handler)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="k3s_ci_job.py",
        description="Run ZenAgent CI verification inside a disposable K3s Job.",
    )
    parser.add_argument("--mode", default="quality", choices=VALID_MODES)
    parser.add_argument("--scope", default="all", choices=VALID_SCOPES)
    parser.add_argument("--source", type=Path, required=True, help="Cloned source directory.")
    parser.add_argument("--output", type=Path, required=True, help="Directory to collect /ci-output artifacts into.")
    parser.add_argument(
        "--image",
        default=os.environ.get("CI_IMAGE") or DEFAULT_TOOLCHAIN_IMAGE,
        help="Toolchain image for the disposable K3s Job.",
    )
    parser.add_argument(
        "--namespace",
        default=os.environ.get("CI_K3S_NAMESPACE") or DEFAULT_NAMESPACE,
        help="Target K3s namespace (default: vm-ci).",
    )
    parser.add_argument(
        "--deps-cache-pvc",
        default=os.environ.get("CI_DEPS_CACHE_PVC", DEFAULT_DEPS_CACHE_PVC),
        help="Optional PVC for /ci-coordination (compile.lock + bazel-repo-cache). Empty disables.",
    )
    parser.add_argument("--timeout-seconds", type=int, default=2700)
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        return run_k3s_ci_job(
            mode=args.mode,
            scope=args.scope,
            source_dir=args.source.resolve(),
            output_dir=args.output.resolve(),
            image=args.image,
            namespace=args.namespace,
            deps_cache_pvc=args.deps_cache_pvc or None,
            timeout_seconds=args.timeout_seconds,
        )
    except K3sCiJobError as exc:
        print(f"k3s-ci error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
