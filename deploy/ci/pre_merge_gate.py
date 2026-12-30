#!/usr/bin/env python3
"""Baton `hooks.pre_merge` gate: run ZenAgent Forgejo CI before squash merge.

Executed by `baton-runner` in the repository root right after Merge Queue
updates the head PR branch (`behind_by == 0`) and before `gh pr merge`.

Uses only the Python 3 standard library and delegates Forgejo/GitHub auth to
existing `git`, `fj`, and `gh` CLIs.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass, replace
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from typing import Any, Callable, Sequence

_REPO_ROOT = Path(__file__).resolve().parents[2]
if str(_REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(_REPO_ROOT))

from deploy.ci.change_classifier import ClassificationResult, classify_changes  # noqa: E402
from deploy.ci.check_premerge_verified import verified_tree_ref  # noqa: E402
from deploy.ci.doc_checks import run_doc_checks  # noqa: E402

_SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
_SAFE_PR_RE = re.compile(r"^[0-9]+$")
_SAFE_BRANCH_RE = re.compile(r"^[A-Za-z0-9._/-]+$")
_SYNTHETIC_COMMIT_ENV: dict[str, str] = {
    "GIT_AUTHOR_NAME": "baton-synthetic",
    "GIT_AUTHOR_EMAIL": "baton@local",
    "GIT_COMMITTER_NAME": "baton-synthetic",
    "GIT_COMMITTER_EMAIL": "baton@local",
    "GIT_AUTHOR_DATE": "2026-01-01T00:00:00Z",
    "GIT_COMMITTER_DATE": "2026-01-01T00:00:00Z",
}

DEFAULT_FORGEJO_HOST = "127.0.0.1:3001"
DEFAULT_FORGEJO_REPO = "wayne/zenagent"
DEFAULT_FORGEJO_REMOTE = "forgejo"
DEFAULT_ORIGIN_REMOTE = "origin"
DEFAULT_GITHUB_REPO = "ZenWayne/ZenAgent"
DEFAULT_BASE_BRANCH = "master"
DEFAULT_POLL_INTERVAL_SEC = 10.0
DEFAULT_TIMEOUT_SEC = 1680.0
DEFAULT_STALL_TIMEOUT_SEC = 300.0
DEFAULT_DISPATCH_LOCATE_TIMEOUT_SEC = 30.0
DEFAULT_RED_MASTER_LABELS: tuple[str, ...] = ("ci-fix", "hotfix")
DEFAULT_SUITE = "quality"
DEFAULT_RUNNER = "k3s-cpp"
EXIT_CODE_CONFLICT = 3
EX_TEMPFAIL = 75

_ACTIVE_RUN_STATUSES: frozenset[str] = frozenset(
    {"waiting", "running", "queued", "in_progress", "pending", "blocked"}
)
_RUNNING_STALL_STATUSES: frozenset[str] = frozenset({"running", "in_progress"})
_CANCELLED_RUN_STATUSES: frozenset[str] = frozenset({"cancelled", "canceled"})
_SUCCESS_RUN_STATUSES: frozenset[str] = frozenset({"success", "succeeded", "passed"})
_FAILURE_STATUS_STATES: frozenset[str] = frozenset(
    {"failure", "failed", "error", "timed_out", "cancelled", "canceled"}
)

CmdRunner = Callable[..., subprocess.CompletedProcess[str]]


class _GateInterrupted(BaseException):
    """Raised internally when pre_merge_gate receives SIGTERM/SIGINT."""

    def __init__(self, signum: int) -> None:
        super().__init__(f"received signal {signum}")
        self.signum = signum


@dataclass(frozen=True)
class GateConfig:
    repo_root: Path
    pr_number: str
    head_sha: str
    base_branch: str = DEFAULT_BASE_BRANCH
    github_repo: str = DEFAULT_GITHUB_REPO
    forgejo_host: str = DEFAULT_FORGEJO_HOST
    forgejo_repo: str = DEFAULT_FORGEJO_REPO
    forgejo_remote: str = DEFAULT_FORGEJO_REMOTE
    origin_remote: str = DEFAULT_ORIGIN_REMOTE
    poll_interval_sec: float = DEFAULT_POLL_INTERVAL_SEC
    timeout_sec: float = DEFAULT_TIMEOUT_SEC
    stall_timeout_sec: float = DEFAULT_STALL_TIMEOUT_SEC
    dispatch_locate_timeout_sec: float = DEFAULT_DISPATCH_LOCATE_TIMEOUT_SEC
    runner: str = DEFAULT_RUNNER
    check_master_health: bool = True
    allow_red_master: bool = False
    allow_red_master_labels: tuple[str, ...] = DEFAULT_RED_MASTER_LABELS
    report_github_status: bool = False
    worktree_path: Path | None = None
    synthetic_merge: bool = False
    target_base_sha: str = ""
    batch_head_shas: tuple[str, ...] = ()


@dataclass(frozen=True)
class SyntheticMergeEntry:
    head_sha: str
    commit_sha: str
    tree_sha: str

    def to_dict(self) -> dict[str, str]:
        return {
            "head_sha": self.head_sha,
            "commit_sha": self.commit_sha,
            "tree_sha": self.tree_sha,
        }


@dataclass(frozen=True)
class SyntheticMergeResult:
    target_base_sha: str
    entries: tuple[SyntheticMergeEntry, ...]
    final_commit_sha: str
    final_tree_sha: str
    changed_files: list[str]


@dataclass(frozen=True)
class SyntheticMergeConflict:
    pr_number: str
    target_base_sha: str
    conflicted_sha: str
    conflicted_index: int
    conflicted_with_base: bool
    batch_head_shas: tuple[str, ...]
    prior_merged_shas: tuple[str, ...]
    conflicted_files: tuple[str, ...]
    detail: str

    def to_dict(self) -> dict[str, Any]:
        return {
            "status": "conflict",
            "exit_code": EXIT_CODE_CONFLICT,
            "pr_number": self.pr_number,
            "target_base_sha": self.target_base_sha,
            "conflicted_sha": self.conflicted_sha,
            "conflicted_index": self.conflicted_index,
            "conflicted_with_base": self.conflicted_with_base,
            "batch_head_shas": list(self.batch_head_shas),
            "prior_merged_shas": list(self.prior_merged_shas),
            "conflicted_files": list(self.conflicted_files),
            "detail": self.detail,
        }


class SyntheticMergeConflictError(RuntimeError):
    """Raised when `git merge-tree --write-tree` reports a merge conflict."""

    def __init__(self, conflict: SyntheticMergeConflict) -> None:
        super().__init__(
            f"merge conflict at index {conflict.conflicted_index} ({conflict.conflicted_sha[:12]}): "
            f"conflicted_with_base={conflict.conflicted_with_base}"
        )
        self.conflict = conflict


@dataclass(frozen=True)
class ForgejoRun:
    suite: str
    api_id: int
    index_in_repo: int
    status: str
    html_url: str
    title: str
    updated_at: str = ""
    reused: bool = False


def _default_run_cmd(
    args: list[str],
    *,
    cwd: Path | None = None,
    timeout: float = 60.0,
    extra_env: dict[str, str] | None = None,
) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    env["GIT_TERMINAL_PROMPT"] = "0"
    if extra_env:
        env.update(extra_env)
    return subprocess.run(
        args,
        cwd=str(cwd) if cwd is not None else None,
        capture_output=True,
        text=True,
        check=False,
        env=env,
        timeout=timeout,
    )


def _parse_bool_env(raw: str | None) -> bool:
    return (raw or "").strip().lower() in ("1", "true", "yes", "on")


def _parse_batch_head_shas(raw: str | None) -> tuple[str, ...]:
    if not raw or not raw.strip():
        return ()
    tokens = [tok.strip().lower() for tok in re.split(r"[\s,]+", raw.strip()) if tok.strip()]
    return tuple(tokens)


def _fj_api_json(
    endpoint: str,
    *,
    host: str,
    run_cmd: CmdRunner,
    cwd: Path,
    timeout: float = 30.0,
) -> tuple[int, Any, str]:
    res = run_cmd(
        ["fj", "api", endpoint, "--host", host],
        cwd=cwd,
        timeout=timeout,
    )
    if res.returncode != 0:
        return res.returncode, None, (res.stderr or res.stdout or "").strip()
    try:
        return 0, json.loads(res.stdout or "{}"), ""
    except json.JSONDecodeError as exc:
        return 1, None, f"invalid JSON from fj api {endpoint}: {exc}"


def _extract_latest_status_states(payload: Any) -> list[tuple[str, str]]:
    if not isinstance(payload, dict):
        return []
    raw_statuses = payload.get("statuses")
    if not isinstance(raw_statuses, list):
        return []
    latest: dict[str, str] = {}
    for entry in raw_statuses:
        if not isinstance(entry, dict):
            continue
        ctx = str(entry.get("context") or "").strip()
        state = str(entry.get("status") or entry.get("state") or "").strip().lower()
        if not ctx or not state:
            continue
        if ctx not in latest:
            latest[ctx] = state
    return list(latest.items())


def _pr_has_bypass_label(
    cfg: GateConfig,
    *,
    run_cmd: CmdRunner,
) -> tuple[bool, str]:
    if not cfg.pr_number or not cfg.github_repo or not cfg.allow_red_master_labels:
        return False, ""
    res = run_cmd(
        [
            "gh",
            "pr",
            "view",
            cfg.pr_number,
            "--repo",
            cfg.github_repo,
            "--json",
            "labels",
        ],
        cwd=cfg.repo_root,
        timeout=20.0,
    )
    if res.returncode != 0:
        return False, ""
    try:
        data = json.loads(res.stdout or "{}")
    except json.JSONDecodeError:
        return False, ""
    allowed = {lbl.strip().lower() for lbl in cfg.allow_red_master_labels if lbl.strip()}
    for item in data.get("labels") or []:
        name = str(item.get("name") or "").strip().lower() if isinstance(item, dict) else ""
        if name in allowed:
            return True, name
    return False, ""


def check_master_health(
    cfg: GateConfig,
    *,
    run_cmd: CmdRunner,
) -> tuple[bool, str]:
    """Return `(healthy_or_allowed, detail)` for Forgejo master red circuit-breaker."""
    if not cfg.check_master_health:
        return True, "master health check disabled"

    rc, branch_data, err = _fj_api_json(
        f"repos/{cfg.forgejo_repo}/branches/{cfg.base_branch}",
        host=cfg.forgejo_host,
        run_cmd=run_cmd,
        cwd=cfg.repo_root,
    )
    if rc != 0 or not isinstance(branch_data, dict):
        return True, f"skipping circuit-breaker: unable to query Forgejo branch {cfg.base_branch} ({err})"

    commit_obj = branch_data.get("commit")
    master_sha = str(commit_obj.get("id") or "").strip().lower() if isinstance(commit_obj, dict) else ""
    if not _SHA40_RE.match(master_sha):
        return True, "skipping circuit-breaker: Forgejo branch HEAD SHA unavailable"

    rc, status_data, err = _fj_api_json(
        f"repos/{cfg.forgejo_repo}/commits/{master_sha}/status",
        host=cfg.forgejo_host,
        run_cmd=run_cmd,
        cwd=cfg.repo_root,
    )
    if rc != 0 or not isinstance(status_data, dict):
        return True, f"skipping circuit-breaker: unable to query master status for {master_sha[:12]} ({err})"

    overall = str(status_data.get("state") or "").strip().lower()
    ctx_states = _extract_latest_status_states(status_data)
    failed_contexts = [ctx for ctx, st in ctx_states if st in _FAILURE_STATUS_STATES]
    is_red = overall in _FAILURE_STATUS_STATES or bool(failed_contexts)
    if not is_red:
        return True, f"master {master_sha[:12]} status={overall or 'unknown'}"

    if cfg.allow_red_master:
        return True, f"master {master_sha[:12]} is red but allowed by --allow-red-master"

    bypassed, matched_label = _pr_has_bypass_label(cfg, run_cmd=run_cmd)
    if bypassed:
        return (
            True,
            f"master {master_sha[:12]} is red but PR #{cfg.pr_number} carries bypass label '{matched_label}'",
        )

    detail_ctx = f" (failed: {', '.join(failed_contexts)})" if failed_contexts else ""
    return (
        False,
        f"Master CI is red on {cfg.base_branch} ({master_sha[:12]}, state={overall or 'failure'}){detail_ctx}; "
        f"pausing auto-merge for non-fix PR #{cfg.pr_number}. "
        f"Add label {'/'.join(cfg.allow_red_master_labels)} for CI-fix PRs.",
    )


def fetch_pr_and_compute_diff(
    cfg: GateConfig,
    *,
    run_cmd: CmdRunner,
) -> tuple[str, str, list[str]]:
    """Fetch base branch & PR head commit from origin (working-tree read-only).

    Returns `(base_sha, tree_sha, changed_files)`.
    """
    fetch_base = run_cmd(
        ["git", "fetch", "--no-tags", cfg.origin_remote, cfg.base_branch],
        cwd=cfg.repo_root,
        timeout=120.0,
    )
    if fetch_base.returncode != 0:
        raise RuntimeError(
            f"git fetch {cfg.origin_remote} {cfg.base_branch} failed: {(fetch_base.stderr or fetch_base.stdout).strip()}"
        )

    fetch_head = run_cmd(
        ["git", "fetch", "--no-tags", cfg.origin_remote, cfg.head_sha],
        cwd=cfg.repo_root,
        timeout=120.0,
    )
    if fetch_head.returncode != 0 and cfg.pr_number:
        fetch_head = run_cmd(
            ["git", "fetch", "--no-tags", cfg.origin_remote, f"pull/{cfg.pr_number}/head"],
            cwd=cfg.repo_root,
            timeout=120.0,
        )

    verify_head = run_cmd(
        ["git", "rev-parse", "--verify", "--quiet", f"{cfg.head_sha}^{{commit}}"],
        cwd=cfg.repo_root,
        timeout=15.0,
    )
    if verify_head.returncode != 0:
        detail = (fetch_head.stderr or fetch_head.stdout or "").strip()
        raise RuntimeError(f"PR head commit {cfg.head_sha} not reachable after fetch: {detail}")

    base_ref = f"refs/remotes/{cfg.origin_remote}/{cfg.base_branch}"
    mb = run_cmd(
        ["git", "merge-base", base_ref, cfg.head_sha],
        cwd=cfg.repo_root,
        timeout=30.0,
    )
    if mb.returncode != 0:
        raise RuntimeError(f"git merge-base {base_ref} {cfg.head_sha} failed: {mb.stderr.strip()}")
    base_sha = mb.stdout.strip().lower()
    if not _SHA40_RE.match(base_sha):
        raise RuntimeError(f"Unexpected merge-base SHA: {base_sha!r}")

    tree_res = run_cmd(
        ["git", "rev-parse", "--verify", "--quiet", f"{cfg.head_sha}^{{tree}}"],
        cwd=cfg.repo_root,
        timeout=15.0,
    )
    if tree_res.returncode != 0:
        raise RuntimeError(f"git rev-parse {cfg.head_sha}^{{tree}} failed: {tree_res.stderr.strip()}")
    tree_sha = tree_res.stdout.strip().lower()
    if not _SHA40_RE.match(tree_sha):
        raise RuntimeError(f"Unexpected tree SHA: {tree_sha!r}")

    diff = run_cmd(
        [
            "git",
            "-c",
            "core.quotePath=false",
            "diff",
            "--no-renames",
            "--name-only",
            f"{base_sha}..{cfg.head_sha}",
        ],
        cwd=cfg.repo_root,
        timeout=30.0,
    )
    if diff.returncode != 0:
        raise RuntimeError(f"git diff {base_sha}..{cfg.head_sha} failed: {diff.stderr.strip()}")
    changed_files = [line.strip() for line in diff.stdout.splitlines() if line.strip()]
    return base_sha, tree_sha, changed_files


def _parse_merge_tree_conflict_output(stdout: str, stderr: str) -> tuple[tuple[str, ...], str]:
    """Parse `git merge-tree --write-tree --name-only` conflict output."""
    lines = stdout.splitlines()
    start_idx = 0
    if lines and _SHA40_RE.match(lines[0].strip().lower()):
        start_idx = 1

    conflicted_files: list[str] = []
    msg_start = len(lines)
    for idx in range(start_idx, len(lines)):
        if not lines[idx].strip():
            msg_start = idx + 1
            break
        conflicted_files.append(lines[idx].strip())

    msg_lines = [line for line in lines[msg_start:] if line.strip()]
    if stderr.strip():
        msg_lines.append(stderr.strip())
    detail = "\n".join(msg_lines).strip()
    if len(detail) > 2000:
        detail = detail[:2000] + "... (truncated)"
    return tuple(conflicted_files), detail


def _ensure_commit_available(
    cfg: GateConfig,
    sha: str,
    *,
    pr_number: str = "",
    fallback_branch: str = "",
    run_cmd: CmdRunner,
) -> None:
    """Ensure `sha` exists as a commit in `cfg.repo_root`'s object store without touching the worktree."""
    verify = run_cmd(
        ["git", "rev-parse", "--verify", "--quiet", f"{sha}^{{commit}}"],
        cwd=cfg.repo_root,
        timeout=15.0,
    )
    if verify.returncode == 0:
        return

    last_res = run_cmd(
        ["git", "fetch", "--no-tags", cfg.origin_remote, sha],
        cwd=cfg.repo_root,
        timeout=120.0,
    )
    if last_res.returncode != 0 and fallback_branch:
        last_res = run_cmd(
            ["git", "fetch", "--no-tags", cfg.origin_remote, fallback_branch],
            cwd=cfg.repo_root,
            timeout=120.0,
        )
    if last_res.returncode != 0 and pr_number:
        last_res = run_cmd(
            ["git", "fetch", "--no-tags", cfg.origin_remote, f"pull/{pr_number}/head"],
            cwd=cfg.repo_root,
            timeout=120.0,
        )

    verify_after = run_cmd(
        ["git", "rev-parse", "--verify", "--quiet", f"{sha}^{{commit}}"],
        cwd=cfg.repo_root,
        timeout=15.0,
    )
    if verify_after.returncode != 0:
        detail = (last_res.stderr or last_res.stdout or "").strip()
        raise RuntimeError(f"commit {sha} not reachable after fetch: {detail}")


