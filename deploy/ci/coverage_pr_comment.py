#!/usr/bin/env python3
"""Idempotent single-comment PR Upsert for ZenAgent coverage reports (pipeline-standard §4.1).

Uses HTML marker `<!-- zen-coverage-report -->` to update an existing PR comment
in place instead of spamming new comments on every push. Pure Python stdlib.
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import sys
import urllib.error
import urllib.request

MARKER = "<!-- zen-coverage-report -->"
_SECRET_RE = re.compile(r"(?i)(token|secret|password|authorization)\s*[:=]\s*['\"]?[^\s'\"`]+")


def sanitize_markdown(body: str) -> str:
    cleaned = _SECRET_RE.sub(r"\1=[REDACTED]", body)
    if MARKER not in cleaned:
        cleaned = f"{MARKER}\n{cleaned}"
    return cleaned


def _api_request(
    url: str,
    *,
    token: str,
    method: str = "GET",
    payload: dict[str, object] | None = None,
) -> object:
    data = json.dumps(payload).encode("utf-8") if payload is not None else None
    headers = {
        "Accept": "application/vnd.github+json",
        "Authorization": f"Bearer {token}",
        "User-Agent": "zenagent-ci-coverage-bot",
    }
    if data is not None:
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=20) as resp:
        return json.loads(resp.read().decode("utf-8"))


def upsert_pr_comment(
    *,
    repo: str,
    pr_number: int,
    body: str,
    token: str,
    api_base: str = "https://api.github.com",
) -> str:
    safe_body = sanitize_markdown(body)
    list_url = f"{api_base.rstrip('/')}/repos/{repo}/issues/{pr_number}/comments?per_page=100"
    comments = _api_request(list_url, token=token, method="GET")
    existing_id: int | None = None
    if isinstance(comments, list):
        for item in comments:
            if isinstance(item, dict) and MARKER in str(item.get("body") or ""):
                existing_id = int(item["id"])
                break

    if existing_id is not None:
        patch_url = f"{api_base.rstrip('/')}/repos/{repo}/issues/comments/{existing_id}"
        _api_request(patch_url, token=token, method="PATCH", payload={"body": safe_body})
        return f"updated:{existing_id}"

    create_url = f"{api_base.rstrip('/')}/repos/{repo}/issues/{pr_number}/comments"
    created = _api_request(create_url, token=token, method="POST", payload={"body": safe_body})
    cid = created.get("id") if isinstance(created, dict) else "unknown"
    return f"created:{cid}"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Upsert ZenAgent coverage comment on a GitHub PR.")
    parser.add_argument("--repo", default=os.environ.get("GITHUB_REPO", "ZenWayne/ZenAgent"))
    parser.add_argument("--pr-number", type=int, required=True)
    parser.add_argument("--body-file", type=Path, required=True)
    parser.add_argument("--api-base", default="https://api.github.com")
    args = parser.parse_args(argv)

    token = os.environ.get("GH_TOKEN") or os.environ.get("GH_ISSUE_TOKEN") or ""
    if not token:
        print("coverage-pr-comment: GH_TOKEN/GH_ISSUE_TOKEN not set, skipping PR comment", file=sys.stderr)
        return 0

    body = args.body_file.read_text(encoding="utf-8")
    try:
        action = upsert_pr_comment(
            repo=args.repo,
            pr_number=args.pr_number,
            body=body,
            token=token,
            api_base=args.api_base,
        )
        print(f"coverage-pr-comment: {action}")
        return 0
    except urllib.error.URLError as exc:
        print(f"coverage-pr-comment: warning: failed to post comment: {exc}", file=sys.stderr)
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
