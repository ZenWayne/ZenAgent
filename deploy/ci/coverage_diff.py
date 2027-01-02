#!/usr/bin/env python3
"""Track-1 PR / pre-merge Diff Coverage calculator for ZenAgent (pipeline-standard §4.1).

Parses `git diff -U0 <base>...HEAD` and aligns changed C++ lines against a
Bazel-generated LCOV report (`bazel-out/_coverage/_coverage_report.dat`).
Uses only the Python 3 standard library.
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
from typing import Any

_HUNK_RE = re.compile(r"^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@")
_PROC_SELF_CWD_PREFIX = "/proc/self/cwd/"
_EXECROOT_RE = re.compile(r"^(?:/(?:.*/)?|)execroot/[^/]+/")
_CPP_EXTS = frozenset({".cc", ".cpp", ".cxx", ".c", ".h", ".hpp"})
_EXCLUDED_SUFFIXES = ("_test.cc", "_test.cpp", ".pb.cc", ".pb.h")


def normalize_lcov_path(raw: str, repo_root: Path | None = None) -> str:
    norm = raw.strip().replace("\\", "/")
    if repo_root is not None:
        prefix = str(repo_root.resolve()).replace("\\", "/").rstrip("/") + "/"
        if norm.startswith(prefix):
            norm = norm[len(prefix) :]
    if norm.startswith(_PROC_SELF_CWD_PREFIX):
        norm = norm[len(_PROC_SELF_CWD_PREFIX) :]
    norm = _EXECROOT_RE.sub("", norm, count=1)
    while norm.startswith("./"):
        norm = norm[2:]
    return norm


def is_business_cpp_path(path: str) -> bool:
    norm = normalize_lcov_path(path)
    if not norm.startswith("agentflow/"):
        return False
    if any(norm.endswith(suf) for suf in _EXCLUDED_SUFFIXES):
        return False
    return Path(norm).suffix.lower() in _CPP_EXTS


def parse_lcov_text(text: str, repo_root: Path | None = None) -> dict[str, dict[int, int]]:
    """Parse LCOV text into {repo_relative_path: {line_no: max_hits}}."""
    coverage: dict[str, dict[int, int]] = {}
    current_file: str | None = None
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if line.startswith("SF:"):
            current_file = normalize_lcov_path(line[3:], repo_root=repo_root)
            coverage.setdefault(current_file, {})
        elif line == "end_of_record":
            current_file = None
        elif line.startswith("DA:") and current_file is not None:
            parts = line[3:].split(",")
            if len(parts) < 2:
                continue
            try:
                lineno = int(parts[0])
                hits = int(parts[1])
            except ValueError:
                continue
            prev = coverage[current_file].get(lineno, -1)
            coverage[current_file][lineno] = max(prev, hits)
    return coverage


def parse_lcov(path: Path, repo_root: Path | None = None) -> dict[str, dict[int, int]]:
    return parse_lcov_text(path.read_text(encoding="utf-8", errors="replace"), repo_root=repo_root)


def parse_lcov_functions_text(text: str, repo_root: Path | None = None) -> dict[str, dict[str, int]]:
    """Parse LCOV function coverage records into {repo_relative_path: {func_name: max_hits}}."""
    functions: dict[str, dict[str, int]] = {}
    current_file: str | None = None
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if line.startswith("SF:"):
            current_file = normalize_lcov_path(line[3:], repo_root=repo_root)
            functions.setdefault(current_file, {})
        elif line == "end_of_record":
            current_file = None
        elif line.startswith("FN:") and current_file is not None:
            # Support both LCOV 1.x (`FN:<start>,<name>`) and LCOV 2.x (`FN:<start>,<end>,<name>`).
            payload = line[3:]
            parts = payload.split(",", 2)
            if len(parts) < 2:
                continue
            try:
                int(parts[0])
            except ValueError:
                continue
            if len(parts) == 3 and parts[1].isdigit():
                func_name = parts[2]
            else:
                func_name = payload.split(",", 1)[1]
            if not func_name:
                continue
            functions[current_file].setdefault(func_name, 0)
        elif line.startswith("FNDA:") and current_file is not None:
            parts = line[5:].split(",", 1)
            if len(parts) < 2 or not parts[1]:
                continue
            try:
                hits = int(parts[0])
            except ValueError:
                continue
            func_name = parts[1]
            prev = functions[current_file].get(func_name, -1)
            functions[current_file][func_name] = max(prev, hits)
    return functions


def parse_lcov_functions(path: Path, repo_root: Path | None = None) -> dict[str, dict[str, int]]:
    return parse_lcov_functions_text(path.read_text(encoding="utf-8", errors="replace"), repo_root=repo_root)


def parse_diff_added_lines(diff_text: str) -> dict[str, set[int]]:
    """Parse `git diff -U0 --no-renames` output into {path: {added_or_modified_lines}}."""
    result: dict[str, set[int]] = {}
    current_file: str | None = None
    for line in diff_text.splitlines():
        if line.startswith("+++ b/"):
            current_file = normalize_lcov_path(line[6:])
            result.setdefault(current_file, set())
        elif line.startswith("+++ /dev/null"):
            current_file = None
        elif line.startswith("@@ ") and current_file is not None:
            m = _HUNK_RE.match(line)
            if not m:
                continue
            start = int(m.group(1))
            count = int(m.group(2)) if m.group(2) is not None else 1
            if count > 0:
                result[current_file].update(range(start, start + count))
    return result


def collect_git_diff_added_lines(repo_root: Path, base_ref: str, head_ref: str = "HEAD") -> dict[str, set[int]]:
    res = subprocess.run(
        [
            "git",
            "-C",
            str(repo_root),
            "diff",
            "-U0",
            "--no-renames",
            f"{base_ref}..{head_ref}",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode != 0:
        raise RuntimeError(f"git diff failed ({res.returncode}): {res.stderr.strip()}")
    return parse_diff_added_lines(res.stdout)


def compress_line_ranges(lines: list[int]) -> list[str]:
    if not lines:
        return []
    ordered = sorted(set(lines))
    ranges: list[str] = []
    start = prev = ordered[0]
    for cur in ordered[1:]:
        if cur == prev + 1:
            prev = cur
        else:
            ranges.append(f"{start}" if start == prev else f"{start}-{prev}")
            start = prev = cur
    ranges.append(f"{start}" if start == prev else f"{start}-{prev}")
    return ranges


def compute_diff_coverage(
    added_lines: dict[str, set[int]],
    lcov_data: dict[str, dict[int, int]],
    *,
    threshold: float = 70.0,
) -> dict[str, Any]:
    total_exec = 0
    total_covered = 0
    files: list[dict[str, Any]] = []

    for path in sorted(added_lines):
        if not is_business_cpp_path(path):
            continue
        file_lcov = lcov_data.get(path, {})
        if not file_lcov:
            continue
        changed_exec = sorted(ln for ln in added_lines[path] if ln in file_lcov)
        if not changed_exec:
            continue
        covered = [ln for ln in changed_exec if file_lcov[ln] > 0]
        uncovered = [ln for ln in changed_exec if file_lcov[ln] == 0]
        total_exec += len(changed_exec)
        total_covered += len(covered)
        pct = round((len(covered) * 100.0) / len(changed_exec), 2)
        files.append(
            {
                "path": path,
                "executable_lines": len(changed_exec),
                "covered_lines": len(covered),
                "coverage_pct": pct,
                "uncovered_ranges": compress_line_ranges(uncovered),
            }
        )

    overall_pct = 100.0 if total_exec == 0 else round((total_covered * 100.0) / total_exec, 2)
    passed = total_exec == 0 or overall_pct >= threshold
    return {
        "schema_version": 1,
        "executable_lines": total_exec,
        "covered_lines": total_covered,
        "coverage_pct": overall_pct,
        "threshold_pct": threshold,
        "passed": passed,
        "files": files,
    }


def render_markdown(summary: dict[str, Any], *, mode: str) -> str:
    status_badge = "PASS" if summary["passed"] else ("WARN" if mode == "warn" else "FAIL")
    lines = [
        "<!-- zen-coverage-report -->",
        f"### ZenAgent Diff Coverage (`{mode}` mode): **{summary['coverage_pct']:.2f}%** ({status_badge})",
        "",
        f"- Changed executable lines: `{summary['covered_lines']} / {summary['executable_lines']}`",
        f"- Threshold: `>= {summary['threshold_pct']:.1f}%`",
        "",
    ]
    if summary["files"]:
        lines.append("| File | Covered / Executable | Coverage | Uncovered Lines |")
        lines.append("| --- | ---: | ---: | --- |")
        for item in summary["files"]:
            uncov = ", ".join(item["uncovered_ranges"][:10]) or "-"
            lines.append(
                f"| `{item['path']}` | {item['covered_lines']}/{item['executable_lines']} | {item['coverage_pct']:.1f}% | {uncov} |"
            )
    else:
        lines.append("_No instrumented C++ business lines changed in this diff._")
    return "\n".join(lines) + "\n"


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Compute C++ diff coverage from Bazel LCOV report.")
    parser.add_argument("--repo-root", type=Path, required=True)
    parser.add_argument("--base-ref", required=True)
    parser.add_argument("--head-ref", default="HEAD")
    parser.add_argument("--lcov", type=Path, required=True)
    parser.add_argument("--mode", choices=("warn", "enforce", "off"), default="warn")
    parser.add_argument("--threshold", type=float, default=70.0)
    parser.add_argument("--summary-json", type=Path)
    parser.add_argument("--summary-md", type=Path)
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if args.mode == "off":
        print("diff-coverage: mode=off, skipping")
        return 0

    added = collect_git_diff_added_lines(args.repo_root, args.base_ref, args.head_ref)
    lcov_data = parse_lcov(args.lcov, repo_root=args.repo_root)
    summary = compute_diff_coverage(added, lcov_data, threshold=args.threshold)
    summary["mode"] = args.mode
    md = render_markdown(summary, mode=args.mode)

    if args.summary_json:
        args.summary_json.parent.mkdir(parents=True, exist_ok=True)
        args.summary_json.write_text(json.dumps(summary, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    if args.summary_md:
        args.summary_md.parent.mkdir(parents=True, exist_ok=True)
        args.summary_md.write_text(md, encoding="utf-8")

    print(json.dumps(summary, ensure_ascii=False))
    if not summary["passed"] and args.mode == "enforce":
        print(
            f"diff-coverage: FAILED ({summary['coverage_pct']:.2f}% < {args.threshold:.1f}%)",
            file=sys.stderr,
        )
        return 1
    if not summary["passed"]:
        print(
            f"diff-coverage: WARNING ({summary['coverage_pct']:.2f}% < {args.threshold:.1f}%, mode=warn)",
            file=sys.stderr,
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