def build_synthetic_merge_chain(
    cfg: GateConfig,
    *,
    batch_head_shas: Sequence[str],
    run_cmd: CmdRunner,
) -> SyntheticMergeResult:
    """Build synthetic commits `S_1..S_k` and cumulative trees `T_1..T_k` using read-only `git merge-tree`.

    Never touches the working tree or index. Raises `SyntheticMergeConflictError`
    when `git merge-tree --write-tree` reports a merge conflict (exit code 1).
    """
    ordered_heads = tuple(s.strip().lower() for s in batch_head_shas if s.strip())
    if not ordered_heads:
        raise RuntimeError("synthetic merge requires at least one head SHA")

    target_base_sha = cfg.target_base_sha.strip().lower()
    if target_base_sha:
        _ensure_commit_available(
            cfg,
            target_base_sha,
            fallback_branch=cfg.base_branch,
            run_cmd=run_cmd,
        )
    else:
        fetch_base = run_cmd(
            ["git", "fetch", "--no-tags", cfg.origin_remote, cfg.base_branch],
            cwd=cfg.repo_root,
            timeout=120.0,
        )
        if fetch_base.returncode != 0:
            raise RuntimeError(
                f"git fetch {cfg.origin_remote} {cfg.base_branch} failed: "
                f"{(fetch_base.stderr or fetch_base.stdout).strip()}"
            )
        base_ref = f"refs/remotes/{cfg.origin_remote}/{cfg.base_branch}"
        rev = run_cmd(
            ["git", "rev-parse", "--verify", "--quiet", f"{base_ref}^{{commit}}"],
            cwd=cfg.repo_root,
            timeout=15.0,
        )
        target_base_sha = rev.stdout.strip().lower()
        if rev.returncode != 0 or not _SHA40_RE.match(target_base_sha):
            raise RuntimeError(f"failed to resolve {base_ref} to a 40-char commit SHA: {rev.stderr.strip()}")

    single_pr_num = cfg.pr_number if len(ordered_heads) == 1 else ""
    for sha in ordered_heads:
        _ensure_commit_available(cfg, sha, pr_number=single_pr_num, run_cmd=run_cmd)

    entries: list[SyntheticMergeEntry] = []
    current_commit = target_base_sha
    total = len(ordered_heads)

    for idx, pr_sha in enumerate(ordered_heads):
        mt = run_cmd(
            [
                "git",
                "-c",
                "core.quotePath=false",
                "merge-tree",
                "--write-tree",
                "--name-only",
                current_commit,
                pr_sha,
            ],
            cwd=cfg.repo_root,
            timeout=60.0,
        )
        if mt.returncode == 1:
            conflicted_files, detail = _parse_merge_tree_conflict_output(mt.stdout or "", mt.stderr or "")
            if idx == 0:
                conflicted_with_base = True
            else:
                probe = run_cmd(
                    [
                        "git",
                        "-c",
                        "core.quotePath=false",
                        "merge-tree",
                        "--write-tree",
                        "--name-only",
                        target_base_sha,
                        pr_sha,
                    ],
                    cwd=cfg.repo_root,
                    timeout=60.0,
                )
                if probe.returncode == 1:
                    conflicted_with_base = True
                elif probe.returncode == 0:
                    conflicted_with_base = False
                else:
                    raise RuntimeError(
                        f"git merge-tree base probe failed for {pr_sha[:12]} against {target_base_sha[:12]} "
                        f"(rc={probe.returncode}): {(probe.stderr or probe.stdout).strip()}"
                    )
            raise SyntheticMergeConflictError(
                SyntheticMergeConflict(
                    pr_number=cfg.pr_number,
                    target_base_sha=target_base_sha,
                    conflicted_sha=pr_sha,
                    conflicted_index=idx,
                    conflicted_with_base=conflicted_with_base,
                    batch_head_shas=ordered_heads,
                    prior_merged_shas=ordered_heads[:idx],
                    conflicted_files=conflicted_files,
                    detail=detail,
                )
            )
        if mt.returncode != 0:
            raise RuntimeError(
                f"git merge-tree --write-tree failed for {pr_sha[:12]} onto {current_commit[:12]} "
                f"(rc={mt.returncode}): {(mt.stderr or mt.stdout).strip()}"
            )

        tree_lines = (mt.stdout or "").splitlines()
        tree_sha = tree_lines[0].strip().lower() if tree_lines else ""
        if not _SHA40_RE.match(tree_sha):
            raise RuntimeError(f"Unexpected tree SHA from git merge-tree: {tree_sha!r}")

        msg = (
            f"synthetic merge {idx + 1}/{total}: {pr_sha[:12]} onto {current_commit[:12]} "
            f"(target_base={target_base_sha[:12]})"
        )
        ct = run_cmd(
            [
                "git",
                "-c",
                "user.name=baton-synthetic",
                "-c",
                "user.email=baton@local",
                "commit-tree",
                tree_sha,
                "-p",
                current_commit,
                "-m",
                msg,
            ],
            cwd=cfg.repo_root,
            timeout=30.0,
            extra_env=_SYNTHETIC_COMMIT_ENV,
        )
        if ct.returncode != 0:
            raise RuntimeError(
                f"git commit-tree failed for {tree_sha[:12]} (parent {current_commit[:12]}): "
                f"{(ct.stderr or ct.stdout).strip()}"
            )
        commit_sha = (ct.stdout or "").strip().lower()
        if not _SHA40_RE.match(commit_sha):
            raise RuntimeError(f"Unexpected commit SHA from git commit-tree: {commit_sha!r}")

        entries.append(SyntheticMergeEntry(head_sha=pr_sha, commit_sha=commit_sha, tree_sha=tree_sha))
        current_commit = commit_sha

    final_entry = entries[-1]
    diff = run_cmd(
        [
            "git",
            "-c",
            "core.quotePath=false",
            "diff",
            "--no-renames",
            "--name-only",
            f"{target_base_sha}..{final_entry.commit_sha}",
        ],
        cwd=cfg.repo_root,
        timeout=30.0,
    )
    if diff.returncode != 0:
        raise RuntimeError(
            f"git diff {target_base_sha}..{final_entry.commit_sha} failed: {diff.stderr.strip()}"
        )
    changed_files = [line.strip() for line in diff.stdout.splitlines() if line.strip()]
    return SyntheticMergeResult(
        target_base_sha=target_base_sha,
        entries=tuple(entries),
        final_commit_sha=final_entry.commit_sha,
        final_tree_sha=final_entry.tree_sha,
        changed_files=changed_files,
    )


