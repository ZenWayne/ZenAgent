#!/usr/bin/env python3
"""Scoped Bazel `rdeps` target selector for ZenAgent Forgejo CI.

Used by `deploy/ci/checks.sh` when `CI_TARGET_SELECTION_MODE=scoped` (enabled
only on `workflow_dispatch` with `classification_mode=scoped` and a reachable
`CI_COMPARISON_BASE`).

Design invariants (Fail-Closed):
  - `master`/`main` push, `conservative` mode, `nightly-coverage`, or any
    missing/unreachable `base_sha` always falls back to full targets
    (`//agentflow/...` and `//tests/unit/...`).
  - Any modification to global build, toolchain, Starlark (`*.bzl`), or CI
    configuration files always falls back to full targets.
  - Any `bazel query` error/timeout or empty required target set falls back to
    full targets so `verify-results.py` non-empty build/test evidence is never
    weakened.

Uses only the Python 3 standard library.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import json
from pathlib import Path
import re
import subprocess
import sys
import time
from typing import Callable

_REPO_ROOT = Path(__file__).resolve().parents[2]
if str(_REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(_REPO_ROOT))

from deploy.ci.change_classifier import NON_BUSINESS_DOMAIN, ZERO_SHA, classify_path  # noqa: E402

DEFAULT_BUILD_TARGETS: tuple[str, ...] = ("//agentflow/...",)
DEFAULT_TEST_TARGETS: tuple[str, ...] = ("//tests/unit/...",)
DEFAULT_QUERY_TIMEOUT_SEC = 90.0

_SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
_SAFE_LABEL_RE = re.compile(r"^[A-Za-z0-9_./:@+-]+$")

# Any change matching these exact paths, prefixes, or suffixes may affect the
# entire build graph or CI contract and MUST fall back to full targets.
GLOBAL_FALLBACK_EXACT: frozenset[str] = frozenset(
    {
        "MODULE.bazel",
        "MODULE.bazel.lock",
        "WORKSPACE",
        "WORKSPACE.bazel",
        ".bazelrc",
        ".bazelversion",
        "BUILD",
        "BUILD.bazel",
        "CMakeLists.txt",
    }
)

GLOBAL_FALLBACK_PREFIXES: tuple[str, ...] = (
    "bazel/",
    ".bcr-override/",
    "third_party/",
    "deploy/ci/",
    ".forgejo/",
)

CmdRunner = Callable[..., subprocess.CompletedProcess[str]]


@dataclass(frozen=True)
class TargetSelectionResult:
    requested_mode: str
    effective_mode: str
    scope: str
    base_sha: str
    changed_files: tuple[str, ...]
    mapped_labels: tuple[str, ...]
    build_targets: tuple[str, ...]
    test_targets: tuple[str, ...]
    fallback: bool
    fallback_reason: str
    query_duration_sec: float = 0.0

    def to_dict(self) -> dict[str, object]:
        return {
            "schema_version": 1,
            "requested_mode": self.requested_mode,
            "effective_mode": self.effective_mode,
            "scope": self.scope,
            "base_sha": self.base_sha,
            "changed_files": list(self.changed_files),
            "mapped_labels": list(self.mapped_labels),
            "build_targets": list(self.build_targets),
            "test_targets": list(self.test_targets),
            "fallback": self.fallback,
            "fallback_reason": self.fallback_reason,
            "query_duration_sec": round(self.query_duration_sec, 3),
        }


def _default_run_cmd(
    args: list[str],
    *,
    cwd: Path | None = None,
    timeout: float = 60.0,
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        args,
        cwd=str(cwd) if cwd is not None else None,
        capture_output=True,
        text=True,
        check=False,
        timeout=timeout,
    )


def _normalize_path(raw: str) -> str:
    norm = raw.strip().replace("\\", "/")
    while norm.startswith("./"):
        norm = norm[2:]
    return norm


def is_global_fallback_path(raw_path: str) -> bool:
    """Return True if modifying `raw_path` requires full build/test fallback."""
    norm = _normalize_path(raw_path)
    if not norm:
        return True
    if norm in GLOBAL_FALLBACK_EXACT:
        return True
    if any(norm.startswith(prefix) for prefix in GLOBAL_FALLBACK_PREFIXES):
        return True
    if norm.endswith(".bzl"):
        return True
    return False


def _find_enclosing_package(workspace: Path, rel_path: str) -> str | None:
    """Return the nearest enclosing Bazel package (repo-relative, '' for root), or None."""
    cur = Path(rel_path).parent
    while True:
        pkg_dir = workspace / cur if str(cur) not in ("", ".") else workspace
        if (pkg_dir / "BUILD.bazel").is_file() or (pkg_dir / "BUILD").is_file():
            return "" if str(cur) in ("", ".") else cur.as_posix()
        if str(cur) in ("", "."):
            return None
        cur = cur.parent


def map_path_to_bazel_label(workspace: Path, raw_path: str) -> str | None:
    """Map a changed repo-relative path to a Bazel target/source label, or None on ambiguity."""
    norm = _normalize_path(raw_path)
    if not norm or ".." in norm.split("/"):
        return None

    name = Path(norm).name
    if name in ("BUILD", "BUILD.bazel"):
        parent = Path(norm).parent.as_posix()
        if parent in ("", "."):
            return None
        label = f"//{parent}:all"
        return label if _SAFE_LABEL_RE.match(label) else None

    pkg = _find_enclosing_package(workspace, norm)
    if pkg is None or pkg == "":
        return None

    full_path = workspace / norm
    if full_path.is_file():
        rel_in_pkg = norm[len(pkg) + 1 :] if norm.startswith(f"{pkg}/") else norm
        label = f"//{pkg}:{rel_in_pkg}"
    else:
        # Deleted file: conservatively expand to all targets in its enclosing package.
        label = f"//{pkg}:all"
    return label if _SAFE_LABEL_RE.match(label) else None


def _full_fallback(
    *,
    requested_mode: str,
    scope: str,
    base_sha: str,
    reason: str,
    changed_files: tuple[str, ...] = (),
    mapped_labels: tuple[str, ...] = (),
    query_duration_sec: float = 0.0,
) -> TargetSelectionResult:
    return TargetSelectionResult(
        requested_mode=requested_mode,
        effective_mode="full",
        scope=scope,
        base_sha=base_sha,
        changed_files=changed_files,
        mapped_labels=mapped_labels,
        build_targets=DEFAULT_BUILD_TARGETS,
        test_targets=DEFAULT_TEST_TARGETS,
        fallback=(requested_mode == "scoped"),
        fallback_reason=reason,
        query_duration_sec=query_duration_sec,
    )


def _detect_changed_files(
    workspace: Path,
    base_sha: str,
    *,
    run_cmd: CmdRunner,
) -> tuple[list[str] | None, str]:
    base = (base_sha or "").strip().lower()
    if not _SHA40_RE.match(base) or base == ZERO_SHA:
        return None, "comparison base missing, invalid, or all-zero"

    verify = run_cmd(
        ["git", "-C", str(workspace), "rev-parse", "--verify", "--quiet", f"{base}^{{commit}}"],
        cwd=workspace,
        timeout=15.0,
    )
    if verify.returncode != 0:
        return None, f"comparison base {base[:12]} is not reachable in workspace"

    diff = run_cmd(
        [
            "git",
            "-c",
            "core.quotePath=false",
            "-C",
            str(workspace),
            "diff",
            "--no-renames",
            "--name-only",
            f"{base}..HEAD",
        ],
        cwd=workspace,
        timeout=30.0,
    )
    if diff.returncode != 0:
        return None, f"git diff failed ({diff.returncode}): {(diff.stderr or '').strip()}"

    files = [_normalize_path(line) for line in diff.stdout.splitlines() if line.strip()]
    if not files:
        return None, "empty git diff against comparison base"
    return files, ""


def _run_bazel_query(
    bazel_cmd: list[str],
    query_expr: str,
    *,
    workspace: Path,
    repo_cache: str,
    timeout_sec: float,
    run_cmd: CmdRunner,
) -> tuple[list[str] | None, str]:
    cmd = [*bazel_cmd, "query", "--noshow_progress", "--ui_event_filters=-info,-stdout"]
    if repo_cache:
        cmd.append(f"--repository_cache={repo_cache}")
    cmd.append(query_expr)
    try:
        res = run_cmd(cmd, cwd=workspace, timeout=timeout_sec)
    except subprocess.TimeoutExpired:
        return None, f"bazel query timed out after {timeout_sec:g}s"
    if res.returncode != 0:
        err = (res.stderr or res.stdout or "").strip()
        first_line = err.splitlines()[-1] if err else f"exit code {res.returncode}"
        return None, f"bazel query failed: {first_line}"
    targets = sorted({line.strip() for line in res.stdout.splitlines() if line.strip().startswith("//")})
    return targets, ""


def select_targets(
    *,
    workspace: Path,
    base_sha: str,
    mode: str,
    scope: str,
    bazel_cmd: list[str],
    repo_cache: str = "",
    query_timeout_sec: float = DEFAULT_QUERY_TIMEOUT_SEC,
    run_cmd: CmdRunner = _default_run_cmd,
    monotonic_fn: Callable[[], float] = time.monotonic,
) -> TargetSelectionResult:
    """Compute build and test target sets for `checks.sh` (Fail-Closed to full)."""
    req_mode = (mode or "full").strip().lower()
    norm_base = (base_sha or "").strip().lower()
    if req_mode != "scoped":
        return _full_fallback(
            requested_mode=req_mode,
            scope=scope,
            base_sha=norm_base,
            reason=f"mode={req_mode} uses full targets",
        )

    changed_files, diff_err = _detect_changed_files(workspace, norm_base, run_cmd=run_cmd)
    if changed_files is None:
        return _full_fallback(
            requested_mode=req_mode,
            scope=scope,
            base_sha=norm_base,
            reason=diff_err,
        )

    changed_tuple = tuple(changed_files)
    business_files: list[str] = []
    for path in changed_files:
        if is_global_fallback_path(path):
            return _full_fallback(
                requested_mode=req_mode,
                scope=scope,
                base_sha=norm_base,
                changed_files=changed_tuple,
                reason=f"global build/toolchain/CI file changed: {path}",
            )
        domains, known = classify_path(path)
        if not known:
            return _full_fallback(
                requested_mode=req_mode,
                scope=scope,
                base_sha=norm_base,
                changed_files=changed_tuple,
                reason=f"unknown path requires full CI: {path}",
            )
        if domains == {NON_BUSINESS_DOMAIN}:
            continue
        business_files.append(path)

    if not business_files:
        return _full_fallback(
            requested_mode=req_mode,
            scope=scope,
            base_sha=norm_base,
            changed_files=changed_tuple,
            reason="no business files remaining after filtering non-business paths",
        )

    mapped_labels: list[str] = []
    for path in business_files:
        label = map_path_to_bazel_label(workspace, path)
        if label is None:
            return _full_fallback(
                requested_mode=req_mode,
                scope=scope,
                base_sha=norm_base,
                changed_files=changed_tuple,
                reason=f"could not map changed file to a Bazel package target: {path}",
            )
        if label not in mapped_labels:
            mapped_labels.append(label)

    labels_tuple = tuple(mapped_labels)
    union_expr = " + ".join(f'"{lbl}"' for lbl in labels_tuple)
    started = monotonic_fn()

    build_targets: list[str] = []
    test_targets: list[str] = []

    if scope in ("build", "all"):
        res_build, err_build = _run_bazel_query(
            bazel_cmd,
            f'kind("rule", rdeps(//agentflow/..., {union_expr}))',
            workspace=workspace,
            repo_cache=repo_cache,
            timeout_sec=query_timeout_sec,
            run_cmd=run_cmd,
        )
        if res_build is None:
            return _full_fallback(
                requested_mode=req_mode,
                scope=scope,
                base_sha=norm_base,
                changed_files=changed_tuple,
                mapped_labels=labels_tuple,
                reason=err_build,
                query_duration_sec=max(0.0, monotonic_fn() - started),
            )
        build_targets = res_build

    if scope in ("test", "all"):
        res_test, err_test = _run_bazel_query(
            bazel_cmd,
            f'kind(".*_test rule", rdeps(//tests/unit/..., {union_expr}))',
            workspace=workspace,
            repo_cache=repo_cache,
            timeout_sec=query_timeout_sec,
            run_cmd=run_cmd,
        )
        if res_test is None:
            return _full_fallback(
                requested_mode=req_mode,
                scope=scope,
                base_sha=norm_base,
                changed_files=changed_tuple,
                mapped_labels=labels_tuple,
                reason=err_test,
                query_duration_sec=max(0.0, monotonic_fn() - started),
            )
        test_targets = res_test

    elapsed = max(0.0, monotonic_fn() - started)

    if scope == "build" and not build_targets:
        return _full_fallback(
            requested_mode=req_mode,
            scope=scope,
            base_sha=norm_base,
            changed_files=changed_tuple,
            mapped_labels=labels_tuple,
            reason="scoped rdeps produced zero //agentflow/... targets",
            query_duration_sec=elapsed,
        )

    if scope in ("test", "all") and not test_targets:
        return _full_fallback(
            requested_mode=req_mode,
            scope=scope,
            base_sha=norm_base,
            changed_files=changed_tuple,
            mapped_labels=labels_tuple,
            reason="scoped rdeps produced zero //tests/unit/... targets; falling back to full suite",
            query_duration_sec=elapsed,
        )

    return TargetSelectionResult(
        requested_mode=req_mode,
        effective_mode="scoped",
        scope=scope,
        base_sha=norm_base,
        changed_files=changed_tuple,
        mapped_labels=labels_tuple,
        build_targets=tuple(build_targets),
        test_targets=tuple(test_targets),
        fallback=False,
        fallback_reason="",
        query_duration_sec=elapsed,
    )


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="bazel_target_selector.py",
        description="Select Bazel build/test targets via scoped rdeps with Fail-Closed full fallback.",
    )
    parser.add_argument("--workspace", type=Path, required=True, help="Workspace root directory.")
    parser.add_argument("--base-sha", default="", help="Comparison base commit SHA.")
    parser.add_argument("--mode", default="full", help="Requested selection mode: full or scoped.")
    parser.add_argument("--scope", choices=("build", "test", "all"), default="all")
    parser.add_argument(
        "--bazel-cmd-json",
        default='["bazel"]',
        help="JSON array of the base Bazel command (including startup options).",
    )
    parser.add_argument("--repo-cache", default="", help="Optional --repository_cache directory.")
    parser.add_argument(
        "--query-timeout",
        type=float,
        default=DEFAULT_QUERY_TIMEOUT_SEC,
        help="Timeout in seconds for each bazel query invocation.",
    )
    parser.add_argument("--output", type=Path, required=True, help="Output JSON evidence path.")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        bazel_cmd = json.loads(args.bazel_cmd_json)
        if not isinstance(bazel_cmd, list) or not all(isinstance(x, str) and x for x in bazel_cmd):
            raise ValueError("must be a non-empty JSON string array")
    except Exception as exc:
        print(f"error: invalid --bazel-cmd-json: {exc}", file=sys.stderr)
        return 2

    result = select_targets(
        workspace=args.workspace.resolve(),
        base_sha=args.base_sha,
        mode=args.mode,
        scope=args.scope,
        bazel_cmd=bazel_cmd,
        repo_cache=args.repo_cache.strip(),
        query_timeout_sec=max(5.0, float(args.query_timeout)),
    )
    payload = result.to_dict()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(json.dumps(payload, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
