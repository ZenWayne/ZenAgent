"""Unit tests for deploy/ci/pre_merge_gate.py."""

from __future__ import annotations

import contextlib
import io
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
import unittest
from unittest import mock

from deploy.ci import pre_merge_gate as pmg

HEAD_SHA = "a" * 40
BASE_SHA = "b" * 40
TREE_SHA = "c" * 40
MASTER_SHA = "d" * 40


def _proc(rc: int = 0, stdout: str = "", stderr: str = "") -> subprocess.CompletedProcess[str]:
    return subprocess.CompletedProcess(args=[], returncode=rc, stdout=stdout, stderr=stderr)


class PreMergeGateTest(unittest.TestCase):
    def _cfg(self, **overrides: object) -> pmg.GateConfig:
        base = dict(
            repo_root=Path("/tmp/zen"),
            pr_number="42",
            head_sha=HEAD_SHA,
            poll_interval_sec=0.1,
            timeout_sec=30.0,
            dispatch_locate_timeout_sec=5.0,
        )
        base.update(overrides)
        return pmg.GateConfig(**base)  # type: ignore[arg-type]

    def test_red_master_blocks_normal_pr(self) -> None:
        def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
            if args[:2] == ["fj", "api"] and "branches/master" in args[2]:
                return _proc(0, json.dumps({"commit": {"id": MASTER_SHA}}))
            if args[:2] == ["fj", "api"] and f"commits/{MASTER_SHA}/status" in args[2]:
                return _proc(0, json.dumps({"state": "failure", "statuses": [{"context": "CI", "status": "failure"}]}))
            if args[:3] == ["gh", "pr", "view"]:
                return _proc(0, json.dumps({"labels": [{"name": "enhancement"}]}))
            raise AssertionError(f"unexpected cmd: {args}")

        rc = pmg.execute_gate(self._cfg(), run_cmd=fake_cmd, sleep_fn=lambda _: None)
        self.assertEqual(rc, 2)

    def test_red_master_allows_ci_fix_label_and_short_circuits_docs(self) -> None:
        def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
            if args[:2] == ["fj", "api"] and "branches/master" in args[2]:
                return _proc(0, json.dumps({"commit": {"id": MASTER_SHA}}))
            if args[:2] == ["fj", "api"] and f"commits/{MASTER_SHA}/status" in args[2]:
                return _proc(0, json.dumps({"state": "failure", "statuses": []}))
            if args[:3] == ["gh", "pr", "view"]:
                return _proc(0, json.dumps({"labels": [{"name": "ci-fix"}]}))
            if args[:2] == ["git", "fetch"]:
                return _proc(0)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{commit}}" in args:
                return _proc(0, HEAD_SHA)
            if args[:2] == ["git", "merge-base"]:
                return _proc(0, BASE_SHA)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{tree}}" in args:
                return _proc(0, TREE_SHA)
            if args[:2] == ["git", "-c"] and "diff" in args:
                return _proc(0, "docs/ci/README.md\n")
            raise AssertionError(f"unexpected cmd: {args}")

        rc = pmg.execute_gate(
            self._cfg(),
            run_cmd=fake_cmd,
            sleep_fn=lambda _: None,
            doc_check_fn=lambda *_, **__: {"passed": True, "diff_check_ok": True, "link_errors": []},
        )
        self.assertEqual(rc, 0)

    def test_pure_docs_pr_fails_when_doc_checks_fail(self) -> None:
        def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
            if args[:2] == ["git", "fetch"]:
                return _proc(0)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{commit}}" in args:
                return _proc(0, HEAD_SHA)
            if args[:2] == ["git", "merge-base"]:
                return _proc(0, BASE_SHA)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{tree}}" in args:
                return _proc(0, TREE_SHA)
            if args[:2] == ["git", "-c"] and "diff" in args:
                return _proc(0, "docs/ci/README.md\n")
            raise AssertionError(f"unexpected cmd: {args}")

        rc = pmg.execute_gate(
            self._cfg(check_master_health=False),
            run_cmd=fake_cmd,
            sleep_fn=lambda _: None,
            doc_check_fn=lambda *_, **__: {"passed": False, "diff_check_ok": True, "link_errors": ["broken"]},
        )
        self.assertEqual(rc, 1)

    def test_run_exact_sha_doc_checks_creates_and_cleans_detached_worktree_when_dirty(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            repo.mkdir()
            subprocess.run(["git", "init", "-q", str(repo)], check=True)
            subprocess.run(["git", "-C", str(repo), "config", "user.email", "ci@test.local"], check=True)
            subprocess.run(["git", "-C", str(repo), "config", "user.name", "CI"], check=True)

            (repo / "README.md").write_text("# Title\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(repo), "add", "README.md"], check=True)
            subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "init"], check=True)
            base_sha = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()

            (repo / "README.md").write_text("# Title\n\nClean commit.\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(repo), "add", "README.md"], check=True)
            subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "docs"], check=True)
            head_sha = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()

            # Dirty the candidate worktree with a broken link not in head_sha.
            (repo / "README.md").write_text("[broken](nope.md)\n", encoding="utf-8")

            cfg = self._cfg(repo_root=repo, head_sha=head_sha, worktree_path=repo)
            res = pmg.run_exact_sha_doc_checks(cfg, base_sha=base_sha, changed_files=["README.md"])
            self.assertTrue(res["passed"])

            # Verify no leaked worktrees remain.
            wt_list = subprocess.check_output(["git", "-C", str(repo), "worktree", "list", "--porcelain"], text=True)
            self.assertEqual(wt_list.count("worktree "), 1)

    def test_dispatch_pass_pushes_verified_marker_and_cleans_temp_refs(self) -> None:
        calls: list[list[str]] = []
        poll_count = 0

        def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
            nonlocal poll_count
            calls.append(args)
            if args[:2] == ["fj", "api"] and "branches/master" in args[2]:
                return _proc(0, json.dumps({"commit": {"id": MASTER_SHA}}))
            if args[:2] == ["fj", "api"] and f"commits/{MASTER_SHA}/status" in args[2]:
                return _proc(0, json.dumps({"state": "success", "statuses": []}))
            if args[:2] == ["git", "fetch"]:
                return _proc(0)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{commit}}" in args:
                return _proc(0, HEAD_SHA)
            if args[:2] == ["git", "merge-base"]:
                return _proc(0, BASE_SHA)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{tree}}" in args:
                return _proc(0, TREE_SHA)
            if args[:2] == ["git", "-c"] and "diff" in args:
                return _proc(0, "agentflow/core/runtime.cc\n")
            if args[:2] == ["git", "push"]:
                return _proc(0)
            if args[:2] == ["fj", "api"] and "actions/runs?limit=50" in args[2]:
                return _proc(0, json.dumps({"workflow_runs": []}))
            if args[:3] == ["fj", "workflow", "run"]:
                return _proc(0, "dispatched")
            if args[:2] == ["fj", "api"] and "actions/runs?limit=30" in args[2]:
                return _proc(
                    0,
                    json.dumps(
                        {
                            "workflow_runs": [
                                {
                                    "id": 101,
                                    "index_in_repo": 12,
                                    "workflow_id": "quality.yml",
                                    "trigger_event": "workflow_dispatch",
                                    "title": f"ci · {HEAD_SHA} · all",
                                    "status": "running",
                                    "html_url": "http://100.121.231.24:3001/wayne/zenagent/actions/runs/12",
                                }
                            ]
                        }
                    ),
                )
            if args[:2] == ["fj", "api"] and args[2].endswith("actions/runs/101"):
                poll_count += 1
                if poll_count == 1:
                    status = "blocked"
                elif poll_count == 2:
                    status = "running"
                else:
                    status = "success"
                return _proc(0, json.dumps({"id": 101, "index_in_repo": 12, "status": status}))
            raise AssertionError(f"unexpected cmd: {args}")

        rc = pmg.execute_gate(self._cfg(), run_cmd=fake_cmd, sleep_fn=lambda _: None)
        self.assertEqual(rc, 0)

        dispatch_cmds = [c for c in calls if c[:3] == ["fj", "workflow", "run"]]
        self.assertEqual(len(dispatch_cmds), 1)
        self.assertIn("classification_mode=scoped", dispatch_cmds[0])
        self.assertIn(f"comparison_base={BASE_SHA}", dispatch_cmds[0])
        self.assertIn("scope=all", dispatch_cmds[0])
        self.assertIn("runner=k3s-cpp", dispatch_cmds[0])

        push_cmds = [c for c in calls if c[:2] == ["git", "push"]]
        self.assertTrue(any(f"{HEAD_SHA}:refs/ci-verified/quality/{TREE_SHA}" in c for c in push_cmds))
        self.assertTrue(any(":refs/pre-merge/pr-42" in c for c in push_cmds))

    def test_failed_run_blocks_merge_and_cleans_temp_refs(self) -> None:
        calls: list[list[str]] = []

        def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
            calls.append(args)
            if args[:2] == ["fj", "api"] and "branches/master" in args[2]:
                return _proc(0, json.dumps({"commit": {"id": MASTER_SHA}}))
            if args[:2] == ["fj", "api"] and f"commits/{MASTER_SHA}/status" in args[2]:
                return _proc(0, json.dumps({"state": "success", "statuses": []}))
            if args[:2] == ["git", "fetch"]:
                return _proc(0)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{commit}}" in args:
                return _proc(0, HEAD_SHA)
            if args[:2] == ["git", "merge-base"]:
                return _proc(0, BASE_SHA)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{tree}}" in args:
                return _proc(0, TREE_SHA)
            if args[:2] == ["git", "-c"] and "diff" in args:
                return _proc(0, "agentflow/core/runtime.cc\n")
            if args[:2] == ["git", "push"]:
                return _proc(0)
            if args[:2] == ["fj", "api"] and "actions/runs?limit=50" in args[2]:
                return _proc(
                    0,
                    json.dumps(
                        {
                            "workflow_runs": [
                                {
                                    "id": 202,
                                    "index_in_repo": 20,
                                    "workflow_id": "quality.yml",
                                    "trigger_event": "workflow_dispatch",
                                    "title": f"ci · {HEAD_SHA} · all",
                                    "status": "running",
                                }
                            ]
                        }
                    ),
                )
            if args[:2] == ["fj", "api"] and args[2].endswith("actions/runs/202"):
                return _proc(0, json.dumps({"id": 202, "index_in_repo": 20, "status": "failure"}))
            raise AssertionError(f"unexpected cmd: {args}")

        rc = pmg.execute_gate(self._cfg(), run_cmd=fake_cmd, sleep_fn=lambda _: None)
        self.assertEqual(rc, 1)
        push_cmds = [c for c in calls if c[:2] == ["git", "push"]]
        self.assertFalse(any("refs/ci-verified/" in " ".join(c) for c in push_cmds))
        self.assertTrue(any(":refs/pre-merge/pr-42" in c for c in push_cmds))

    def test_timeout_cancels_active_run_and_returns_124(self) -> None:
        calls: list[list[str]] = []
        now = [0.0]

        def monotonic() -> float:
            now[0] += 20.0
            return now[0]

        def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
            calls.append(args)
            if args[:2] == ["git", "fetch"]:
                return _proc(0)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{commit}}" in args:
                return _proc(0, HEAD_SHA)
            if args[:2] == ["git", "merge-base"]:
                return _proc(0, BASE_SHA)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{tree}}" in args:
                return _proc(0, TREE_SHA)
            if args[:2] == ["git", "-c"] and "diff" in args:
                return _proc(0, "agentflow/core/runtime.cc\n")
            if args[:2] == ["git", "push"]:
                return _proc(0)
            if args[:2] == ["fj", "api"] and "actions/runs?limit=50" in args[2]:
                return _proc(
                    0,
                    json.dumps(
                        {
                            "workflow_runs": [
                                {
                                    "id": 303,
                                    "index_in_repo": 30,
                                    "workflow_id": "quality.yml",
                                    "trigger_event": "workflow_dispatch",
                                    "title": f"ci · {HEAD_SHA} · all",
                                    "status": "running",
                                }
                            ]
                        }
                    ),
                )
            if args[:2] == ["fj", "api"] and args[2].endswith("actions/runs/303"):
                return _proc(0, json.dumps({"id": 303, "index_in_repo": 30, "status": "running"}))
            if args[:3] == ["fj", "run", "cancel"]:
                return _proc(0)
            raise AssertionError(f"unexpected cmd: {args}")

        rc = pmg.execute_gate(
            self._cfg(check_master_health=False, timeout_sec=10.0),
            run_cmd=fake_cmd,
            sleep_fn=lambda _: None,
            monotonic_fn=monotonic,
        )
        self.assertEqual(rc, 124)
        self.assertTrue(any(c[:4] == ["fj", "run", "cancel", "30"] for c in calls))

    def test_ci_contract_only_pr_dispatches_but_skips_verified_tree_marker(self) -> None:
        calls: list[list[str]] = []

        def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
            calls.append(args)
            if args[:2] == ["git", "fetch"]:
                return _proc(0)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{commit}}" in args:
                return _proc(0, HEAD_SHA)
            if args[:2] == ["git", "merge-base"]:
                return _proc(0, BASE_SHA)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{tree}}" in args:
                return _proc(0, TREE_SHA)
            if args[:2] == ["git", "-c"] and "diff" in args:
                return _proc(0, "deploy/ci/report_ci_issue.py\n")
            if args[:2] == ["git", "push"]:
                return _proc(0)
            if args[:2] == ["fj", "api"] and "actions/runs?limit=50" in args[2]:
                return _proc(
                    0,
                    json.dumps(
                        {
                            "workflow_runs": [
                                {
                                    "id": 404,
                                    "index_in_repo": 40,
                                    "workflow_id": "quality.yml",
                                    "trigger_event": "workflow_dispatch",
                                    "title": f"ci · {HEAD_SHA} · all",
                                    "status": "success",
                                }
                            ]
                        }
                    ),
                )
            raise AssertionError(f"unexpected cmd: {args}")

        rc = pmg.execute_gate(self._cfg(check_master_health=False), run_cmd=fake_cmd, sleep_fn=lambda _: None)
        self.assertEqual(rc, 0)
        push_cmds = [c for c in calls if c[:2] == ["git", "push"]]
        self.assertFalse(any("refs/ci-verified/" in " ".join(c) for c in push_cmds))

    def test_externally_cancelled_run_returns_tempfail_75(self) -> None:
        calls: list[list[str]] = []

        def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
            calls.append(args)
            if args[:2] == ["git", "fetch"]:
                return _proc(0)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{commit}}" in args:
                return _proc(0, HEAD_SHA)
            if args[:2] == ["git", "merge-base"]:
                return _proc(0, BASE_SHA)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{tree}}" in args:
                return _proc(0, TREE_SHA)
            if args[:2] == ["git", "-c"] and "diff" in args:
                return _proc(0, "agentflow/core/runtime.cc\n")
            if args[:2] == ["git", "push"]:
                return _proc(0)
            if args[:2] == ["fj", "api"] and "actions/runs?limit=50" in args[2]:
                return _proc(
                    0,
                    json.dumps(
                        {
                            "workflow_runs": [
                                {
                                    "id": 606,
                                    "index_in_repo": 60,
                                    "workflow_id": "quality.yml",
                                    "trigger_event": "workflow_dispatch",
                                    "title": f"quality · {HEAD_SHA} · all",
                                    "status": "running",
                                }
                            ]
                        }
                    ),
                )
            if args[:2] == ["fj", "api"] and args[2].endswith("actions/runs/606"):
                return _proc(0, json.dumps({"id": 606, "index_in_repo": 60, "status": "cancelled"}))
            raise AssertionError(f"unexpected cmd: {args}")

        rc = pmg.execute_gate(
            self._cfg(check_master_health=False),
            run_cmd=fake_cmd,
            sleep_fn=lambda _: None,
            install_signals=False,
        )
        self.assertEqual(rc, pmg.EX_TEMPFAIL)
        push_cmds = [c for c in calls if c[:2] == ["git", "push"]]
        self.assertFalse(any("refs/ci-verified/" in " ".join(c) for c in push_cmds))
        self.assertTrue(any(":refs/pre-merge/pr-42" in c for c in push_cmds))

    def test_running_stall_checks_logs_and_cancels_with_tempfail_75(self) -> None:
        calls: list[list[str]] = []
        now = [0.0]
        log_calls = [0]

        def monotonic() -> float:
            now[0] += 100.0
            return now[0]

        def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
            calls.append(args)
            if args[:2] == ["git", "fetch"]:
                return _proc(0)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{commit}}" in args:
                return _proc(0, HEAD_SHA)
            if args[:2] == ["git", "merge-base"]:
                return _proc(0, BASE_SHA)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{tree}}" in args:
                return _proc(0, TREE_SHA)
            if args[:2] == ["git", "-c"] and "diff" in args:
                return _proc(0, "agentflow/core/runtime.cc\n")
            if args[:2] == ["git", "push"]:
                return _proc(0)
            if args[:2] == ["fj", "api"] and "actions/runs?limit=50" in args[2]:
                return _proc(
                    0,
                    json.dumps(
                        {
                            "workflow_runs": [
                                {
                                    "id": 707,
                                    "index_in_repo": 70,
                                    "workflow_id": "quality.yml",
                                    "trigger_event": "workflow_dispatch",
                                    "title": f"quality · {HEAD_SHA} · all",
                                    "status": "running",
                                    "updated": "2026-12-30T06:00:00Z",
                                }
                            ]
                        }
                    ),
                )
            if args[:2] == ["fj", "api"] and args[2].endswith("actions/runs/707"):
                return _proc(
                    0,
                    json.dumps(
                        {
                            "id": 707,
                            "index_in_repo": 70,
                            "status": "running",
                            "updated": "2026-12-30T06:00:00Z",
                        }
                    ),
                )
            if args[:3] == ["fj", "run", "logs"]:
                log_calls[0] += 1
                # First probe sees live output (resets timer); second probe sees identical output (stalled).
                return _proc(0, "compiling target 1/10\n")
            if args[:3] == ["fj", "run", "cancel"]:
                return _proc(0)
            raise AssertionError(f"unexpected cmd: {args}")

        rc = pmg.execute_gate(
            self._cfg(check_master_health=False, timeout_sec=2000.0, stall_timeout_sec=150.0),
            run_cmd=fake_cmd,
            sleep_fn=lambda _: None,
            monotonic_fn=monotonic,
            install_signals=False,
        )
        self.assertEqual(rc, pmg.EX_TEMPFAIL)
        self.assertEqual(log_calls[0], 2)
        self.assertTrue(any(c[:4] == ["fj", "run", "cancel", "70"] for c in calls))
        push_cmds = [c for c in calls if c[:2] == ["git", "push"]]
        self.assertTrue(any(":refs/pre-merge/pr-42" in c for c in push_cmds))

    def test_signal_interrupt_cancels_active_run_cleans_refs_and_returns_75(self) -> None:
        import os
        import signal

        calls: list[list[str]] = []

        def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
            calls.append(args)
            if args[:2] == ["git", "fetch"]:
                return _proc(0)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{commit}}" in args:
                return _proc(0, HEAD_SHA)
            if args[:2] == ["git", "merge-base"]:
                return _proc(0, BASE_SHA)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{tree}}" in args:
                return _proc(0, TREE_SHA)
            if args[:2] == ["git", "-c"] and "diff" in args:
                return _proc(0, "agentflow/core/runtime.cc\n")
            if args[:2] == ["git", "push"]:
                return _proc(0)
            if args[:2] == ["fj", "api"] and "actions/runs?limit=50" in args[2]:
                return _proc(
                    0,
                    json.dumps(
                        {
                            "workflow_runs": [
                                {
                                    "id": 808,
                                    "index_in_repo": 80,
                                    "workflow_id": "quality.yml",
                                    "trigger_event": "workflow_dispatch",
                                    "title": f"quality · {HEAD_SHA} · all",
                                    "status": "running",
                                }
                            ]
                        }
                    ),
                )
            if args[:2] == ["fj", "api"] and args[2].endswith("actions/runs/808"):
                return _proc(0, json.dumps({"id": 808, "index_in_repo": 80, "status": "running"}))
            if args[:3] == ["fj", "run", "cancel"]:
                return _proc(0)
            raise AssertionError(f"unexpected cmd: {args}")

        def trigger_sigterm(_: float) -> None:
            os.kill(os.getpid(), signal.SIGTERM)

        rc = pmg.execute_gate(
            self._cfg(check_master_health=False, timeout_sec=600.0),
            run_cmd=fake_cmd,
            sleep_fn=trigger_sigterm,
            install_signals=True,
        )
        self.assertEqual(rc, pmg.EX_TEMPFAIL)
        self.assertTrue(any(c[:4] == ["fj", "run", "cancel", "80"] for c in calls))
        push_cmds = [c for c in calls if c[:2] == ["git", "push"]]
        self.assertTrue(any(":refs/pre-merge/pr-42" in c for c in push_cmds))

    def test_quality_workflow_change_skips_verified_tree_marker_so_master_runs_new_workflow(self) -> None:
        calls: list[list[str]] = []

        def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
            calls.append(args)
            if args[:2] == ["git", "fetch"]:
                return _proc(0)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{commit}}" in args:
                return _proc(0, HEAD_SHA)
            if args[:2] == ["git", "merge-base"]:
                return _proc(0, BASE_SHA)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{tree}}" in args:
                return _proc(0, TREE_SHA)
            if args[:2] == ["git", "-c"] and "diff" in args:
                return _proc(0, ".forgejo/workflows/quality.yml\ndeploy/ci/bazel_remote_cache.py\n")
            if args[:2] == ["git", "push"]:
                return _proc(0)
            if args[:2] == ["fj", "api"] and "actions/runs?limit=50" in args[2]:
                return _proc(
                    0,
                    json.dumps(
                        {
                            "workflow_runs": [
                                {
                                    "id": 505,
                                    "index_in_repo": 50,
                                    "workflow_id": "quality.yml",
                                    "trigger_event": "workflow_dispatch",
                                    "title": f"quality · {HEAD_SHA} · all",
                                    "status": "success",
                                }
                            ]
                        }
                    ),
                )
            raise AssertionError(f"unexpected cmd: {args}")

        rc = pmg.execute_gate(self._cfg(check_master_health=False), run_cmd=fake_cmd, sleep_fn=lambda _: None)
        self.assertEqual(rc, 0)
        push_cmds = [c for c in calls if c[:2] == ["git", "push"]]
        self.assertFalse(any("refs/ci-verified/" in " ".join(c) for c in push_cmds))

    def test_transient_log_probe_failure_does_not_cancel_live_run(self) -> None:
        calls: list[list[str]] = []
        now = [0.0]
        polls = [0]

        def monotonic() -> float:
            now[0] += 100.0
            return now[0]

        def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
            calls.append(args)
            if args[:2] == ["git", "fetch"]:
                return _proc(0)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{commit}}" in args:
                return _proc(0, HEAD_SHA)
            if args[:2] == ["git", "merge-base"]:
                return _proc(0, BASE_SHA)
            if args[:2] == ["git", "rev-parse"] and f"{HEAD_SHA}^{{tree}}" in args:
                return _proc(0, TREE_SHA)
            if args[:2] == ["git", "-c"] and "diff" in args:
                return _proc(0, "agentflow/core/runtime.cc\n")
            if args[:2] == ["git", "push"]:
                return _proc(0)
            if args[:2] == ["fj", "api"] and "actions/runs?limit=50" in args[2]:
                return _proc(
                    0,
                    json.dumps(
                        {
                            "workflow_runs": [
                                {
                                    "id": 909,
                                    "index_in_repo": 90,
                                    "workflow_id": "quality.yml",
                                    "trigger_event": "workflow_dispatch",
                                    "title": f"quality · {HEAD_SHA} · all",
                                    "status": "running",
                                    "updated": "2026-12-30T06:00:00Z",
                                }
                            ]
                        }
                    ),
                )
            if args[:2] == ["fj", "api"] and args[2].endswith("actions/runs/909"):
                polls[0] += 1
                status = "success" if polls[0] >= 4 else "running"
                return _proc(
                    0,
                    json.dumps(
                        {
                            "id": 909,
                            "index_in_repo": 90,
                            "status": status,
                            "updated": "2026-12-30T06:00:00Z",
                        }
                    ),
                )
            if args[:3] == ["fj", "run", "logs"]:
                return _proc(1, "", "temporary API error")
            raise AssertionError(f"unexpected cmd: {args}")

        rc = pmg.execute_gate(
            self._cfg(check_master_health=False, timeout_sec=2000.0, stall_timeout_sec=150.0),
            run_cmd=fake_cmd,
            sleep_fn=lambda _: None,
            monotonic_fn=monotonic,
            install_signals=False,
        )
        self.assertEqual(rc, 0)
        self.assertFalse(any(c[:3] == ["fj", "run", "cancel"] for c in calls))
        self.assertTrue(any(c[:3] == ["fj", "run", "logs"] for c in calls))