def sync_pr_to_forgejo(
    cfg: GateConfig,
    *,
    base_sha: str,
    run_cmd: CmdRunner,
    head_sha: str | None = None,
) -> tuple[str, str]:
    """Push PR head (or synthetic commit) and base commit to temporary refs on Forgejo."""
    effective_head = (head_sha or cfg.head_sha).strip().lower()
    ref_tag = cfg.pr_number or effective_head[:12]
    pr_ref = f"refs/pre-merge/pr-{ref_tag}"
    base_ref = f"refs/pre-merge/base-{ref_tag}"
    push = run_cmd(
        [
            "git",
            "push",
            "--force",
            cfg.forgejo_remote,
            f"{effective_head}:{pr_ref}",
            f"{base_sha}:{base_ref}",
        ],
        cwd=cfg.repo_root,
        timeout=120.0,
    )
    if push.returncode != 0:
        raise RuntimeError(
            f"git push to {cfg.forgejo_remote} failed: {(push.stderr or push.stdout).strip()}"
        )
    return pr_ref, base_ref


def push_verified_tree_markers(
    cfg: GateConfig,
    *,
    commit_trees: Sequence[tuple[str, str]],
    suite: str = DEFAULT_SUITE,
    run_cmd: CmdRunner,
) -> list[str]:
    """Push cumulative `refs/ci-verified/<suite>/<tree_sha>` markers to Forgejo."""
    refspecs: list[str] = []
    marker_refs: list[str] = []
    seen_trees: set[str] = set()
    for commit_sha, tree_sha in commit_trees:
        norm_commit = commit_sha.strip().lower()
        norm_tree = tree_sha.strip().lower()
        if not _SHA40_RE.match(norm_commit) or not _SHA40_RE.match(norm_tree):
            continue
        if norm_tree in seen_trees:
            continue
        seen_trees.add(norm_tree)
        marker_ref = verified_tree_ref(suite, norm_tree)
        marker_refs.append(marker_ref)
        refspecs.append(f"{norm_commit}:{marker_ref}")

    if not refspecs:
        return []

    push = run_cmd(
        ["git", "push", "--force", cfg.forgejo_remote, *refspecs],
        cwd=cfg.repo_root,
        timeout=60.0,
    )
    if push.returncode != 0:
        print(
            f"warning: failed to push verified tree marker(s) {', '.join(marker_refs)} to {cfg.forgejo_remote}: "
            f"{(push.stderr or push.stdout).strip()}",
            file=sys.stderr,
        )
        return []
    return marker_refs


