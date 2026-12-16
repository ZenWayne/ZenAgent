#!/usr/bin/env python3
"""Create, update, or auto-close GitHub Issues for master CI workflow results.

Uses only the Python 3 standard library.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from typing import Any
from urllib import error as urllib_error
from urllib import parse as urllib_parse
from urllib import request as urllib_request

ANSI_ESCAPE_RE = re.compile(r"\x1b\[[0-9;?]*[ -/]*[@-~]")
SECRET_ASSIGN_RE = re.compile(
    r"(?i)((['\"]?)\b[A-Za-z0-9_]*(?:token|secret|password|passwd|api[_-]?key|authorization)[A-Za-z0-9_]*\b\2\s*[:=]\s*)"
    r"(?!['\"]?(?:Bearer|Basic)\s+\[REDACTED\])(['\"]?)([^\s'\"\},;]+)\3"
)
BEARER_RE = re.compile(r"(?i)\b(Bearer|Basic)\s+[A-Za-z0-9._+/=-]{8,}")
DEFAULT_REPO = "ZenWayne/ZenAgent"
DEFAULT_API_BASE = "https://api.github.com"
DEFAULT_LABEL = "ci-failure"
DEFAULT_TAIL_LINES = 60
MAX_LOG_CHARS = 4000
HTTP_TIMEOUT_SECONDS = 15


@dataclass(frozen=True)
class CommitInfo:
    sha: str
    short_sha: str
    subject: str
    author: str


def workflow_marker(workflow: str) -> str:
    return f"<!-- ci-failure-workflow:{workflow} -->"


def sanitize_log_excerpt(raw: str, max_lines: int = DEFAULT_TAIL_LINES, max_chars: int = MAX_LOG_CHARS) -> str:
    cleaned = ANSI_ESCAPE_RE.sub("", raw)
    lines = cleaned.splitlines()
    if max_lines > 0 and len(lines) > max_lines:
        lines = lines[-max_lines:]
    text = "\n".join(lines).strip()
    if not text:
        return ""
    text = BEARER_RE.sub(r"\1 [REDACTED]", text)
    text = SECRET_ASSIGN_RE.sub(r"\1\3[REDACTED]\3", text)
    text = text.replace("```", "'''")
    if len(text) > max_chars:
        text = "...(truncated)\n" + text[-max_chars:]
    return text


def read_log_excerpt(log_path: Path | None, max_lines: int = DEFAULT_TAIL_LINES) -> str:
    if log_path is None or not log_path.is_file():
        return ""
    try:
        raw = log_path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""
    return sanitize_log_excerpt(raw, max_lines=max_lines)


def read_commit_info(source_dir: Path | None, sha: str) -> CommitInfo:
    short_sha = sha[:8]
    subject = ""
    author = ""
    if source_dir is not None and source_dir.is_dir():
        try:
            proc = subprocess.run(
                ["git", "-C", str(source_dir), "log", "-1", "--format=%s%x00%an", sha],
                check=True,
                capture_output=True,
                text=True,
                timeout=10,
            )
            parts = proc.stdout.strip().split("\x00", 1)
            if parts:
                subject = parts[0].strip()
            if len(parts) > 1:
                author = parts[1].strip()
        except (OSError, subprocess.SubprocessError):
            pass
    return CommitInfo(sha=sha, short_sha=short_sha, subject=subject, author=author)


def format_failure_details(
    workflow: str,
    repo: str,
    commit: CommitInfo,
    run_url: str,
    log_excerpt: str,
    include_marker: bool,
) -> str:
    lines: list[str] = []
    if include_marker:
        lines.append(workflow_marker(workflow))
        lines.append("")
    lines.append(f"Master CI workflow **`{workflow}`** failed.")
    lines.append("")
    commit_link = f"[`{commit.short_sha}`](https://github.com/{repo}/commit/{commit.sha})"
    lines.append(f"- **Commit**: {commit_link}" + (f" — {commit.subject}" if commit.subject else ""))
    if commit.author:
        lines.append(f"- **Author**: {commit.author}")
    if run_url:
        lines.append(f"- **Forgejo Run**: {run_url}")
    if log_excerpt:
        lines.extend(
            [
                "",
                "<details>",
                "<summary>Log tail</summary>",
                "",
                "```text",
                log_excerpt,
                "```",
                "",
                "</details>",
            ]
        )
    return "\n".join(lines) + "\n"


def format_recovery_comment(workflow: str, repo: str, commit: CommitInfo, run_url: str) -> str:
    commit_link = f"[`{commit.short_sha}`](https://github.com/{repo}/commit/{commit.sha})"
    lines = [
        f"Master CI workflow **`{workflow}`** recovered and passed.",
        "",
        f"- **Commit**: {commit_link}" + (f" — {commit.subject}" if commit.subject else ""),
    ]
    if run_url:
        lines.append(f"- **Forgejo Run**: {run_url}")
    return "\n".join(lines) + "\n"


class GitHubIssueClient:
    def __init__(self, repo: str, token: str, api_base: str = DEFAULT_API_BASE) -> None:
        self.repo = repo
        self.token = token
        self.api_base = api_base.rstrip("/")

    def _request(self, method: str, path: str, payload: dict[str, Any] | None = None) -> Any:
        url = f"{self.api_base}{path}"
        data = json.dumps(payload).encode("utf-8") if payload is not None else None
        headers = {
            "Accept": "application/vnd.github+json",
            "Authorization": f"Bearer {self.token}",
            "X-GitHub-Api-Version": "2022-11-28",
            "User-Agent": "zenagent-forgejo-ci-reporter",
        }
        if data is not None:
            headers["Content-Type"] = "application/json"
        req = urllib_request.Request(url, data=data, headers=headers, method=method)
        with urllib_request.urlopen(req, timeout=HTTP_TIMEOUT_SECONDS) as resp:
            raw = resp.read().decode("utf-8")
            return json.loads(raw) if raw else None

    def find_open_issue(self, workflow: str, label: str) -> dict[str, Any] | None:
        query = urllib_parse.urlencode({"state": "open", "labels": label, "per_page": 100})
        issues = self._request("GET", f"/repos/{self.repo}/issues?{query}")
        marker = workflow_marker(workflow)
        matches = [
            issue
            for issue in issues
            if isinstance(issue, dict)
            and "pull_request" not in issue
            and marker in (issue.get("body") or "")
        ]
        if not matches:
            return None
        matches.sort(key=lambda item: int(item.get("number", 0)))
        return matches[0]

    def create_issue(self, title: str, body: str, label: str) -> dict[str, Any]:
        return self._request(
            "POST",
            f"/repos/{self.repo}/issues",
            {"title": title, "body": body, "labels": [label]},
        )

    def add_comment(self, issue_number: int, body: str) -> dict[str, Any]:
        return self._request(
            "POST",
            f"/repos/{self.repo}/issues/{issue_number}/comments",
            {"body": body},
        )

    def close_issue(self, issue_number: int) -> dict[str, Any]:
        return self._request(
            "PATCH",
            f"/repos/{self.repo}/issues/{issue_number}",
            {"state": "closed", "state_reason": "completed"},
        )


def report_status(
    client: GitHubIssueClient,
    *,
    workflow: str,
    status: str,
    commit: CommitInfo,
    run_url: str,
    log_excerpt: str,
    label: str = DEFAULT_LABEL,
) -> str:
    normalized = status.strip().lower()
    if normalized not in {"failure", "success"}:
        return f"ignored:{normalized or 'empty'}"

    existing = client.find_open_issue(workflow, label)

    if normalized == "failure":
        if existing is not None:
            issue_number = int(existing["number"])
            body = format_failure_details(
                workflow=workflow,
                repo=client.repo,
                commit=commit,
                run_url=run_url,
                log_excerpt=log_excerpt,
                include_marker=False,
            )
            client.add_comment(issue_number, body)
            return f"commented:#{issue_number}"

        title = f"[CI] master {workflow} failed ({commit.short_sha})"
        body = format_failure_details(
            workflow=workflow,
            repo=client.repo,
            commit=commit,
            run_url=run_url,
            log_excerpt=log_excerpt,
            include_marker=True,
        )
        created = client.create_issue(title, body, label)
        return f"created:#{created['number']}"

    if existing is None:
        return "noop:no-open-issue"

    issue_number = int(existing["number"])
    comment = format_recovery_comment(workflow, client.repo, commit, run_url)
    client.add_comment(issue_number, comment)
    client.close_issue(issue_number)
    return f"closed:#{issue_number}"


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Report master CI status to GitHub Issues.")
    parser.add_argument("--workflow", required=True, help="Logical workflow name (e.g. ci)")
    parser.add_argument("--status", required=True, help="Job status (success, failure, cancelled)")
    parser.add_argument("--sha", required=True, help="Full Git commit SHA")
    parser.add_argument("--repo", default=os.environ.get("GITHUB_ISSUE_REPO", DEFAULT_REPO))
    parser.add_argument("--source-dir", type=Path, default=None)
    parser.add_argument("--log-path", type=Path, default=None)
    parser.add_argument("--run-url", default="")
    parser.add_argument("--label", default=DEFAULT_LABEL)
    parser.add_argument("--tail-lines", type=int, default=DEFAULT_TAIL_LINES)
    parser.add_argument("--api-base", default=os.environ.get("GITHUB_API_BASE", DEFAULT_API_BASE))
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    normalized = args.status.strip().lower()
    if normalized not in {"failure", "success"}:
        print(f"[report_ci_issue] status={args.status!r}; skipping.")
        return 0

    token = os.environ.get("GH_ISSUE_TOKEN", "").strip()
    if not token:
        print("[report_ci_issue] GH_ISSUE_TOKEN is not set; skipping.")
        return 0

    commit = read_commit_info(args.source_dir, args.sha)
    log_excerpt = read_log_excerpt(args.log_path, max_lines=args.tail_lines) if normalized == "failure" else ""
    client = GitHubIssueClient(repo=args.repo, token=token, api_base=args.api_base)

    try:
        outcome = report_status(
            client,
            workflow=args.workflow,
            status=normalized,
            commit=commit,
            run_url=args.run_url,
            log_excerpt=log_excerpt,
            label=args.label,
        )
    except (urllib_error.HTTPError, urllib_error.URLError, TimeoutError, OSError) as exc:
        print(f"[report_ci_issue] failed to report {args.workflow} ({normalized}): {exc}", file=sys.stderr)
        return 1

    print(f"[report_ci_issue] workflow={args.workflow} status={normalized} outcome={outcome}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
