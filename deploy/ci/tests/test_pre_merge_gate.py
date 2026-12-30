"""Unit tests for deploy/ci/pre_merge_gate.py."""

from __future__ import annotations

import json
from pathlib import Path
import subprocess
import tempfile
import unittest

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


if __name__ == "__main__":
    unittest.main()