def push_verified_tree_marker(
    cfg: GateConfig,
    *,
    tree_sha: str,
    suite: str = DEFAULT_SUITE,
    run_cmd: CmdRunner,
) -> None:
    """Push `refs/ci-verified/<suite>/<tree_sha>` to Forgejo after pre-merge passes."""
    push_verified_tree_markers(
        cfg,
        commit_trees=[(cfg.head_sha, tree_sha)],
        suite=suite,
        run_cmd=run_cmd,
    )


def cleanup_temp_forgejo_refs(
    cfg: GateConfig,
    *,
    refs: tuple[str, ...],
    run_cmd: CmdRunner,
) -> None:
    if not refs:
        return
    delete_specs = [f":{ref}" for ref in refs]
    try:
        res = run_cmd(
            ["git", "push", cfg.forgejo_remote, *delete_specs],
            cwd=cfg.repo_root,
            timeout=60.0,
        )
        if res.returncode != 0:
            print(
                f"warning: failed to cleanup temp Forgejo refs on {cfg.forgejo_remote}: "
                f"{(res.stderr or res.stdout).strip()}",
                file=sys.stderr,
            )
    except Exception as exc:
        print(
            f"warning: failed to cleanup temp Forgejo refs on {cfg.forgejo_remote}: {exc}",
            file=sys.stderr,
        )


def _list_recent_runs(
    cfg: GateConfig,
    *,
    run_cmd: CmdRunner,
    limit: int = 50,
) -> list[dict[str, Any]]:
    rc, payload, err = _fj_api_json(
        f"repos/{cfg.forgejo_repo}/actions/runs?limit={limit}",
        host=cfg.forgejo_host,
        run_cmd=run_cmd,
        cwd=cfg.repo_root,
    )
    if rc != 0 or not isinstance(payload, dict):
        raise RuntimeError(f"Failed to list Forgejo runs: {err}")
    runs = payload.get("workflow_runs")
    return [r for r in runs if isinstance(r, dict)] if isinstance(runs, list) else []


