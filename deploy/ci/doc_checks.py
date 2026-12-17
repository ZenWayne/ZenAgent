#!/usr/bin/env python3
"""Lightweight documentation and formatting checks for short-circuited CI runs.

Per Baton Pipeline Standard (§1.1/§1.2), pure documentation/non-business changes
skip heavy C++/Bazel compilation and tests (< 30s) while still verifying:
  1. `git diff --check` (whitespace / conflict markers)
  2. Relative Markdown links in changed `.md` files resolve to existing repo paths

Uses only the Python 3 standard library.
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from urllib.parse import unquote

_SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
_ZERO_SHA = "0" * 40
_FENCE_RE = re.compile(r"^\s*(`{3,}|~{3,})")
_INLINE_CODE_RE = re.compile(r"`[^`]*`")
_SKIP_SCHEMES = ("http://", "https://", "mailto:", "tel:", "file://", "data:", "javascript:")


def _git_env() -> dict[str, str]:
    env = dict(os.environ)
    env["GIT_TERMINAL_PROMPT"] = "0"
    return env


def _verify_base_sha(source_root: Path, base_sha: str) -> tuple[bool, str]:
    """Validate that a non-empty base_sha is a reachable 40-char commit SHA."""
    base = base_sha.strip().lower()
    if not _SHA40_RE.match(base) or base == _ZERO_SHA:
        return False, f"invalid or zero base_sha: {base_sha!r}"
    verify = subprocess.run(
        ["git", "-C", str(source_root), "rev-parse", "--verify", "--quiet", f"{base}^{{commit}}"],
        capture_output=True,
        text=True,
        check=False,
        env=_git_env(),
        timeout=15,
    )
    if verify.returncode != 0:
        return False, f"unreachable base_sha: {base}"
    return True, base


def run_git_diff_check(source_root: Path, base_sha: str | None = None) -> tuple[bool, str]:
    """Run `git diff --check` against base_sha..HEAD (fail-closed if base_sha is non-empty and invalid)."""
    raw_base = (base_sha or "").strip()
    cmd = ["git", "-C", str(source_root), "diff", "--check"]
    if raw_base:
        ok, detail = _verify_base_sha(source_root, raw_base)
        if not ok:
            return False, f"doc_checks fail-closed: {detail}"
        cmd.append(f"{detail}..HEAD")

    res = subprocess.run(
        cmd,
        capture_output=True,
        text=True,
        check=False,
        env=_git_env(),
        timeout=30,
    )
    output = (res.stdout + "\n" + res.stderr).strip()
    return res.returncode == 0, output


def list_changed_markdown_files(source_root: Path, base_sha: str | None = None) -> tuple[list[str], str]:
    """Return `(md_files, error)` for existing changed `.md` paths in base_sha..HEAD."""
    raw_base = (base_sha or "").strip()
    if not raw_base:
        return [], ""
    ok, detail = _verify_base_sha(source_root, raw_base)
    if not ok:
        return [], f"doc_checks fail-closed: {detail}"
    diff = subprocess.run(
        [
            "git",
            "-c",
            "core.quotePath=false",
            "-C",
            str(source_root),
            "diff",
            "--no-renames",
            "--diff-filter=ACMR",
            "--name-only",
            f"{detail}..HEAD",
        ],
        capture_output=True,
        text=True,
        check=False,
        env=_git_env(),
        timeout=30,
    )
    if diff.returncode != 0:
        err = (diff.stderr or diff.stdout or "").strip()
        return [], f"doc_checks fail-closed: git diff --name-only failed ({err})"
    return [
        line.strip()
        for line in diff.stdout.splitlines()
        if line.strip().lower().endswith(".md")
    ], ""


def _iter_markdown_link_targets(line: str) -> list[str]:
    """Extract raw link destinations from `](...)` sequences with balanced parentheses / `<...>`."""
    targets: list[str] = []
    idx = 0
    n = len(line)
    while idx < n:
        pos = line.find("](", idx)
        if pos == -1:
            break
        start = pos + 2
        if start >= n:
            break
        if line[start] == "<":
            end_angle = line.find(">", start + 1)
            if end_angle != -1:
                close_paren = line.find(")", end_angle + 1)
                if close_paren != -1:
                    targets.append(line[start : end_angle + 1])
                    idx = close_paren + 1
                    continue
        depth = 1
        cur = start
        while cur < n and depth > 0:
            ch = line[cur]
            if ch == "\\" and cur + 1 < n:
                cur += 2
                continue
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
                if depth == 0:
                    break
            cur += 1
        if depth == 0:
            targets.append(line[start:cur])
            idx = cur + 1
        else:
            idx = start
    return targets


def _extract_link_target(raw_target: str) -> str:
    target = raw_target.strip()
    if not target:
        return ""
    if target.startswith("<") and ">" in target:
        target = target[1 : target.index(">")].strip()
    else:
        # Strip optional title: `path/to/file.md "title"`
        parts = target.split()
        target = parts[0] if parts else ""
    return target


def check_markdown_links(source_root: Path, md_rel_paths: list[str]) -> list[str]:
    """Check relative file links in the given Markdown files. Returns error messages."""
    errors: list[str] = []
    root_resolved = source_root.resolve()

    for rel in md_rel_paths:
        md_file = (root_resolved / rel).resolve()
        if not md_file.is_file():
            continue
        try:
            text = md_file.read_text(encoding="utf-8", errors="replace")
        except OSError as exc:
            errors.append(f"{rel}: failed to read ({exc})")
            continue

        in_fence = False
        fence_char = ""
        fence_len = 0
        for line_no, line in enumerate(text.splitlines(), start=1):
            fence_match = _FENCE_RE.match(line)
            if fence_match:
                marker = fence_match.group(1)
                if not in_fence:
                    in_fence = True
                    fence_char = marker[0]
                    fence_len = len(marker)
                elif marker[0] == fence_char and len(marker) >= fence_len:
                    in_fence = False
                continue
            if in_fence:
                continue

            scrubbed = _INLINE_CODE_RE.sub("", line)
            for raw_target in _iter_markdown_link_targets(scrubbed):
                target = _extract_link_target(raw_target)
                if not target or target.startswith("#"):
                    continue
                lower = target.lower()
                if any(lower.startswith(scheme) for scheme in _SKIP_SCHEMES):
                    continue
                # Strip fragment and query string
                path_part = target.split("#", 1)[0].split("?", 1)[0].strip()
                if not path_part:
                    continue
                path_part = unquote(path_part)
                if path_part.startswith("/"):
                    candidate = (root_resolved / path_part.lstrip("/")).resolve()
                else:
                    candidate = (md_file.parent / path_part).resolve()

                try:
                    candidate.relative_to(root_resolved)
                except ValueError:
                    errors.append(f"{rel}:{line_no}: link escapes repo root: {target}")
                    continue

                if not candidate.exists():
                    errors.append(f"{rel}:{line_no}: broken relative link: {target}")

    return errors


def run_doc_checks(
    source_root: Path,
    *,
    base_sha: str = "",
    files: list[str] | None = None,
) -> dict[str, object]:
    """Run git diff --check and Markdown link validation."""
    diff_ok, diff_output = run_git_diff_check(source_root, base_sha=base_sha)
    list_error = ""
    if files is not None:
        md_files = [f for f in files if f.lower().endswith(".md")]
    else:
        md_files, list_error = list_changed_markdown_files(source_root, base_sha=base_sha)
    link_errors = check_markdown_links(source_root, md_files)
    if list_error:
        link_errors.append(list_error)
    passed = diff_ok and not link_errors
    return {
        "passed": passed,
        "diff_check_ok": diff_ok,
        "diff_check_output": diff_output,
        "checked_markdown_files": md_files,
        "link_errors": link_errors,
    }


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="doc_checks.py",
        description="Run git diff --check and relative Markdown link checks for short-circuited CI runs.",
    )
    parser.add_argument("--source", type=Path, required=True, help="Path to source git checkout.")
    parser.add_argument("--base-sha", default="", help="Comparison base commit SHA.")
    parser.add_argument(
        "--file",
        dest="files",
        action="append",
        default=None,
        help="Optional explicit repo-relative file(s) to check instead of git diff.",
    )
    parser.add_argument("--log-path", default="", help="Optional log file to append check summary.")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    result = run_doc_checks(
        args.source.resolve(),
        base_sha=args.base_sha,
        files=args.files,
    )

    now_utc = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    log_lines = [
        f"[{now_utc}] doc-checks: passed={result['passed']} "
        f"diff_check_ok={result['diff_check_ok']} "
        f"md_files={len(result['checked_markdown_files'])} "
        f"link_errors={len(result['link_errors'])}",
    ]
    if result["diff_check_output"]:
        log_lines.append(f"diff_check_output:\n{result['diff_check_output']}")
    for err in result["link_errors"]:
        log_lines.append(f"  - {err}")

    if args.log_path:
        log_file = Path(args.log_path)
        log_file.parent.mkdir(parents=True, exist_ok=True)
        with log_file.open("a", encoding="utf-8") as fh:
            fh.write("\n".join(log_lines) + "\n")

    print(json.dumps(result, ensure_ascii=False))
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
