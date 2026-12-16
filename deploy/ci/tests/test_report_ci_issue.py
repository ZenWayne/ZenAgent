"""Unit tests for deploy/ci/report_ci_issue.py."""

from __future__ import annotations

import os
import unittest
from unittest import mock

from deploy.ci import report_ci_issue as rci


class _FakeClient:
    def __init__(self, existing: dict | None = None) -> None:
        self.repo = "ZenWayne/ZenAgent"
        self.existing = existing
        self.created: list[tuple[str, str, str]] = []
        self.comments: list[tuple[int, str]] = []
        self.closed: list[int] = []

    def find_open_issue(self, workflow: str, label: str) -> dict | None:
        return self.existing

    def create_issue(self, title: str, body: str, label: str) -> dict:
        self.created.append((title, body, label))
        return {"number": 77}

    def add_comment(self, issue_number: int, body: str) -> dict:
        self.comments.append((issue_number, body))
        return {"id": 1}

    def close_issue(self, issue_number: int) -> dict:
        self.closed.append(issue_number)
        return {"number": issue_number, "state": "closed"}


class ReportCiIssueTest(unittest.TestCase):
    def test_sanitize_log_redacts_ansi_bearer_and_secrets(self) -> None:
        raw = (
            "\x1b[31mERROR\x1b[0m Authorization: Bearer ghp_1234567890abcdef\n"
            "FORGEJO_TOKEN=supersecretvalue123\n"
            "```code```\n"
        )
        cleaned = rci.sanitize_log_excerpt(raw)
        self.assertNotIn("\x1b[31m", cleaned)
        self.assertNotIn("ghp_1234567890abcdef", cleaned)
        self.assertNotIn("supersecretvalue123", cleaned)
        self.assertIn("Bearer [REDACTED]", cleaned)
        self.assertIn("FORGEJO_TOKEN=[REDACTED]", cleaned)
        self.assertNotIn("```", cleaned)

    def test_failure_creates_new_issue_when_none_open(self) -> None:
        client = _FakeClient(existing=None)
        commit = rci.CommitInfo(sha="a" * 40, short_sha="aaaaaaaa", subject="break build", author="alice")
        outcome = rci.report_status(
            client,  # type: ignore[arg-type]
            workflow="ci",
            status="failure",
            commit=commit,
            run_url="http://100.121.231.24:3001/wayne/zenagent/actions/runs/9",
            log_excerpt="boom",
        )
        self.assertEqual(outcome, "created:#77")
        self.assertEqual(len(client.created), 1)
        title, body, label = client.created[0]
        self.assertEqual(title, "[CI] master ci failed (aaaaaaaa)")
        self.assertEqual(label, "ci-failure")
        self.assertIn("<!-- ci-failure-workflow:ci -->", body)
        self.assertIn("boom", body)

    def test_failure_comments_on_existing_open_issue(self) -> None:
        client = _FakeClient(existing={"number": 55})
        commit = rci.CommitInfo(sha="b" * 40, short_sha="bbbbbbbb", subject="still failing", author="bob")
        outcome = rci.report_status(
            client,  # type: ignore[arg-type]
            workflow="ci",
            status="failure",
            commit=commit,
            run_url="http://100.121.231.24:3001/wayne/zenagent/actions/runs/10",
            log_excerpt="still boom",
        )
        self.assertEqual(outcome, "commented:#55")
        self.assertEqual(len(client.comments), 1)
        self.assertEqual(len(client.created), 0)

    def test_success_closes_existing_open_issue(self) -> None:
        client = _FakeClient(existing={"number": 55})
        commit = rci.CommitInfo(sha="c" * 40, short_sha="cccccccc", subject="fix build", author="carol")
        outcome = rci.report_status(
            client,  # type: ignore[arg-type]
            workflow="ci",
            status="success",
            commit=commit,
            run_url="http://100.121.231.24:3001/wayne/zenagent/actions/runs/11",
            log_excerpt="",
        )
        self.assertEqual(outcome, "closed:#55")
        self.assertEqual(client.closed, [55])
        self.assertEqual(len(client.comments), 1)

    def test_success_without_open_issue_is_noop(self) -> None:
        client = _FakeClient(existing=None)
        commit = rci.CommitInfo(sha="c" * 40, short_sha="cccccccc", subject="ok", author="carol")
        outcome = rci.report_status(
            client,  # type: ignore[arg-type]
            workflow="ci",
            status="success",
            commit=commit,
            run_url="",
            log_excerpt="",
        )
        self.assertEqual(outcome, "noop:no-open-issue")

    def test_cancelled_and_missing_token_are_ignored(self) -> None:
        rc_cancel = rci.main(["--workflow", "ci", "--status", "cancelled", "--sha", "a" * 40])
        self.assertEqual(rc_cancel, 0)
        with mock.patch.dict(os.environ, {}, clear=True):
            rc_no_tok = rci.main(["--workflow", "ci", "--status", "failure", "--sha", "a" * 40])
        self.assertEqual(rc_no_tok, 0)


if __name__ == "__main__":
    unittest.main()