def find_matching_run(
    runs: list[dict[str, Any]],
    *,
    head_sha: str,
    suite: str = DEFAULT_SUITE,
    min_id: int = 0,
) -> ForgejoRun | None:
    """Locate the newest `workflow_dispatch` `quality.yml` run for `head_sha` with `scope=all`."""
    expected_wf = f"{suite}.yml"
    matches: list[dict[str, Any]] = []
    for run in runs:
        run_id = int(run.get("id") or 0)
        if run_id <= min_id:
            continue
        if str(run.get("workflow_id") or "").strip() != expected_wf:
            continue
        event_name = str(run.get("trigger_event") or run.get("event") or "").strip()
        if event_name != "workflow_dispatch":
            continue
        title = str(run.get("title") or "")
        if head_sha not in title:
            continue
        if "· all" not in title and "scope=all" not in title:
            continue
        matches.append(run)

    if not matches:
        return None
    matches.sort(key=lambda r: int(r.get("id") or 0), reverse=True)
    top = matches[0]
    return ForgejoRun(
        suite=suite,
        api_id=int(top.get("id") or 0),
        index_in_repo=int(top.get("index_in_repo") or 0),
        status=str(top.get("status") or "").strip().lower(),
        html_url=str(top.get("html_url") or ""),
        title=str(top.get("title") or ""),
        updated_at=str(top.get("updated") or top.get("updated_at") or "").strip(),
    )


def _dispatch_workflow(
    cfg: GateConfig,
    *,
    base_sha: str,
    max_seen_id: int,
    run_cmd: CmdRunner,
    sleep_fn: Callable[[float], None],
    monotonic_fn: Callable[[], float],
    suite: str = DEFAULT_SUITE,
    head_sha: str | None = None,
) -> ForgejoRun:
    effective_head = (head_sha or cfg.head_sha).strip().lower()
    cmd = [
        "fj",
        "workflow",
        "run",
        f"{suite}.yml",
        "--host",
        cfg.forgejo_host,
        "-R",
        cfg.forgejo_repo,
        "--ref",
        cfg.base_branch,
        "-f",
        f"source_ref={effective_head}",
        "-f",
        f"comparison_base={base_sha}",
        "-f",
        "classification_mode=scoped",
        "-f",
        "scope=all",
    ]
    if cfg.runner:
        cmd.extend(["-f", f"runner={cfg.runner}"])
    res = run_cmd(cmd, cwd=cfg.repo_root, timeout=60.0)
    combined_out = f"{res.stdout}\n{res.stderr}".lower()
    if res.returncode != 0 and "could not find the triggered run" not in combined_out:
        raise RuntimeError(
            f"Failed to dispatch Forgejo workflow {suite}.yml: {(res.stderr or res.stdout).strip()}"
        )

    deadline = monotonic_fn() + cfg.dispatch_locate_timeout_sec
    while True:
        runs = _list_recent_runs(cfg, run_cmd=run_cmd, limit=30)
        found = find_matching_run(runs, head_sha=effective_head, suite=suite, min_id=max_seen_id)
        if found is not None:
            return found
        if monotonic_fn() >= deadline:
            raise RuntimeError(
                f"Dispatched {suite}.yml for {effective_head[:12]} but could not locate run within "
                f"{cfg.dispatch_locate_timeout_sec:g}s"
            )
        sleep_fn(min(3.0, max(0.1, cfg.poll_interval_sec)))


def _get_run_status(
    cfg: GateConfig,
    run: ForgejoRun,
    *,
    run_cmd: CmdRunner,
) -> ForgejoRun:
    rc, data, err = _fj_api_json(
        f"repos/{cfg.forgejo_repo}/actions/runs/{run.api_id}",
        host=cfg.forgejo_host,
        run_cmd=run_cmd,
        cwd=cfg.repo_root,
    )
    if rc != 0 or not isinstance(data, dict):
        raise RuntimeError(f"Failed to query Forgejo run {run.api_id} ({run.suite}): {err}")
    return ForgejoRun(
        suite=run.suite,
        api_id=run.api_id,
        index_in_repo=int(data.get("index_in_repo") or run.index_in_repo),
        status=str(data.get("status") or "").strip().lower(),
        html_url=str(data.get("html_url") or run.html_url),
        title=str(data.get("title") or run.title),
        updated_at=str(data.get("updated") or data.get("updated_at") or run.updated_at).strip(),
        reused=run.reused,
    )


def _fetch_run_log_fingerprint(
    cfg: GateConfig,
    run: ForgejoRun,
    *,
    run_cmd: CmdRunner,
) -> str | None:
    """Return SHA-256 fingerprint of `fj run logs`, `""` when empty, or `None` on probe error."""
    if run.index_in_repo <= 0:
        return None
    try:
        res = run_cmd(
            [
                "fj",
                "run",
                "logs",
                str(run.index_in_repo),
                "--no-pager",
                "--color",
                "never",
                "--host",
                cfg.forgejo_host,
                "-R",
                cfg.forgejo_repo,
            ],
            cwd=cfg.repo_root,
            timeout=30.0,
        )
    except Exception:
        return None
    if res.returncode != 0:
        return None
    payload = (res.stdout or "") + "\n" + (res.stderr or "")
    if not payload.strip():
        return ""
    return hashlib.sha256(payload.encode("utf-8", errors="replace")).hexdigest()


def _cancel_run_best_effort(
    cfg: GateConfig,
    run: ForgejoRun | None,
    *,
    run_cmd: CmdRunner,
) -> None:
    if run is None or run.status not in _ACTIVE_RUN_STATUSES or run.index_in_repo <= 0:
        return
    try:
        run_cmd(
            [
                "fj",
                "run",
                "cancel",
                str(run.index_in_repo),
                "--host",
                cfg.forgejo_host,
                "-R",
                cfg.forgejo_repo,
            ],
            cwd=cfg.repo_root,
            timeout=20.0,
        )
    except Exception:
        pass


def report_github_commit_status(
    cfg: GateConfig,
    run: ForgejoRun,
    *,
    run_cmd: CmdRunner,
    state_override: tuple[str, str] | None = None,
) -> None:
    """Optional: post Forgejo pre-merge result as GitHub Commit Status."""
    if not cfg.report_github_status or not cfg.github_repo or not _SHA40_RE.match(cfg.head_sha):
        return
    if state_override is not None:
        state, desc = state_override
    else:
        state = "success" if run.status in _SUCCESS_RUN_STATUSES else "failure"
        desc = f"Forgejo pre_merge {run.suite}: {run.status}"
    cmd = [
        "gh",
        "api",
        f"repos/{cfg.github_repo}/statuses/{cfg.head_sha}",
        "-f",
        f"state={state}",
        "-f",
        f"context=forgejo/{run.suite}",
        "-f",
        f"description={desc}",
    ]
    if run.html_url:
        cmd.extend(["-f", f"target_url={run.html_url}"])
    res = run_cmd(cmd, cwd=cfg.repo_root, timeout=20.0)
    if res.returncode != 0:
        print(
            f"warning: failed to report GitHub commit status forgejo/{run.suite}: "
            f"{(res.stderr or res.stdout).strip()}",
            file=sys.stderr,
        )


