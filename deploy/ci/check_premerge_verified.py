#!/usr/bin/env python3
"""Helper for Forgejo master push same-tree deduplication.

Checks whether `HEAD^{tree}` was already verified by `pre_merge_gate.py` via
`refs/ci-verified/ci/<tree_sha>`. Uses only the Python 3 standard library.
"""

from __future__ import annotations

import argparse
import base64
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import subprocess
import sys

_SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
_VALID_SUITES: frozenset[str] = frozenset({"quality", "ci"})
_DEFAULT_BRANCH_REFS: frozenset[str] = frozenset({"refs/heads/master", "refs/heads/main"})
_LS_REMOTE_TIMEOUT_SEC = 30


def verified_tree_ref(suite: str, tree_sha: str) -> str:
    """Return the canonical Forgejo ref name recording a pre-merge verified tree."""
    return f"refs/ci-verified/{suite}/{tree_sha}"


def _build_git_auth_env(env: dict[str, str] | None = None) -> dict[str, str]:
    base_env = dict(os.environ if env is None else env)
    base_env["GIT_TERMINAL_PROMPT"] = "0"
    token = (base_env.get("FORGEJO_FETCH_TOKEN") or "").strip()
    server_url = (base_env.get("FORGEJO_SERVER_URL") or "").strip().rstrip("/")
    if token and server_url:
        auth_b64 = base64.b64encode(f"oauth2:{token}".encode("utf-8")).decode("ascii")
        print(f"::add-mask::{auth_b64}", flush=True)
        base_env["GIT_CONFIG_COUNT"] = "1"
        base_env["GIT_CONFIG_KEY_0"] = f"http.{server_url}/.extraheader"
        base_env["GIT_CONFIG_VALUE_0"] = f"Authorization: Basic {auth_b64}"
    return base_env


def _git_rev_parse(source_root: Path, rev: str) -> str:
    res = subprocess.run(
        ["git", "-C", str(source_root), "rev-parse", "--verify", "--quiet", rev],
        capture_output=True,
        text=True,
        check=False,
        timeout=15,
    )
    if res.returncode != 0:
        return ""
    sha = res.stdout.strip().lower()
    return sha if _SHA40_RE.match(sha) else ""


def _git_ls_remote_ref(
    source_root: Path,
    ref_name: str,
    *,
    remote: str = "origin",
    env: dict[str, str] | None = None,
) -> str:
    """Query `remote` for exact `ref_name` and return its 40-char SHA, or '' if absent/failed."""
    cmd_env = _build_git_auth_env(env)
    try:
        res = subprocess.run(
            ["git", "-C", str(source_root), "ls-remote", "--", remote, ref_name],
            capture_output=True,
            text=True,
            check=False,
            env=cmd_env,
            timeout=_LS_REMOTE_TIMEOUT_SEC,
        )
    except (OSError, subprocess.SubprocessError):
        return ""
    if res.returncode != 0:
        return ""
    for line in res.stdout.splitlines():
        parts = line.strip().split("\t")
        if len(parts) == 2 and parts[1] == ref_name:
            sha = parts[0].strip().lower()
            if _SHA40_RE.match(sha):
                return sha
    return ""


def _write_github_output(output_path: Path, values: dict[str, str]) -> None:
    output_path.parent.mkdir(parents=True, exist_ok=True)
    with output_path.open("a", encoding="utf-8") as fh:
        for key, value in values.items():
            safe_val = " ".join(str(value).splitlines()).strip()
            fh.write(f"{key}={safe_val}\n")


def _write_log(log_path: Path, lines: list[str]) -> None:
    log_path.parent.mkdir(parents=True, exist_ok=True)
    log_path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def check_verified_tree(
    *,
    suite: str = "quality",
    source_root: Path,
    event_name: str,
    ref: str,
    remote: str = "origin",
    env: dict[str, str] | None = None,
) -> dict[str, object]:
    """Check whether `source_root`'s HEAD tree was already verified by pre_merge for `suite`."""
    if suite not in _VALID_SUITES:
        raise ValueError(f"Unsupported suite: {suite!r}")

    norm_event = (event_name or "").strip().lower()
    norm_ref = (ref or "").strip()
    if norm_event != "push" or norm_ref not in _DEFAULT_BRANCH_REFS:
        return {
            "premerge_verified": False,
            "suite": suite,
            "source_sha": "",
            "tree_sha": "",
            "verified_commit": "",
            "reason": f"skip check for event={norm_event or 'unknown'} ref={norm_ref or 'unknown'}",
        }

    source_sha = _git_rev_parse(source_root, "HEAD")
    tree_sha = _git_rev_parse(source_root, "HEAD^{tree}")
    if not source_sha or not tree_sha:
        return {
            "premerge_verified": False,
            "suite": suite,
            "source_sha": source_sha,
            "tree_sha": tree_sha,
            "verified_commit": "",
            "reason": "could not resolve HEAD or tree_sha; running normal CI",
        }

    marker_ref = verified_tree_ref(suite, tree_sha)
    verified_commit = _git_ls_remote_ref(source_root, marker_ref, remote=remote, env=env)
    if not verified_commit:
        return {
            "premerge_verified": False,
            "suite": suite,
            "source_sha": source_sha,
            "tree_sha": tree_sha,
            "verified_commit": "",
            "reason": f"no pre-merge verification marker found at {marker_ref}",
        }

    return {
        "premerge_verified": True,
        "suite": suite,
        "source_sha": source_sha,
        "tree_sha": tree_sha,
        "verified_commit": verified_commit,
        "marker_ref": marker_ref,
        "reason": f"tree {tree_sha[:12]} already verified in pre_merge ({verified_commit[:12]})",
    }


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="check_premerge_verified.py",
        description="Check whether HEAD^{tree} was already verified in pre_merge.",
    )
    parser.add_argument("--suite", choices=sorted(_VALID_SUITES), default="quality", help="CI suite name.")
    parser.add_argument("--source", type=Path, required=True, help="Path to source git checkout.")
    parser.add_argument("--event-name", default="push", help="Forgejo event name.")
    parser.add_argument("--ref", default="refs/heads/master", help="Forgejo git ref.")
    parser.add_argument("--remote", default="origin", help="Git remote name.")
    parser.add_argument("--github-output", default="", help="Path to GITHUB_OUTPUT file.")
    parser.add_argument("--skip-log", default="", help="Path to write skip audit log when short-circuiting.")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    source_root = args.source.resolve()
    now_utc = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    result = check_verified_tree(
        suite=args.suite,
        source_root=source_root,
        event_name=args.event_name,
        ref=args.ref,
        remote=args.remote,
    )
    verified = bool(result["premerge_verified"])
    if args.github_output:
        _write_github_output(
            Path(args.github_output),
            {
                "premerge_verified": "true" if verified else "false",
                "tree_sha": str(result.get("tree_sha") or ""),
                "verified_commit": str(result.get("verified_commit") or ""),
                "reason": str(result.get("reason") or ""),
            },
        )
    if verified and args.skip_log:
        _write_log(
            Path(args.skip_log),
            [
                f"[{now_utc}] {args.suite} master push short-circuit: already verified in pre_merge",
                f"source_sha={result.get('source_sha') or 'unknown'}",
                f"tree_sha={result.get('tree_sha') or 'unknown'}",
                f"verified_commit={result.get('verified_commit') or 'unknown'}",
                f"marker_ref={result.get('marker_ref') or 'unknown'}",
                f"reason={result.get('reason') or ''}",
            ],
        )
    print(json.dumps(result, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
