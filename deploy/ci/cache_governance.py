#!/usr/bin/env python3
"""Layered Bazel cache key isolation and disk watermark governance (80%/85%).

Implements Baton Pipeline Standard (§3.1 / §3.2 / §3.3) for `zen`:
  - Separates long-lived dependency cache (`--repository_cache`) from
    rebuildable build artifact cache (`--disk_cache`).
  - Isolates build cache directories by 4-element cache key:
    `zen-<os>-<arch>-bazel<version>-<lockfile_sha12>`.
  - Refuses any cache directory located inside the source workspace.
  - Enforces single-repo cache size quota (`disk_cache_max_mib`) and
    80% warning / 85% hard redline disk watermarks via LRU mtime pruning.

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
import sys

_LOCK_INPUTS: tuple[str, ...] = (
    "MODULE.bazel.lock",
    "MODULE.bazel",
    ".bazelversion",
    ".bazelrc",
)


def is_outside_workspace(candidate: Path, workspace: Path) -> bool:
    """Return True iff `candidate` is strictly outside `workspace`."""
    ws = workspace.resolve()
    cand = candidate.resolve()
    try:
        cand.relative_to(ws)
        return False
    except ValueError:
        return True


def compute_cache_key(
    workspace: Path,
    *,
    project: str = "zen",
    bazel_version: str = "",
    os_name: str | None = None,
    arch: str | None = None,
) -> str:
    """Compute 4-element cache key `<project>-<os>-<arch>-bazel<ver>-<lockhash12>`."""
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
    free_gib = int(usage.free // (1024 ** 3))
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
                st = fp.stat()
            except OSError:
                continue
            entries.append((st.st_mtime, st.st_size, fp))
            total_bytes += st.st_size

    if total_bytes <= target_max_bytes:
        return 0, 0

    # Oldest mtime first (LRU eviction).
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
    disk_cache_max_mib: int = 15360,
    repo_cache_dir: str = "",
    disk_cache_dir: str = "",
) -> dict[str, object]:
    """Evaluate disk watermark and resolve safe layered Bazel cache paths."""
    warnings: list[str] = []
    used_pct_before, free_gib_before = disk_usage_stats(scratch)

    resolved_repo_cache = ""
    if repo_cache_dir.strip():
        cand = Path(repo_cache_dir.strip())
        if cand.is_dir() and is_outside_workspace(cand, workspace):
            resolved_repo_cache = str(cand.resolve())
        else:
            warnings.append(f"ignoring invalid or in-workspace CI_BAZEL_REPO_CACHE_DIR: {repo_cache_dir}")

    cache_key = compute_cache_key(workspace, bazel_version=bazel_version)
    resolved_disk_cache = ""
    pruned_files = 0
    pruned_bytes = 0

    if disk_cache_dir.strip():
        base_cand = Path(disk_cache_dir.strip())
        if base_cand.is_dir() and os.access(base_cand, os.W_OK) and is_outside_workspace(base_cand, workspace):
            cache_used_before, _ = disk_usage_stats(base_cand)
            effective_used_before = max(used_pct_before, cache_used_before)
            max_bytes = max(0, disk_cache_max_mib) * 1024 * 1024
            if effective_used_before >= warn_percent:
                # Aggressive prune (half quota) when scratch or cache PVC is at/above 80% warning line.
                target_bytes = max_bytes // 2
            else:
                target_bytes = max_bytes
            pruned_files, pruned_bytes = prune_lru_cache(base_cand, target_bytes)
            scratch_used_after, _ = disk_usage_stats(scratch)
            cache_used_after, _ = disk_usage_stats(base_cand)
            effective_used_after = max(scratch_used_after, cache_used_after)
            if effective_used_after >= hard_limit_percent:
                warnings.append(
                    f"disk usage {effective_used_after}% (scratch={scratch_used_after}%, cache={cache_used_after}%) "
                    f">= {hard_limit_percent}% hard watermark after pruning; "
                    f"disabling persistent --disk_cache for this run"
                )
            else:
                keyed_dir = base_cand.resolve() / cache_key
                keyed_dir.mkdir(parents=True, exist_ok=True)
                resolved_disk_cache = str(keyed_dir)
        else:
            warnings.append(f"ignoring invalid, unwritable, or in-workspace CI_BAZEL_DISK_CACHE_DIR: {disk_cache_dir}")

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
            f"({free_gib}GiB free); persistent build cache growth disabled"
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
        "disk_cache": resolved_disk_cache,
        "pruned_files": pruned_files,
        "pruned_bytes": pruned_bytes,
        "warnings": warnings,
    }


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="cache_governance.py",
        description="Evaluate Bazel layered cache paths and 80%/85% disk watermark governance.",
    )
    parser.add_argument("--workspace", type=Path, required=True)
    parser.add_argument("--scratch", type=Path, required=True)
    parser.add_argument("--bazel-version", default="")
    parser.add_argument("--warn-percent", type=int, default=80)
    parser.add_argument("--hard-limit-percent", type=int, default=85)
    parser.add_argument("--min-disk-gib", type=int, default=6)
    parser.add_argument("--disk-cache-max-mib", type=int, default=15360)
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
        disk_cache_max_mib=args.disk_cache_max_mib,
        repo_cache_dir=args.repo_cache_dir,
        disk_cache_dir=args.disk_cache_dir,
    )
    print(json.dumps(result, ensure_ascii=False))
    return 0 if result["preflight_ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