def run_exact_sha_doc_checks(
    cfg: GateConfig,
    *,
    base_sha: str,
    changed_files: list[str],
    run_cmd: CmdRunner = _default_run_cmd,
) -> dict[str, object]:
    """Run lightweight doc/whitespace checks against the exact `cfg.head_sha`.

    Reuses `cfg.worktree_path` only when its HEAD matches `cfg.head_sha` and its
    working tree is completely clean; otherwise checks out a temporary detached
    worktree and removes it on exit.
    """
    run_dir: Path | None = None
    tmp_worktree: Path | None = None

    candidate = cfg.worktree_path
    if candidate is not None and candidate.is_dir():
        head_res = run_cmd(["git", "rev-parse", "--verify", "--quiet", "HEAD"], cwd=candidate, timeout=15.0)
        dirty_res = run_cmd(
            ["git", "status", "--porcelain", "--untracked-files=normal"],
            cwd=candidate,
            timeout=15.0,
        )
        base_ok = True
        if base_sha:
            base_res = run_cmd(
                ["git", "rev-parse", "--verify", "--quiet", f"{base_sha}^{{commit}}"],
                cwd=candidate,
                timeout=15.0,
            )
            base_ok = base_res.returncode == 0
        if (
            base_ok
            and head_res.returncode == 0
            and head_res.stdout.strip().lower() == cfg.head_sha
            and dirty_res.returncode == 0
            and not dirty_res.stdout.strip()
        ):
            run_dir = candidate

    try:
        if run_dir is None:
            tmp_worktree = Path(tempfile.mkdtemp(prefix="baton-pre-merge-"))
            add_res = run_cmd(
                ["git", "worktree", "add", "--detach", str(tmp_worktree), cfg.head_sha],
                cwd=cfg.repo_root,
                timeout=60.0,
            )
            if add_res.returncode != 0:
                raise RuntimeError(
                    f"git worktree add --detach {cfg.head_sha} failed: {(add_res.stderr or add_res.stdout).strip()}"
                )
            run_dir = tmp_worktree

        return run_doc_checks(run_dir, base_sha=base_sha, files=changed_files)
    finally:
        if tmp_worktree is not None:
            try:
                run_cmd(
                    ["git", "worktree", "remove", "--force", str(tmp_worktree)],
                    cwd=cfg.repo_root,
                    timeout=30.0,
                )
            except Exception:
                pass
            shutil.rmtree(tmp_worktree, ignore_errors=True)


