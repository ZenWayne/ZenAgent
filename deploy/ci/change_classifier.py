#!/usr/bin/env python3
"""Classify changed files for ZenAgent Forgejo CI short-circuiting and domain selection.

Uses only the Python 3 standard library so it can run directly inside the CI
container or on the Baton host (via pre_merge_gate.py) with zero third-party
dependencies.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
from datetime import datetime, timezone
import json
from pathlib import Path
import re
import subprocess
import sys

ALL_DOMAINS: tuple[str, ...] = ("ci_contract", "cpp")
NON_BUSINESS_DOMAIN = "non_business"
ZERO_SHA = "0" * 40
_SHA40_RE = re.compile(r"^[a-f0-9]{40}$")

# CI files whose modification changes the build/test inputs, runtime,
# classification, pre-merge verification, or evidence verification itself;
# these must trigger both `ci_contract` and `cpp`.
BUILD_INPUT_CI_FILES: frozenset[str] = frozenset(
    {
        ".forgejo/workflows/quality.yml",
        "deploy/ci/Containerfile",
        "deploy/ci/Containerfile.lite",
        "deploy/ci/bazel-ci-config.json",
        "deploy/ci/bazel_remote_cache.py",
        "deploy/ci/bazel_target_selector.py",
        "deploy/ci/cache_governance.py",
        "deploy/ci/change_classifier.py",
        "deploy/ci/check_premerge_verified.py",
        "deploy/ci/checks.sh",
        "deploy/ci/container-guard.sh",
        "deploy/ci/contract-check.sh",
        "deploy/ci/doc_checks.py",
        "deploy/ci/k3s_ci_job.py",
        "deploy/ci/proxy-bazelrc.sh",
        "deploy/ci/reproduce.py",
        "deploy/ci/reproduce.sh",
        "deploy/ci/verify-results.py",
        "deploy/ci/write_identity.py",
    }
)

# Host-side CI orchestration scripts outside deploy/ci/ that affect ci_contract.
CI_CONTRACT_EXACT: frozenset[str] = frozenset(
    {
        "scripts/ops/pre-merge-gate.sh",
    }
)

# Directories containing C++, proto, JNI/Kotlin, Bazel, or test targets.
CPP_PREFIXES: tuple[str, ...] = (
    "agentflow/",
    "tests/",
    "proto/",
    "jni/",
    "kotlin/",
    "third_party/",
    "bazel/",
    ".bcr-override/",
    "cmake/",
    "examples/",
    "android-inference/",
    "LiteRT-LM/",
)

CPP_EXACT: frozenset[str] = frozenset(
    {
        "BUILD.bazel",
        "MODULE.bazel",
        "MODULE.bazel.lock",
        ".bazelrc",
        ".bazelversion",
        "CMakeLists.txt",
        "build_jni_arm64.sh",
    }
)

# Directories whose files are purely non-business documentation, design assets,
# or host-side agent/GitHub automation.
NON_BUSINESS_PREFIXES: tuple[str, ...] = (
    "docs/",
    "design/",
    ".github/",
    ".claude/",
    ".agents/",
    ".baton/",
    ".devcontainer/",
)

NON_BUSINESS_EXACT: frozenset[str] = frozenset(
    {
        "AGENTS.md",
        "CLAUDE.md",
        "README.md",
        "TODO.md",
        ".gitignore",
        ".gitmodules",
        "scripts/wf",
        "scripts/workflow",
    }
)

# Root-level extensions that are purely non-business (e.g. root *.md, *.png).
# Business rules are always checked before this whitelist.
NON_BUSINESS_ROOT_SUFFIXES: tuple[str, ...] = (".md", ".png")


@dataclass(frozen=True)
class ClassificationResult:
    skip_all: bool
    domains: tuple[str, ...]
    reason: str
    fallback: bool
    changed_files: tuple[str, ...]
    unknown_paths: tuple[str, ...]
    file_domains: dict[str, tuple[str, ...]]

    @property
    def run_verify(self) -> bool:
        return (not self.skip_all) and ("cpp" in self.domains)

    @property
    def domains_env_value(self) -> str:
        if self.skip_all:
            return "none"
        if self.fallback or self.domains == ALL_DOMAINS:
            return "all"
        return ",".join(self.domains)

    def to_dict(self) -> dict[str, object]:
        return {
            "skip_all": self.skip_all,
            "skip_quality": self.skip_all,
            "run_verify": self.run_verify,
            "domains": list(self.domains),
            "domains_env": self.domains_env_value,
            "reason": self.reason,
            "fallback": self.fallback,
            "changed_files": list(self.changed_files),
            "unknown_paths": list(self.unknown_paths),
            "file_domains": {k: list(v) for k, v in self.file_domains.items()},
        }


def _normalize_path(raw: str) -> str:
    norm = raw.strip().replace("\\", "/")
    while norm.startswith("./"):
        norm = norm[2:]
    return norm


def classify_path(raw_path: str) -> tuple[set[str], bool]:
    """Return (matched_domains, is_known) for a single repo-relative path."""
    norm = _normalize_path(raw_path)
    if not norm:
        return set(ALL_DOMAINS), False

    if norm in BUILD_INPUT_CI_FILES:
        return set(ALL_DOMAINS), True

    matched: set[str] = set()

    if norm in CI_CONTRACT_EXACT or norm.startswith("deploy/ci/") or norm.startswith(".forgejo/workflows/"):
        matched.add("ci_contract")

    if norm in CPP_EXACT or any(norm.startswith(prefix) for prefix in CPP_PREFIXES):
        matched.add("cpp")

    if matched:
        return matched, True

    if norm in NON_BUSINESS_EXACT or any(norm.startswith(prefix) for prefix in NON_BUSINESS_PREFIXES):
        return {NON_BUSINESS_DOMAIN}, True

    if "/" not in norm and any(norm.lower().endswith(ext) for ext in NON_BUSINESS_ROOT_SUFFIXES):
        return {NON_BUSINESS_DOMAIN}, True

    return set(ALL_DOMAINS), False


def detect_changed_files(source_root: Path, base_sha: str | None) -> list[str] | None:
    """Return changed repo-relative paths vs base_sha, or None if unavailable/unreachable."""
    base = (base_sha or "").strip().lower()
    if not _SHA40_RE.match(base) or base == ZERO_SHA:
        return None

    verify = subprocess.run(
        [
            "git",
            "-c",
            "core.quotePath=false",
            "-C",
            str(source_root),
            "rev-parse",
            "--verify",
            "--quiet",
            f"{base}^{{commit}}",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if verify.returncode != 0:
        return None

    diff = subprocess.run(
        [
            "git",
            "-c",
            "core.quotePath=false",
            "-C",
            str(source_root),
            "diff",
            "--no-renames",
            "--name-only",
            f"{base}..HEAD",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if diff.returncode != 0:
        return None
    return [line.strip() for line in diff.stdout.splitlines() if line.strip()]


def classify_changes(
    changed_files: list[str] | None,
    *,
    event_name: str = "push",
    forced: bool = False,
    allow_dispatch_classification: bool = False,
) -> ClassificationResult:
    """Classify a list of changed paths into CI gate decision and domains."""
    normalized_event = (event_name or "").strip().lower()
    dispatch_allowed = normalized_event == "workflow_dispatch" and allow_dispatch_classification
    if normalized_event not in ("push", "pull_request") and not dispatch_allowed:
        return ClassificationResult(
            skip_all=False,
            domains=ALL_DOMAINS,
            reason=f"event_name={normalized_event or 'unknown'} requires conservative full CI",
            fallback=True,
            changed_files=tuple(changed_files or ()),
            unknown_paths=(),
            file_domains={},
        )

    if forced:
        return ClassificationResult(
            skip_all=False,
            domains=ALL_DOMAINS,
            reason="force-push requires conservative full CI",
            fallback=True,
            changed_files=tuple(changed_files or ()),
            unknown_paths=(),
            file_domains={},
        )

    if changed_files is None:
        return ClassificationResult(
            skip_all=False,
            domains=ALL_DOMAINS,
            reason="comparison base missing, zero, or unreachable; fallback to full CI",
            fallback=True,
            changed_files=(),
            unknown_paths=(),
            file_domains={},
        )

    cleaned = tuple(_normalize_path(p) for p in changed_files if p.strip())
    if not cleaned:
        return ClassificationResult(
            skip_all=False,
            domains=ALL_DOMAINS,
            reason="empty changed file list requires conservative full CI",
            fallback=True,
            changed_files=(),
            unknown_paths=(),
            file_domains={},
        )

    business_domains: set[str] = set()
    unknown_paths: list[str] = []
    file_domains: dict[str, tuple[str, ...]] = {}

    for path in cleaned:
        domains, known = classify_path(path)
        if not known:
            unknown_paths.append(path)
            file_domains[path] = ALL_DOMAINS
            continue
        if domains == {NON_BUSINESS_DOMAIN}:
            file_domains[path] = (NON_BUSINESS_DOMAIN,)
            continue
        ordered = tuple(d for d in ALL_DOMAINS if d in domains)
        file_domains[path] = ordered
        business_domains.update(ordered)

    if unknown_paths:
        preview = ", ".join(unknown_paths[:5])
        if len(unknown_paths) > 5:
            preview += f" (+{len(unknown_paths) - 5} more)"
        return ClassificationResult(
            skip_all=False,
            domains=ALL_DOMAINS,
            reason=f"unknown path(s) require conservative full CI: {preview}",
            fallback=True,
            changed_files=cleaned,
            unknown_paths=tuple(unknown_paths),
            file_domains=file_domains,
        )

    if not business_domains:
        return ClassificationResult(
            skip_all=True,
            domains=(),
            reason=f"all {len(cleaned)} changed file(s) match non-business whitelist",
            fallback=False,
            changed_files=cleaned,
            unknown_paths=(),
            file_domains=file_domains,
        )

    selected = tuple(d for d in ALL_DOMAINS if d in business_domains)
    return ClassificationResult(
        skip_all=False,
        domains=selected,
        reason=f"selected CI domains: {','.join(selected)}",
        fallback=False,
        changed_files=cleaned,
        unknown_paths=(),
        file_domains=file_domains,
    )


def _parse_bool(raw: str | None) -> bool:
    return (raw or "").strip().lower() in ("1", "true", "yes", "on")


def _read_head_sha(source_root: Path) -> str:
    res = subprocess.run(
        ["git", "-C", str(source_root), "rev-parse", "HEAD"],
        capture_output=True,
        text=True,
        check=False,
    )
    return res.stdout.strip() if res.returncode == 0 else ""


def _write_github_output(output_path: Path, result: ClassificationResult) -> None:
    safe_reason = " ".join(result.reason.splitlines()).strip()
    lines = [
        f"skip_all={'true' if result.skip_all else 'false'}",
        f"skip_quality={'true' if result.skip_all else 'false'}",
        f"run_verify={'true' if result.run_verify else 'false'}",
        f"domains={result.domains_env_value}",
        f"reason={safe_reason}",
    ]
    output_path.parent.mkdir(parents=True, exist_ok=True)
    with output_path.open("a", encoding="utf-8") as fh:
        for line in lines:
            fh.write(line + "\n")


def _write_skip_log(
    log_path: Path,
    result: ClassificationResult,
    *,
    source_sha: str,
    base_sha: str,
) -> None:
    now_utc = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    lines = [
        f"[{now_utc}] ci short-circuit: skipped Bazel build/test",
        f"source_sha={source_sha or 'unknown'}",
        f"base_sha={base_sha or 'unknown'}",
        f"reason={result.reason}",
        f"changed_files_count={len(result.changed_files)}",
    ]
    for path in result.changed_files:
        lines.append(f"  - {path}")
    log_path.parent.mkdir(parents=True, exist_ok=True)
    log_path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="change_classifier.py",
        description="Classify changed files for ZenAgent Forgejo CI short-circuiting and domain selection.",
    )
    parser.add_argument("--source", type=Path, required=True, help="Path to source git checkout.")
    parser.add_argument("--base-sha", default="", help="Comparison base commit SHA.")
    parser.add_argument("--event-name", default="push", help="Forgejo event name (e.g. push, workflow_dispatch).")
    parser.add_argument("--forced", default="false", help="Whether push event was a force-push.")
    parser.add_argument(
        "--allow-dispatch-classification",
        default="false",
        help="Allow change classification on workflow_dispatch when comparison_base is provided.",
    )
    parser.add_argument("--github-output", default="", help="Path to GITHUB_OUTPUT file.")
    parser.add_argument("--skip-log", default="", help="Path to write skip audit log when short-circuiting.")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    source_root = args.source.resolve()
    forced = _parse_bool(args.forced)
    allow_dispatch = _parse_bool(args.allow_dispatch_classification)
    event_name = (args.event_name or "").strip()

    changed: list[str] | None = None
    if not forced and (
        event_name.lower() in ("push", "pull_request")
        or (event_name.lower() == "workflow_dispatch" and allow_dispatch)
    ):
        changed = detect_changed_files(source_root, args.base_sha)

    result = classify_changes(
        changed,
        event_name=event_name,
        forced=forced,
        allow_dispatch_classification=allow_dispatch,
    )

    if args.github_output:
        _write_github_output(Path(args.github_output), result)

    if result.skip_all and args.skip_log:
        _write_skip_log(
            Path(args.skip_log),
            result,
            source_sha=_read_head_sha(source_root),
            base_sha=args.base_sha.strip(),
        )

    print(json.dumps(result.to_dict(), ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
