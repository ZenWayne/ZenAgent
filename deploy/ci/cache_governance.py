#!/usr/bin/env python3
"""Bazel `--repository_cache` governance and disk watermark preflight (80%/85%).

Local 15 GiB `--disk_cache` has been retired in favor of the K3s `vm-local-infra`
shared `zen-bazel-cache` (`deploy/ci/bazel_remote_cache.py`), eliminating repeated
85% hard-watermark circuit trips on the shared host filesystem.

Responsibilities:
  - Validate and auto-create out-of-workspace `--repository_cache` directories
    (refusing symlinks or paths inside `CI_WORKSPACE`).
  - Bound `--repository_cache` to `repo_cache_max_mib` (default 3072 MiB; when
    scratch or cache disk usage >= `warn_percent` 80%, shrink to
    `min(max_bytes, max(max_bytes // 2, 1792 MiB))` so the ~1.35 GiB active
    Bzlmod working set is never evicted) via mtime LRU pruning.
  - Reject legacy `--disk-cache-dir` / `CI_BAZEL_DISK_CACHE_DIR` with an explicit
    deprecation warning and always return `"disk_cache": ""`.
  - Enforce `min_disk_gib` and 80%/85% disk watermark preflight checks.

Uses only the Python 3 standard library.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil

_LOCK_INPUTS: tuple[str, ...] = (
    "MODULE.bazel.lock",
    "MODULE.bazel",
    ".bazelversion",
    ".bazelrc",
)

DEFAULT_REPO_CACHE_MAX_MIB = 3072
DEFAULT_REPO_CACHE_WARN_FLOOR_MIB = 1792


def is_outside_workspace(candidate: Path, workspace: Path) -> bool:
    """Return True iff `candidate` is strictly outside `workspace`."""
    ws = workspace.resolve()
    cand = candidate.resolve()
    try:
        cand.relative_to(ws)
        return False
    except ValueError:
        return True


def _has_symlink_component_from_existing_ancestor(path: Path) -> bool:
    """Return True if `path` or any existing ancestor up to `/` is a symlink."""
    cur = path
    while True:
        if cur.is_symlink():
            return True
        parent = cur.parent
        if parent == cur:
            return False
        cur = parent


def compute_cache_key(
    workspace: Path,
    *,
    project: str = "zen",
    bazel_version: str = "",
    os_name: str | None = None,
    arch: str | None = None,
) -> str:
    """Compute 4-element lock identity `<project>-<os>-<arch>-bazel<ver>-<lockhash12>`."""
    sys_os = (os_name or platform.system() or "linux").strip().lower()
    sys_arch = (arch or platform.machine() or "x86_64").strip().lower()
    ver = (bazel_version or "").strip()
    if not ver:
        bv_file = workspace / ".bazelversion"
        ver = bv_file.read_text(encoding="utf-8").strip() if bv_file.is_file() else "unknown"

    hasher = hashlib.sha256()
    for rel in _LOCK_INPUTS:
        fp = workspace / rel
        hasher.update(rel.encode("utf-8"))
        hasher.update(b"\0")
        if fp.is_file():
            hasher.update(fp.read_bytes())
        hasher.update(b"\0")
    lock_hash = hasher.hexdigest()[:12]
    return f"{project}-{sys_os}-{sys_arch}-bazel{ver}-{lock_hash}"


def disk_usage_stats(path: Path) -> tuple[int, int]:
    """Return `(used_percent, free_gib)` for the filesystem hosting `path`."""
    usage = shutil.disk_usage(path)
    used_pct = int((usage.used * 100) / usage.total) if usage.total > 0 else 0
    free_gib = int(usage.free // (1024**3))
    return used_pct, free_gib


def prune_lru_cache(cache_root: Path, target_max_bytes: int) -> tuple[int, int]:
    """Prune oldest regular files in `cache_root` until total size <= `target_max_bytes`.

    Returns `(files_removed, bytes_reclaimed)`.
    """
    if not cache_root.is_dir():
        return 0, 0

    entries: list[tuple[float, int, Path]] = []
    total_bytes = 0
    for root, _, filenames in os.walk(cache_root):
        for name in filenames:
            fp = Path(root) / name
            try:
                if fp.is_symlink():
                    continue
                st = fp.stat()
            except OSError:
                continue
            entries.append((st.st_mtime, st.st_size, fp))
            total_bytes += st.st_size

    if total_bytes <= target_max_bytes:
        return 0, 0

    entries.sort(key=lambda item: item[0])
    removed = 0
    reclaimed = 0
    for _, size, fp in entries:
        if total_bytes <= target_max_bytes:
            break
        try:
            fp.unlink()
            removed += 1
            reclaimed += size
            total_bytes -= size
        except OSError:
            continue

    return removed, reclaimed


def evaluate_cache_and_watermark(
    *,
    workspace: Path,
    scratch: Path,
    bazel_version: str,
    warn_percent: int = 80,
    hard_limit_percent: int = 85,
    min_disk_gib: int = 6,
    repo_cache_max_mib: int = DEFAULT_REPO_CACHE_MAX_MIB,
    repo_cache_warn_floor_mib: int = DEFAULT_REPO_CACHE_WARN_FLOOR_MIB,
    repo_cache_dir: str = "",
    disk_cache_dir: str = "",
) -> dict[str, object]:
    """Evaluate disk watermark, bound `--repository_cache`, and enforce `--disk_cache` retirement."""
    warnings: list[str] = []
    used_pct_before, _ = disk_usage_stats(scratch)

    cache_key = compute_cache_key(workspace, bazel_version=bazel_version)
    resolved_repo_cache = ""
    pruned_files = 0
    pruned_bytes = 0

    if disk_cache_dir.strip():
        warnings.append(
            "local --disk_cache is retired in favor of K3s shared zen-bazel-cache; "
            f"ignoring CI_BAZEL_DISK_CACHE_DIR={disk_cache_dir.strip()}"
        )

    if repo_cache_dir.strip():
        cand = Path(repo_cache_dir.strip())
        if (
            not cand.is_absolute()
            or _has_symlink_component_from_existing_ancestor(cand)
            or not is_outside_workspace(cand, workspace)
        ):
            warnings.append(f"ignoring invalid, symlinked, or in-workspace CI_BAZEL_REPO_CACHE_DIR: {repo_cache_dir}")
        else:
            parent_ok = True
            if not cand.exists():
                try:
                    cand.mkdir(parents=True, exist_ok=True)
                except OSError:
                    parent_ok = False
            if parent_ok and cand.is_dir() and os.access(cand, os.W_OK | os.X_OK):
                resolved_path = cand.resolve()
                repo_used_before, _ = disk_usage_stats(resolved_path)
                effective_used = max(used_pct_before, repo_used_before)
                max_bytes = max(0, repo_cache_max_mib) * 1024 * 1024
                warn_floor_bytes = max(0, repo_cache_warn_floor_mib) * 1024 * 1024
                if effective_used >= warn_percent:
                    target_bytes = min(max_bytes, max(max_bytes // 2, warn_floor_bytes))
                else:
                    target_bytes = max_bytes
                pruned_files, pruned_bytes = prune_lru_cache(resolved_path, target_bytes)
                resolved_repo_cache = str(resolved_path)
            else:
                warnings.append(f"ignoring unwritable or unavailable CI_BAZEL_REPO_CACHE_DIR: {repo_cache_dir}")

    used_pct, free_gib = disk_usage_stats(scratch)
    preflight_ok = True
    fail_reason = ""
    if free_gib < min_disk_gib:
        preflight_ok = False
        fail_reason = f"{free_gib}GiB free, {min_disk_gib}GiB required"
    elif used_pct >= hard_limit_percent and free_gib < (min_disk_gib * 2):
        preflight_ok = False
        fail_reason = (
            f"disk usage {used_pct}% >= {hard_limit_percent}% hard watermark with only "
            f"{free_gib}GiB free (< {min_disk_gib * 2}GiB safety floor)"
        )
    elif used_pct >= hard_limit_percent:
        warnings.append(
            f"disk usage {used_pct}% reached {hard_limit_percent}% hard watermark "
            f"({free_gib}GiB free); local --disk_cache retired, using K3s remote cache"
        )
    elif used_pct >= warn_percent:
        warnings.append(f"disk usage {used_pct}% reached {warn_percent}% warning watermark ({free_gib}GiB free)")

    return {
        "preflight_ok": preflight_ok,
        "fail_reason": fail_reason,
        "disk_used_percent": used_pct,
        "disk_free_gib": free_gib,
        "cache_key": cache_key,
        "repository_cache": resolved_repo_cache,
        "disk_cache": "",
        "pruned_files": pruned_files,
        "pruned_bytes": pruned_bytes,
        "warnings": warnings,
    }


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="cache_governance.py",
        description="Evaluate Bazel --repository_cache bounds and 80%/85% disk watermark preflight.",
    )
    parser.add_argument("--workspace", type=Path, required=True)
    parser.add_argument("--scratch", type=Path, required=True)
    parser.add_argument("--bazel-version", default="")
    parser.add_argument("--warn-percent", type=int, default=80)
    parser.add_argument("--hard-limit-percent", type=int, default=85)
    parser.add_argument("--min-disk-gib", type=int, default=6)
    parser.add_argument("--repo-cache-max-mib", type=int, default=DEFAULT_REPO_CACHE_MAX_MIB)
    parser.add_argument("--repo-cache-warn-floor-mib", type=int, default=DEFAULT_REPO_CACHE_WARN_FLOOR_MIB)
    parser.add_argument("--repo-cache-dir", default="")
    parser.add_argument("--disk-cache-dir", default="")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    result = evaluate_cache_and_watermark(
        workspace=args.workspace,
        scratch=args.scratch,
        bazel_version=args.bazel_version,
        warn_percent=args.warn_percent,
        hard_limit_percent=args.hard_limit_percent,
        min_disk_gib=args.min_disk_gib,
        repo_cache_max_mib=args.repo_cache_max_mib,
        repo_cache_warn_floor_mib=args.repo_cache_warn_floor_mib,
        repo_cache_dir=args.repo_cache_dir,
        disk_cache_dir=args.disk_cache_dir,
    )
    print(json.dumps(result, ensure_ascii=False))
    return 0 if result["preflight_ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