def execute_gate(
    cfg: GateConfig,
    *,
    run_cmd: CmdRunner = _default_run_cmd,
    sleep_fn: Callable[[float], None] = time.sleep,
    monotonic_fn: Callable[[], float] = time.monotonic,
    doc_check_fn: Callable[..., dict[str, object]] | None = None,
    install_signals: bool = True,
) -> int:
    """Run the complete pre-merge Forgejo CI gate. Returns process exit code."""
    is_synthetic = cfg.synthetic_merge or bool(cfg.batch_head_shas)
    batch_shas: tuple[str, ...] = ()

    if is_synthetic:
        if cfg.batch_head_shas:
            batch_shas = tuple(s.strip().lower() for s in cfg.batch_head_shas)
            for sha in batch_shas:
                if not _SHA40_RE.match(sha):
                    print(
                        f"error: invalid BATON_BATCH_HEAD_SHAS / --batch-head-shas entry: {sha!r}",
                        file=sys.stderr,
                    )
                    return 1
            if cfg.head_sha and not _SHA40_RE.match(cfg.head_sha):
                print(f"error: invalid BATON_HEAD_SHA / --head-sha: {cfg.head_sha!r}", file=sys.stderr)
                return 1
        else:
            if not _SHA40_RE.match(cfg.head_sha):
                print(f"error: invalid BATON_HEAD_SHA / --head-sha: {cfg.head_sha!r}", file=sys.stderr)
                return 1
            batch_shas = (cfg.head_sha,)
        if cfg.target_base_sha and not _SHA40_RE.match(cfg.target_base_sha):
            print(
                f"error: invalid BATON_TARGET_BASE_SHA / --target-base-sha: {cfg.target_base_sha!r}",
                file=sys.stderr,
            )
            return 1
    else:
        if not _SHA40_RE.match(cfg.head_sha):
            print(f"error: invalid BATON_HEAD_SHA / --head-sha: {cfg.head_sha!r}", file=sys.stderr)
            return 1
        if cfg.target_base_sha and not _SHA40_RE.match(cfg.target_base_sha):
            print(
                f"error: invalid BATON_TARGET_BASE_SHA / --target-base-sha: {cfg.target_base_sha!r}",
                file=sys.stderr,
            )
            return 1

    if cfg.pr_number and not _SAFE_PR_RE.match(cfg.pr_number):
        print(f"error: invalid BATON_PR_NUMBER / --pr-number: {cfg.pr_number!r}", file=sys.stderr)
        return 1
    if not cfg.base_branch or not _SAFE_BRANCH_RE.match(cfg.base_branch):
        print(f"error: invalid BATON_BASE_BRANCH / --base-branch: {cfg.base_branch!r}", file=sys.stderr)
        return 1

    # 1. Master red circuit-breaker
    healthy, health_detail = check_master_health(cfg, run_cmd=run_cmd)
    if not healthy:
        print(health_detail, file=sys.stderr)
        return 2

    # 2. Fetch PR / build synthetic merge chain & compute diff vs base
    synthetic_result: SyntheticMergeResult | None = None
    if is_synthetic:
        try:
            synthetic_result = build_synthetic_merge_chain(
                cfg,
                batch_head_shas=batch_shas,
                run_cmd=run_cmd,
            )
        except SyntheticMergeConflictError as exc:
            conflict = exc.conflict
            print(json.dumps(conflict.to_dict(), ensure_ascii=False))
            print(
                f"Pre-merge synthetic merge conflict for PR #{cfg.pr_number} "
                f"(sha={conflict.conflicted_sha[:12]}, index={conflict.conflicted_index}, "
                f"conflicted_with_base={conflict.conflicted_with_base}): "
                f"{conflict.detail or ', '.join(conflict.conflicted_files)}",
                file=sys.stderr,
            )
            return EXIT_CODE_CONFLICT
        base_sha = synthetic_result.target_base_sha
        effective_head_sha = synthetic_result.final_commit_sha
        tree_sha = synthetic_result.final_tree_sha
        changed_files = synthetic_result.changed_files
        verified_commits_and_trees: list[tuple[str, str]] = [
            (entry.commit_sha, entry.tree_sha) for entry in synthetic_result.entries
        ]
    else:
        base_sha, tree_sha, changed_files = fetch_pr_and_compute_diff(cfg, run_cmd=run_cmd)
        effective_head_sha = cfg.head_sha
        verified_commits_and_trees = [(cfg.head_sha, tree_sha)]

    # 3. Classify changes
    classification: ClassificationResult = classify_changes(
        changed_files,
        event_name="push",
        forced=False,
    )
    if classification.skip_all:
        checker = doc_check_fn or run_exact_sha_doc_checks
        doc_cfg = cfg if effective_head_sha == cfg.head_sha else replace(cfg, head_sha=effective_head_sha)
        doc_result = checker(
            doc_cfg,
            base_sha=base_sha,
            changed_files=changed_files,
            run_cmd=run_cmd,
        )
        if not doc_result.get("passed"):
            print(
                f"Pre-merge doc checks failed for PR #{cfg.pr_number} ({effective_head_sha[:12]}): "
                f"{json.dumps(doc_result, ensure_ascii=False)}",
                file=sys.stderr,
            )
            return 1
        summary: dict[str, Any] = {
            "status": "passed",
            "short_circuited": True,
            "pr_number": cfg.pr_number,
            "head_sha": cfg.head_sha or (batch_shas[-1] if batch_shas else ""),
            "base_sha": base_sha,
            "tree_sha": tree_sha,
            "domains": [],
            "reason": classification.reason,
            "doc_checks": doc_result,
        }
        if synthetic_result is not None:
            summary.update(
                {
                    "synthetic_merge": True,
                    "target_base_sha": synthetic_result.target_base_sha,
                    "synthetic_commit_sha": synthetic_result.final_commit_sha,
                    "batch_head_shas": list(batch_shas),
                    "synthetic_chain": [entry.to_dict() for entry in synthetic_result.entries],
                }
            )
        print(json.dumps(summary, ensure_ascii=False))
        return 0

    # 4. Sync PR head (or synthetic commit S_k) & base to Forgejo
    temp_refs = sync_pr_to_forgejo(cfg, base_sha=base_sha, run_cmd=run_cmd, head_sha=effective_head_sha)

    tracked: ForgejoRun | None = None
    prev_handlers: dict[int, Any] = {}
    interrupted = False

    def _on_signal(signum: int, _frame: Any) -> None:
        nonlocal interrupted
        if interrupted:
            return
        interrupted = True
        raise _GateInterrupted(signum)

    if install_signals:
        for sig in (signal.SIGTERM, signal.SIGINT):
            prev_handlers[sig] = signal.getsignal(sig)
            signal.signal(sig, _on_signal)

    try:
        # 5. Reuse existing or dispatch quality.yml
        recent_runs = _list_recent_runs(cfg, run_cmd=run_cmd, limit=50)
        max_seen_id = max((int(r.get("id") or 0) for r in recent_runs), default=0)

        existing = find_matching_run(recent_runs, head_sha=effective_head_sha, suite=DEFAULT_SUITE)
        if existing is not None and existing.status in (_SUCCESS_RUN_STATUSES | _ACTIVE_RUN_STATUSES):
            tracked = ForgejoRun(
                suite=existing.suite,
                api_id=existing.api_id,
                index_in_repo=existing.index_in_repo,
                status=existing.status,
                html_url=existing.html_url,
                title=existing.title,
                updated_at=existing.updated_at,
                reused=True,
            )
        else:
            tracked = _dispatch_workflow(
                cfg,
                base_sha=base_sha,
                max_seen_id=max_seen_id,
                run_cmd=run_cmd,
                sleep_fn=sleep_fn,
                monotonic_fn=monotonic_fn,
                suite=DEFAULT_SUITE,
                head_sha=effective_head_sha,
            )

        # 6. Poll until terminal state
        start_mono = monotonic_fn()
        deadline = start_mono + cfg.timeout_sec
        in_running = False
        last_progress_mono = start_mono
        last_updated_at = tracked.updated_at
        last_log_fingerprint: str | None = None

        while True:
            if tracked.status in _ACTIVE_RUN_STATUSES:
                tracked = _get_run_status(cfg, tracked, run_cmd=run_cmd)

            if tracked.status in _SUCCESS_RUN_STATUSES:
                break

            if tracked.status in _CANCELLED_RUN_STATUSES:
                url_part = f" {tracked.html_url}" if tracked.html_url else ""
                print(
                    f"Forgejo pre_merge CI externally cancelled for PR #{cfg.pr_number} ({effective_head_sha[:12]}):\n"
                    f"  - {tracked.suite}.yml #{tracked.index_in_repo} (id={tracked.api_id}): "
                    f"status={tracked.status}{url_part}",
                    file=sys.stderr,
                )
                return EX_TEMPFAIL

            if tracked.status not in _ACTIVE_RUN_STATUSES:
                report_github_commit_status(cfg, tracked, run_cmd=run_cmd)
                url_part = f" {tracked.html_url}" if tracked.html_url else ""
                print(
                    f"Forgejo pre_merge CI failed for PR #{cfg.pr_number} ({effective_head_sha[:12]}):\n"
                    f"  - {tracked.suite}.yml #{tracked.index_in_repo} (id={tracked.api_id}): "
                    f"status={tracked.status}{url_part}",
                    file=sys.stderr,
                )
                return 1

            now = monotonic_fn()
            if now >= deadline:
                _cancel_run_best_effort(cfg, tracked, run_cmd=run_cmd)
                report_github_commit_status(
                    cfg,
                    tracked,
                    run_cmd=run_cmd,
                    state_override=("error", f"Forgejo pre_merge {tracked.suite}: timed_out"),
                )
                url_part = f" {tracked.html_url}" if tracked.html_url else ""
                print(
                    f"Forgejo pre_merge CI timed out after {cfg.timeout_sec:g}s for PR #{cfg.pr_number} "
                    f"({effective_head_sha[:12]}):\n"
                    f"  - {tracked.suite}.yml #{tracked.index_in_repo} (id={tracked.api_id}): "
                    f"status={tracked.status}{url_part}",
                    file=sys.stderr,
                )
                return 124

            if tracked.status in _RUNNING_STALL_STATUSES:
                if not in_running:
                    in_running = True
                    last_progress_mono = now
                    last_updated_at = tracked.updated_at
                    last_log_fingerprint = None
                elif tracked.updated_at and tracked.updated_at != last_updated_at:
                    last_updated_at = tracked.updated_at
                    last_progress_mono = now
                elif cfg.stall_timeout_sec > 0 and (now - last_progress_mono) >= cfg.stall_timeout_sec:
                    fp = _fetch_run_log_fingerprint(cfg, tracked, run_cmd=run_cmd)
                    if fp is None:
                        print(
                            f"warning: fj run logs probe unavailable for {tracked.suite}.yml "
                            f"#{tracked.index_in_repo} (id={tracked.api_id}); deferring stall check",
                            file=sys.stderr,
                        )
                        last_progress_mono = now
                    elif fp and fp != last_log_fingerprint:
                        last_log_fingerprint = fp
                        last_progress_mono = now
                    else:
                        _cancel_run_best_effort(cfg, tracked, run_cmd=run_cmd)
                        report_github_commit_status(
                            cfg,
                            tracked,
                            run_cmd=run_cmd,
                            state_override=("error", f"Forgejo pre_merge {tracked.suite}: stalled"),
                        )
                        url_part = f" {tracked.html_url}" if tracked.html_url else ""
                        print(
                            f"Forgejo pre_merge CI stalled in running state for >= {cfg.stall_timeout_sec:g}s "
                            f"for PR #{cfg.pr_number} ({effective_head_sha[:12]}):\n"
                            f"  - {tracked.suite}.yml #{tracked.index_in_repo} (id={tracked.api_id}): "
                            f"status={tracked.status}{url_part}",
                            file=sys.stderr,
                        )
                        return EX_TEMPFAIL
            else:
                in_running = False

            sleep_fn(cfg.poll_interval_sec)

        # 7. Passed: publish verified tree marker(s) only when full verify ran AND
        # the workflow definition itself was unchanged (`pre_merge` dispatches
        # `--ref master`, so a modified `.forgejo/workflows/quality.yml` must
        # still execute once after landing on `master`).
        verified_refs: list[str] = []
        if classification.run_verify and ".forgejo/workflows/quality.yml" not in changed_files:
            verified_refs = push_verified_tree_markers(
                cfg,
                commit_trees=verified_commits_and_trees,
                suite=DEFAULT_SUITE,
                run_cmd=run_cmd,
            )
        report_github_commit_status(cfg, tracked, run_cmd=run_cmd)

        summary = {
            "status": "passed",
            "short_circuited": False,
            "pr_number": cfg.pr_number,
            "head_sha": cfg.head_sha or (batch_shas[-1] if batch_shas else ""),
            "base_sha": base_sha,
            "tree_sha": tree_sha,
            "domains": list(classification.domains),
            "reason": classification.reason,
            "workflow": {
                "suite": tracked.suite,
                "api_id": tracked.api_id,
                "index_in_repo": tracked.index_in_repo,
                "status": tracked.status,
                "reused": tracked.reused,
                "html_url": tracked.html_url,
            },
        }
        if synthetic_result is not None:
            summary.update(
                {
                    "synthetic_merge": True,
                    "target_base_sha": synthetic_result.target_base_sha,
                    "synthetic_commit_sha": synthetic_result.final_commit_sha,
                    "batch_head_shas": list(batch_shas),
                    "synthetic_chain": [entry.to_dict() for entry in synthetic_result.entries],
                    "verified_tree_refs": verified_refs,
                }
            )
        print(json.dumps(summary, ensure_ascii=False))
        return 0
    except _GateInterrupted as exc:
        _cancel_run_best_effort(cfg, tracked, run_cmd=run_cmd)
        print(
            f"Forgejo pre_merge CI interrupted by signal {exc.signum} for PR #{cfg.pr_number} "
            f"({effective_head_sha[:12]}); active runs cancelled and temp refs will be cleaned up.",
            file=sys.stderr,
        )
        return EX_TEMPFAIL
    except Exception:
        _cancel_run_best_effort(cfg, tracked, run_cmd=run_cmd)
        raise
    finally:
        for sig, handler in prev_handlers.items():
            signal.signal(sig, handler)
        cleanup_temp_forgejo_refs(cfg, refs=temp_refs, run_cmd=run_cmd)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="pre_merge_gate.py",
        description="Run ZenAgent Forgejo CI before Baton Merge Queue squash merge.",
    )
    parser.add_argument(
        "--pr-number",
        default=os.environ.get("BATON_PR_NUMBER", ""),
        help="GitHub PR number (default: $BATON_PR_NUMBER).",
    )
    parser.add_argument(
        "--head-sha",
        default=os.environ.get("BATON_HEAD_SHA", ""),
        help="PR head commit SHA (default: $BATON_HEAD_SHA).",
    )
    parser.add_argument(
        "--base-branch",
        default=os.environ.get("BATON_BASE_BRANCH") or DEFAULT_BASE_BRANCH,
        help="Target base branch (default: $BATON_BASE_BRANCH or master).",
    )
    parser.add_argument(
        "--github-repo",
        default=os.environ.get("BATON_GITHUB_REPO") or DEFAULT_GITHUB_REPO,
        help="GitHub owner/repo (default: $BATON_GITHUB_REPO).",
    )
    parser.add_argument(
        "--forgejo-host",
        default=os.environ.get("FORGEJO_HOST") or os.environ.get("FJ_HOST") or DEFAULT_FORGEJO_HOST,
        help="Forgejo host key configured in `fj auth`.",
    )
    parser.add_argument(
        "--forgejo-repo",
        default=os.environ.get("FORGEJO_REPO") or DEFAULT_FORGEJO_REPO,
        help="Forgejo owner/repo.",
    )
    parser.add_argument(
        "--forgejo-remote",
        default=os.environ.get("FORGEJO_REMOTE") or DEFAULT_FORGEJO_REMOTE,
        help="Git remote name for Forgejo.",
    )
    parser.add_argument(
        "--origin-remote",
        default=os.environ.get("ORIGIN_REMOTE") or DEFAULT_ORIGIN_REMOTE,
        help="Git remote name for GitHub origin.",
    )
    parser.add_argument(
        "--poll-interval",
        type=float,
        default=DEFAULT_POLL_INTERVAL_SEC,
        help="Seconds between Forgejo run status polls.",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=DEFAULT_TIMEOUT_SEC,
        help="Overall pre-merge gate timeout in seconds.",
    )
    parser.add_argument(
        "--stall-timeout",
        type=float,
        default=float(os.environ.get("PRE_MERGE_STALL_TIMEOUT_SEC") or DEFAULT_STALL_TIMEOUT_SEC),
        help="Seconds in running state without updated/log progress before cancelling (0 disables).",
    )
    parser.add_argument(
        "--runner",
        default=os.environ.get("PRE_MERGE_RUNNER") or DEFAULT_RUNNER,
        help="Forgejo runner label passed as workflow_dispatch input (default: k3s-cpp).",
    )
    parser.add_argument(
        "--skip-master-health-check",
        action="store_true",
        help="Disable Forgejo master red circuit-breaker.",
    )
    parser.add_argument(
        "--allow-red-master",
        action="store_true",
        default=_parse_bool_env(os.environ.get("PRE_MERGE_ALLOW_RED_MASTER")),
        help="Bypass red-master circuit-breaker (or set PRE_MERGE_ALLOW_RED_MASTER=1).",
    )
    parser.add_argument(
        "--report-github-status",
        action="store_true",
        default=_parse_bool_env(os.environ.get("PRE_MERGE_REPORT_GITHUB_STATUS")),
        help="Optional: report Forgejo pre-merge status as GitHub Commit Status.",
    )
    parser.add_argument(
        "--worktree-path",
        default=os.environ.get("BATON_WORKTREE_PATH") or os.environ.get("BATON_WORKTREE") or "",
        help="Optional candidate worktree path (reused only when clean and at exact HEAD_SHA).",
    )
    parser.add_argument(
        "--synthetic-merge",
        action="store_true",
        default=_parse_bool_env(os.environ.get("BATON_SYNTHETIC_MERGE")),
        help="Enable read-only git merge-tree synthetic merge preview (default: $BATON_SYNTHETIC_MERGE).",
    )
    parser.add_argument(
        "--target-base-sha",
        default=os.environ.get("BATON_TARGET_BASE_SHA", ""),
        help="Target base branch commit SHA for synthetic merge (default: $BATON_TARGET_BASE_SHA).",
    )
    parser.add_argument(
        "--batch-head-shas",
        default=os.environ.get("BATON_BATCH_HEAD_SHAS", ""),
        help="Comma- or whitespace-separated ordered PR head SHAs for batch synthetic merge "
        "(default: $BATON_BATCH_HEAD_SHAS).",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    worktree_raw = str(args.worktree_path).strip()
    cfg = GateConfig(
        repo_root=_REPO_ROOT,
        pr_number=str(args.pr_number).strip(),
        head_sha=str(args.head_sha).strip().lower(),
        base_branch=str(args.base_branch).strip(),
        github_repo=str(args.github_repo).strip(),
        forgejo_host=str(args.forgejo_host).strip(),
        forgejo_repo=str(args.forgejo_repo).strip(),
        forgejo_remote=str(args.forgejo_remote).strip(),
        origin_remote=str(args.origin_remote).strip(),
        poll_interval_sec=max(0.5, float(args.poll_interval)),
        timeout_sec=max(10.0, float(args.timeout)),
        stall_timeout_sec=max(0.0, float(args.stall_timeout)),
        runner=str(args.runner).strip(),
        check_master_health=not bool(args.skip_master_health_check),
        allow_red_master=bool(args.allow_red_master),
        report_github_status=bool(args.report_github_status),
        worktree_path=Path(worktree_raw) if worktree_raw else None,
        synthetic_merge=bool(args.synthetic_merge),
        target_base_sha=str(args.target_base_sha).strip().lower(),
        batch_head_shas=_parse_batch_head_shas(args.batch_head_shas),
    )
    try:
        return execute_gate(cfg)
    except Exception as exc:
        print(f"error: pre_merge_gate failed: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