class SyntheticMergeGateTest(unittest.TestCase):
    def _init_repo(self, root: Path) -> str:
        root.mkdir(parents=True, exist_ok=True)
        subprocess.run(["git", "init", "-q", "-b", "master", str(root)], check=True)
        subprocess.run(["git", "-C", str(root), "config", "user.email", "ci@test.local"], check=True)
        subprocess.run(["git", "-C", str(root), "config", "user.name", "CI"], check=True)
        (root / "agentflow").mkdir(parents=True, exist_ok=True)
        (root / "docs" / "ci").mkdir(parents=True, exist_ok=True)
        (root / "agentflow" / "core.cc").write_text("int core() { return 1; }\n", encoding="utf-8")
        (root / "agentflow" / "other.cc").write_text("int other() { return 1; }\n", encoding="utf-8")
        (root / "docs" / "ci" / "guide.md").write_text("# Guide\n", encoding="utf-8")
        subprocess.run(["git", "-C", str(root), "add", "."], check=True)
        subprocess.run(["git", "-C", str(root), "commit", "-q", "-m", "base"], check=True)
        return subprocess.check_output(["git", "-C", str(root), "rev-parse", "HEAD"], text=True).strip()

    def _commit_on(self, root: Path, parent: str, branch: str, files: dict[str, str], msg: str) -> str:
        subprocess.run(["git", "-C", str(root), "checkout", "-q", "-B", branch, parent], check=True)
        for rel, content in files.items():
            target = root / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(content, encoding="utf-8")
            subprocess.run(["git", "-C", str(root), "add", rel], check=True)
        subprocess.run(["git", "-C", str(root), "commit", "-q", "-m", msg], check=True)
        return subprocess.check_output(["git", "-C", str(root), "rev-parse", "HEAD"], text=True).strip()

    def _squash_tree(self, root: Path, base_sha: str, pr_shas: list[str]) -> list[str]:
        """Compute expected GitHub squash-merge cumulative tree SHAs using a temp worktree."""
        trees: list[str] = []
        with tempfile.TemporaryDirectory() as wt_tmp:
            wt = Path(wt_tmp) / "wt"
            subprocess.run(["git", "-C", str(root), "worktree", "add", "--detach", str(wt), base_sha], check=True)
            try:
                for idx, sha in enumerate(pr_shas):
                    subprocess.run(["git", "-C", str(wt), "merge", "--squash", sha], check=True, capture_output=True)
                    subprocess.run(
                        ["git", "-C", str(wt), "commit", "-q", "-m", f"squash {idx + 1}"],
                        check=True,
                        capture_output=True,
                    )
                    tree = subprocess.check_output(["git", "-C", str(wt), "rev-parse", "HEAD^{tree}"], text=True).strip()
                    trees.append(tree)
            finally:
                subprocess.run(["git", "-C", str(root), "worktree", "remove", "--force", str(wt)], check=True)
        return trees

    def test_single_pr_behind_master_matches_squash_tree_and_dispatches_synthetic_commit(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            b0 = self._init_repo(repo)
            b1 = self._commit_on(repo, b0, "master", {"agentflow/other.cc": "int other() { return 2; }\n"}, "master advance")
            pr1 = self._commit_on(repo, b0, "pr-1", {"agentflow/core.cc": "int core() { return 42; }\n"}, "pr1 change")
            subprocess.run(["git", "-C", str(repo), "checkout", "-q", "master"], check=True)
            expected_trees = self._squash_tree(repo, b1, [pr1])

            calls: list[list[str]] = []

            def hybrid_cmd(args: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
                calls.append(args)
                if args[:2] == ["git", "push"]:
                    return _proc(0)
                if args[:2] == ["fj", "api"] and "actions/runs?limit=50" in args[2]:
                    return _proc(0, json.dumps({"workflow_runs": []}))
                if args[:3] == ["fj", "workflow", "run"]:
                    return _proc(0, "dispatched")
                if args[:2] == ["fj", "api"] and "actions/runs?limit=30" in args[2]:
                    # Extract dispatched source_ref from prior fj workflow run command.
                    dispatch_cmd = [c for c in calls if c[:3] == ["fj", "workflow", "run"]][-1]
                    src_ref = [tok.split("=", 1)[1] for tok in dispatch_cmd if tok.startswith("source_ref=")][0]
                    return _proc(
                        0,
                        json.dumps(
                            {
                                "workflow_runs": [
                                    {
                                        "id": 1001,
                                        "index_in_repo": 101,
                                        "workflow_id": "quality.yml",
                                        "trigger_event": "workflow_dispatch",
                                        "title": f"quality · {src_ref} · all",
                                        "status": "success",
                                        "html_url": "http://127.0.0.1:3001/wayne/zenagent/actions/runs/101",
                                    }
                                ]
                            }
                        ),
                    )
                return pmg._default_run_cmd(
                    args,
                    cwd=kwargs.get("cwd"),
                    timeout=float(kwargs.get("timeout", 60.0)),
                    extra_env=kwargs.get("extra_env"),  # type: ignore[arg-type]
                )  # type: ignore[arg-type]

            cfg = pmg.GateConfig(
                repo_root=repo,
                pr_number="42",
                head_sha=pr1,
                poll_interval_sec=0.1,
                timeout_sec=30.0,
                dispatch_locate_timeout_sec=5.0,
                check_master_health=False,
                synthetic_merge=True,
                target_base_sha=b1,
            )
            stdout_buf = io.StringIO()
            with contextlib.redirect_stdout(stdout_buf):
                rc = pmg.execute_gate(cfg, run_cmd=hybrid_cmd, sleep_fn=lambda _: None, install_signals=False)

            self.assertEqual(rc, 0)
            summary = json.loads(stdout_buf.getvalue())
            self.assertTrue(summary["synthetic_merge"])
            self.assertEqual(summary["target_base_sha"], b1)
            self.assertEqual(summary["tree_sha"], expected_trees[0])
            synth_sha = summary["synthetic_commit_sha"]
            self.assertNotEqual(synth_sha, pr1)

            dispatch_cmds = [c for c in calls if c[:3] == ["fj", "workflow", "run"]]
            self.assertEqual(len(dispatch_cmds), 1)
            self.assertIn(f"source_ref={synth_sha}", dispatch_cmds[0])
            self.assertIn(f"comparison_base={b1}", dispatch_cmds[0])
            self.assertIn("classification_mode=scoped", dispatch_cmds[0])
            self.assertIn("runner=k3s-cpp", dispatch_cmds[0])

            push_cmds = [c for c in calls if c[:2] == ["git", "push"]]
            self.assertTrue(any(f"{synth_sha}:refs/pre-merge/pr-42" in c and f"{b1}:refs/pre-merge/base-42" in c for c in push_cmds))
            self.assertTrue(any(f"{synth_sha}:refs/ci-verified/quality/{expected_trees[0]}" in c for c in push_cmds))
            self.assertTrue(any(":refs/pre-merge/pr-42" in c for c in push_cmds))

            # Working tree must remain completely untouched at master.
            head_after = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()
            status_after = subprocess.check_output(["git", "-C", str(repo), "status", "--porcelain"], text=True)
            self.assertEqual(head_after, b1)
            self.assertEqual(status_after, "")

    def test_multi_pr_batch_stacking_publishes_cumulative_verified_trees(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            b0 = self._init_repo(repo)
            b1 = self._commit_on(repo, b0, "master", {"agentflow/other.cc": "int other() { return 2; }\n"}, "master advance")
            pr1 = self._commit_on(repo, b0, "pr-1", {"agentflow/f1.cc": "int f1() { return 1; }\n"}, "pr1")
            pr2 = self._commit_on(repo, b0, "pr-2", {"agentflow/f2.cc": "int f2() { return 2; }\n"}, "pr2")
            pr3 = self._commit_on(repo, b0, "pr-3", {"docs/ci/note.md": "# Note\n"}, "pr3")
            subprocess.run(["git", "-C", str(repo), "checkout", "-q", "master"], check=True)
            expected_trees = self._squash_tree(repo, b1, [pr1, pr2, pr3])

            calls: list[list[str]] = []

            def hybrid_cmd(args: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
                calls.append(args)
                if args[:2] == ["git", "push"]:
                    return _proc(0)
                if args[:2] == ["fj", "api"] and "actions/runs?limit=50" in args[2]:
                    return _proc(0, json.dumps({"workflow_runs": []}))
                if args[:3] == ["fj", "workflow", "run"]:
                    return _proc(0, "dispatched")
                if args[:2] == ["fj", "api"] and "actions/runs?limit=30" in args[2]:
                    dispatch_cmd = [c for c in calls if c[:3] == ["fj", "workflow", "run"]][-1]
                    src_ref = [tok.split("=", 1)[1] for tok in dispatch_cmd if tok.startswith("source_ref=")][0]
                    return _proc(
                        0,
                        json.dumps(
                            {
                                "workflow_runs": [
                                    {
                                        "id": 1002,
                                        "index_in_repo": 102,
                                        "workflow_id": "quality.yml",
                                        "trigger_event": "workflow_dispatch",
                                        "title": f"quality · {src_ref} · all",
                                        "status": "success",
                                    }
                                ]
                            }
                        ),
                    )
                return pmg._default_run_cmd(
                    args,
                    cwd=kwargs.get("cwd"),
                    timeout=float(kwargs.get("timeout", 60.0)),
                    extra_env=kwargs.get("extra_env"),  # type: ignore[arg-type]
                )  # type: ignore[arg-type]

            cfg = pmg.GateConfig(
                repo_root=repo,
                pr_number="99",
                head_sha=pr3,
                poll_interval_sec=0.1,
                timeout_sec=30.0,
                dispatch_locate_timeout_sec=5.0,
                check_master_health=False,
                synthetic_merge=True,
                target_base_sha=b1,
                batch_head_shas=(pr1, pr2, pr3),
            )
            stdout_buf = io.StringIO()
            with contextlib.redirect_stdout(stdout_buf):
                rc = pmg.execute_gate(cfg, run_cmd=hybrid_cmd, sleep_fn=lambda _: None, install_signals=False)

            self.assertEqual(rc, 0)
            summary = json.loads(stdout_buf.getvalue())
            chain = summary["synthetic_chain"]
            self.assertEqual(len(chain), 3)
            self.assertEqual([e["tree_sha"] for e in chain], expected_trees)
            self.assertEqual(summary["tree_sha"], expected_trees[2])

            push_cmds = [c for c in calls if c[:2] == ["git", "push"]]
            verified_pushes = [c for c in push_cmds if any("refs/ci-verified/quality/" in tok for tok in c)]
            self.assertEqual(len(verified_pushes), 1)
            for entry, exp_tree in zip(chain, expected_trees):
                self.assertIn(f"{entry['commit_sha']}:refs/ci-verified/quality/{exp_tree}", verified_pushes[0])

    def test_synthetic_pure_docs_pr_short_circuits_with_doc_checks_without_forgejo(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            b0 = self._init_repo(repo)
            b1 = self._commit_on(repo, b0, "master", {"agentflow/other.cc": "int other() { return 2; }\n"}, "master advance")
            pr_doc = self._commit_on(repo, b0, "pr-doc", {"docs/ci/guide.md": "# Guide\n\nUpdated.\n"}, "docs only")
            subprocess.run(["git", "-C", str(repo), "checkout", "-q", "master"], check=True)

            calls: list[list[str]] = []

            def spy_cmd(args: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
                calls.append(args)
                return pmg._default_run_cmd(
                    args,
                    cwd=kwargs.get("cwd"),
                    timeout=float(kwargs.get("timeout", 60.0)),
                    extra_env=kwargs.get("extra_env"),  # type: ignore[arg-type]
                )  # type: ignore[arg-type]

            cfg = pmg.GateConfig(
                repo_root=repo,
                pr_number="43",
                head_sha=pr_doc,
                check_master_health=False,
                synthetic_merge=True,
                target_base_sha=b1,
            )
            stdout_buf = io.StringIO()
            with contextlib.redirect_stdout(stdout_buf):
                rc = pmg.execute_gate(cfg, run_cmd=spy_cmd, sleep_fn=lambda _: None, install_signals=False)

            self.assertEqual(rc, 0)
            summary = json.loads(stdout_buf.getvalue())
            self.assertTrue(summary["short_circuited"])
            self.assertTrue(summary["synthetic_merge"])
            self.assertTrue(summary["doc_checks"]["passed"])
            self.assertFalse(any(c[:1] == ["fj"] or c[:2] == ["git", "push"] for c in calls))

            wt_list = subprocess.check_output(["git", "-C", str(repo), "worktree", "list", "--porcelain"], text=True)
            self.assertEqual(wt_list.count("worktree "), 1)

    def test_conflict_with_base_returns_exit_code_3_fast_and_sets_conflicted_with_base_true(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            b0 = self._init_repo(repo)
            b1 = self._commit_on(repo, b0, "master", {"agentflow/core.cc": "int core() { return 100; }\n"}, "master conflict")
            pr1 = self._commit_on(repo, b0, "pr-1", {"agentflow/core.cc": "int core() { return 200; }\n"}, "pr1 conflict")
            subprocess.run(["git", "-C", str(repo), "checkout", "-q", "master"], check=True)

            cfg = pmg.GateConfig(
                repo_root=repo,
                pr_number="44",
                head_sha=pr1,
                check_master_health=False,
                synthetic_merge=True,
                target_base_sha=b1,
            )
            stdout_buf = io.StringIO()
            t0 = time.monotonic()
            with contextlib.redirect_stdout(stdout_buf):
                rc = pmg.execute_gate(cfg, sleep_fn=lambda _: None, install_signals=False)
            elapsed = time.monotonic() - t0

            self.assertEqual(rc, pmg.EXIT_CODE_CONFLICT)
            self.assertEqual(rc, 3)
            self.assertLess(elapsed, 1.0)
            payload = json.loads(stdout_buf.getvalue())
            self.assertEqual(payload["status"], "conflict")
            self.assertEqual(payload["exit_code"], 3)
            self.assertEqual(payload["target_base_sha"], b1)
            self.assertEqual(payload["conflicted_sha"], pr1)
            self.assertEqual(payload["conflicted_index"], 0)
            self.assertTrue(payload["conflicted_with_base"])
            self.assertIn("agentflow/core.cc", payload["conflicted_files"])

    def test_batch_conflict_only_with_prior_pr_sets_conflicted_with_base_false(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            b0 = self._init_repo(repo)
            b1 = self._commit_on(repo, b0, "master", {"agentflow/other.cc": "int other() { return 2; }\n"}, "master unrelated")
            pr1 = self._commit_on(repo, b0, "pr-1", {"agentflow/core.cc": "int core() { return 11; }\n"}, "pr1")
            pr2 = self._commit_on(repo, b0, "pr-2", {"agentflow/core.cc": "int core() { return 22; }\n"}, "pr2")
            subprocess.run(["git", "-C", str(repo), "checkout", "-q", "master"], check=True)

            cfg = pmg.GateConfig(
                repo_root=repo,
                pr_number="45",
                head_sha=pr2,
                check_master_health=False,
                synthetic_merge=True,
                target_base_sha=b1,
                batch_head_shas=(pr1, pr2),
            )
            stdout_buf = io.StringIO()
            with contextlib.redirect_stdout(stdout_buf):
                rc = pmg.execute_gate(cfg, sleep_fn=lambda _: None, install_signals=False)

            self.assertEqual(rc, pmg.EXIT_CODE_CONFLICT)
            payload = json.loads(stdout_buf.getvalue())
            self.assertEqual(payload["conflicted_sha"], pr2)
            self.assertEqual(payload["conflicted_index"], 1)
            self.assertFalse(payload["conflicted_with_base"])
            self.assertEqual(payload["prior_merged_shas"], [pr1])
            self.assertIn("agentflow/core.cc", payload["conflicted_files"])

    def test_batch_conflict_at_later_index_also_conflicting_with_base_sets_true(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            b0 = self._init_repo(repo)
            b1 = self._commit_on(repo, b0, "master", {"agentflow/other.cc": "int other() { return 99; }\n"}, "master")
            pr1 = self._commit_on(repo, b0, "pr-1", {"agentflow/core.cc": "int core() { return 11; }\n"}, "pr1")
            pr2 = self._commit_on(repo, b0, "pr-2", {"agentflow/other.cc": "int other() { return 77; }\n"}, "pr2")
            subprocess.run(["git", "-C", str(repo), "checkout", "-q", "master"], check=True)

            cfg = pmg.GateConfig(
                repo_root=repo,
                pr_number="46",
                head_sha=pr2,
                check_master_health=False,
                synthetic_merge=True,
                target_base_sha=b1,
                batch_head_shas=(pr1, pr2),
            )
            stdout_buf = io.StringIO()
            with contextlib.redirect_stdout(stdout_buf):
                rc = pmg.execute_gate(cfg, sleep_fn=lambda _: None, install_signals=False)

            self.assertEqual(rc, pmg.EXIT_CODE_CONFLICT)
            payload = json.loads(stdout_buf.getvalue())
            self.assertEqual(payload["conflicted_sha"], pr2)
            self.assertEqual(payload["conflicted_index"], 1)
            self.assertTrue(payload["conflicted_with_base"])
            self.assertEqual(payload["prior_merged_shas"], [pr1])

    def test_merge_tree_git_error_does_not_return_conflict_code_3(self) -> None:
        def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
            if args[:2] == ["git", "rev-parse"] and "--verify" in args:
                return _proc(0, HEAD_SHA)
            if "merge-tree" in args:
                return _proc(128, "", "fatal: bad object")
            raise AssertionError(f"unexpected cmd: {args}")

        cfg = pmg.GateConfig(
            repo_root=Path("/tmp/zen"),
            pr_number="47",
            head_sha=HEAD_SHA,
            check_master_health=False,
            synthetic_merge=True,
            target_base_sha=BASE_SHA,
        )
        with self.assertRaises(RuntimeError):
            pmg.execute_gate(cfg, run_cmd=fake_cmd, sleep_fn=lambda _: None, install_signals=False)

    def test_cli_env_parsing_and_invalid_sha_rejection(self) -> None:
        env = {
            "BATON_SYNTHETIC_MERGE": "1",
            "BATON_TARGET_BASE_SHA": BASE_SHA.upper(),
            "BATON_BATCH_HEAD_SHAS": f"{HEAD_SHA}, {MASTER_SHA}",
            "BATON_HEAD_SHA": HEAD_SHA,
            "BATON_PR_NUMBER": "50",
        }
        with mock.patch.dict(os.environ, env, clear=False):
            args = pmg.build_parser().parse_args([])
        self.assertTrue(args.synthetic_merge)
        self.assertEqual(args.target_base_sha.lower(), BASE_SHA)
        self.assertEqual(pmg._parse_batch_head_shas(args.batch_head_shas), (HEAD_SHA, MASTER_SHA))

        bad_cfg = pmg.GateConfig(
            repo_root=Path("/tmp/zen"),
            pr_number="50",
            head_sha=HEAD_SHA,
            check_master_health=False,
            synthetic_merge=True,
            target_base_sha="not-a-sha",
        )
        self.assertEqual(pmg.execute_gate(bad_cfg, sleep_fn=lambda _: None, install_signals=False), 1)

        bad_batch_cfg = pmg.GateConfig(
            repo_root=Path("/tmp/zen"),
            pr_number="50",
            head_sha="",
            check_master_health=False,
            batch_head_shas=(HEAD_SHA, "bad"),
        )
        self.assertEqual(pmg.execute_gate(bad_batch_cfg, sleep_fn=lambda _: None, install_signals=False), 1)

    def test_synthetic_commit_chain_is_deterministic_across_caller_git_env_and_reuses_run(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            b0 = self._init_repo(repo)
            b1 = self._commit_on(repo, b0, "master", {"agentflow/other.cc": "int other() { return 2; }\n"}, "master")
            pr1 = self._commit_on(repo, b0, "pr-1", {"agentflow/core.cc": "int core() { return 42; }\n"}, "pr1")
            subprocess.run(["git", "-C", str(repo), "checkout", "-q", "master"], check=True)

            cfg = pmg.GateConfig(
                repo_root=repo,
                pr_number="48",
                head_sha=pr1,
                check_master_health=False,
                synthetic_merge=True,
                target_base_sha=b1,
            )
            with mock.patch.dict(
                os.environ,
                {
                    "GIT_AUTHOR_NAME": "alice",
                    "GIT_AUTHOR_EMAIL": "alice@example.com",
                    "GIT_AUTHOR_DATE": "2020-01-01T00:00:00Z",
                    "GIT_COMMITTER_DATE": "2020-01-01T00:00:00Z",
                },
                clear=False,
            ):
                res1 = pmg.build_synthetic_merge_chain(cfg, batch_head_shas=(pr1,), run_cmd=pmg._default_run_cmd)

            with mock.patch.dict(
                os.environ,
                {
                    "GIT_AUTHOR_NAME": "bob",
                    "GIT_AUTHOR_EMAIL": "bob@example.com",
                    "GIT_AUTHOR_DATE": "2025-12-31T23:59:59Z",
                    "GIT_COMMITTER_DATE": "2025-12-31T23:59:59Z",
                },
                clear=False,
            ):
                res2 = pmg.build_synthetic_merge_chain(cfg, batch_head_shas=(pr1,), run_cmd=pmg._default_run_cmd)

            self.assertEqual(res1.final_commit_sha, res2.final_commit_sha)
            self.assertEqual(res1.final_tree_sha, res2.final_tree_sha)

            # Verify a subsequent execute_gate call reuses an existing passed run for the deterministic synthetic SHA.
            calls: list[list[str]] = []

            def reuse_cmd(args: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
                calls.append(args)
                if args[:2] == ["git", "push"]:
                    return _proc(0)
                if args[:2] == ["fj", "api"] and "actions/runs?limit=50" in args[2]:
                    return _proc(
                        0,
                        json.dumps(
                            {
                                "workflow_runs": [
                                    {
                                        "id": 2001,
                                        "index_in_repo": 201,
                                        "workflow_id": "quality.yml",
                                        "trigger_event": "workflow_dispatch",
                                        "title": f"quality · {res1.final_commit_sha} · all",
                                        "status": "success",
                                    }
                                ]
                            }
                        ),
                    )
                return pmg._default_run_cmd(
                    args,
                    cwd=kwargs.get("cwd"),
                    timeout=float(kwargs.get("timeout", 60.0)),
                    extra_env=kwargs.get("extra_env"),  # type: ignore[arg-type]
                )  # type: ignore[arg-type]

            stdout_buf = io.StringIO()
            with contextlib.redirect_stdout(stdout_buf):
                rc = pmg.execute_gate(cfg, run_cmd=reuse_cmd, sleep_fn=lambda _: None, install_signals=False)

            self.assertEqual(rc, 0)
            summary = json.loads(stdout_buf.getvalue())
            self.assertTrue(summary["workflow"]["reused"])
            self.assertFalse(any(c[:3] == ["fj", "workflow", "run"] for c in calls))


if __name__ == "__main__":
    unittest.main()
