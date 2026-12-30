"""Unit tests for deploy/ci/change_classifier.py."""

from __future__ import annotations

import json
from pathlib import Path
import subprocess
import tempfile
import unittest

from deploy.ci import change_classifier as cc


class ChangeClassifierTest(unittest.TestCase):
    def test_pure_non_business_short_circuits(self) -> None:
        res = cc.classify_changes(
            [
                "docs/ci/README.md",
                "design/spec.md",
                "AGENTS.md",
                ".github/workflows/sync-master-to-forgejo.yml",
                ".baton/workflow.yaml",
                "scripts/wf",
                "NOTES.md",
            ],
            event_name="push",
        )
        self.assertTrue(res.skip_all)
        self.assertTrue(res.to_dict()["skip_quality"])
        self.assertFalse(res.run_verify)
        self.assertEqual(res.domains, ())
        self.assertEqual(res.domains_env_value, "none")
        self.assertFalse(res.fallback)

    def test_cpp_changes_trigger_verify(self) -> None:
        res = cc.classify_changes(["agentflow/core/runtime.cc", "docs/ci/README.md"], event_name="push")
        self.assertFalse(res.skip_all)
        self.assertTrue(res.run_verify)
        self.assertEqual(res.domains, ("cpp",))
        self.assertEqual(res.domains_env_value, "cpp")

    def test_build_input_ci_file_triggers_full(self) -> None:
        for path in (
            ".forgejo/workflows/quality.yml",
            "deploy/ci/Containerfile.lite",
            "deploy/ci/checks.sh",
            "deploy/ci/bazel-ci-config.json",
            "deploy/ci/bazel_remote_cache.py",
            "deploy/ci/bazel_target_selector.py",
            "deploy/ci/Containerfile",
            "deploy/ci/reproduce.py",
            "deploy/ci/reproduce.sh",
            "deploy/ci/verify-results.py",
            "deploy/ci/change_classifier.py",
            "deploy/ci/check_premerge_verified.py",
            "deploy/ci/cache_governance.py",
            "deploy/ci/doc_checks.py",
        ):
            res = cc.classify_changes([path], event_name="push")
            self.assertFalse(res.skip_all, path)
            self.assertTrue(res.run_verify, path)
            self.assertEqual(res.domains, ("ci_contract", "cpp"), path)
            self.assertFalse(res.fallback, path)

    def test_ci_helper_script_runs_quality_only(self) -> None:
        res = cc.classify_changes(
            [
                "deploy/ci/report_ci_issue.py",
                "deploy/ci/tests/test_report_ci_issue.py",
                "scripts/ops/pre-merge-gate.sh",
            ],
            event_name="push",
        )
        self.assertFalse(res.skip_all)
        self.assertFalse(res.run_verify)
        self.assertEqual(res.domains, ("ci_contract",))
        self.assertEqual(res.domains_env_value, "ci_contract")

    def test_unknown_path_falls_back_conservatively(self) -> None:
        res = cc.classify_changes(["docs/ci/README.md", "mystery/new_tool.rs"], event_name="push")
        self.assertFalse(res.skip_all)
        self.assertTrue(res.run_verify)
        self.assertTrue(res.fallback)
        self.assertEqual(res.domains, cc.ALL_DOMAINS)
        self.assertEqual(res.unknown_paths, ("mystery/new_tool.rs",))

    def test_workflow_dispatch_conservative_vs_scoped(self) -> None:
        conservative = cc.classify_changes(
            ["docs/ci/README.md"],
            event_name="workflow_dispatch",
            allow_dispatch_classification=False,
        )
        self.assertFalse(conservative.skip_all)
        self.assertTrue(conservative.run_verify)
        self.assertTrue(conservative.fallback)

        scoped = cc.classify_changes(
            ["docs/ci/README.md"],
            event_name="workflow_dispatch",
            allow_dispatch_classification=True,
        )
        self.assertTrue(scoped.skip_all)
        self.assertFalse(scoped.run_verify)
        self.assertFalse(scoped.fallback)

    def test_force_push_and_missing_base_fallback(self) -> None:
        forced = cc.classify_changes(["docs/ci/README.md"], event_name="push", forced=True)
        self.assertFalse(forced.skip_all)
        self.assertTrue(forced.run_verify)
        self.assertTrue(forced.fallback)

        missing = cc.classify_changes(None, event_name="push")
        self.assertFalse(missing.skip_all)
        self.assertTrue(missing.run_verify)
        self.assertTrue(missing.fallback)

    def test_empty_diff_fails_closed_to_full_ci(self) -> None:
        res = cc.classify_changes([], event_name="push")
        self.assertFalse(res.skip_all)
        self.assertTrue(res.run_verify)
        self.assertTrue(res.fallback)
        self.assertEqual(res.domains, cc.ALL_DOMAINS)

    def test_cli_with_real_git_repo_writes_outputs_and_skip_log(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            repo.mkdir()
            subprocess.run(["git", "init", "-q", str(repo)], check=True)
            subprocess.run(["git", "-C", str(repo), "config", "user.email", "ci@test.local"], check=True)
            subprocess.run(["git", "-C", str(repo), "config", "user.name", "CI"], check=True)

            (repo / "README.md").write_text("v1\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(repo), "add", "README.md"], check=True)
            subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "init"], check=True)
            base_sha = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()

            (repo / "README.md").write_text("v2\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(repo), "add", "README.md"], check=True)
            subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "docs"], check=True)

            gh_out = Path(tmp) / "gh_output.txt"
            skip_log = Path(tmp) / "ci.log"
            rc = cc.main(
                [
                    "--source",
                    str(repo),
                    "--base-sha",
                    base_sha,
                    "--event-name",
                    "workflow_dispatch",
                    "--allow-dispatch-classification",
                    "true",
                    "--github-output",
                    str(gh_out),
                    "--skip-log",
                    str(skip_log),
                ]
            )
            self.assertEqual(rc, 0)
            out_text = gh_out.read_text(encoding="utf-8")
            self.assertIn("skip_all=true\n", out_text)
            self.assertIn("skip_quality=true\n", out_text)
            self.assertIn("run_verify=false\n", out_text)
            self.assertIn("domains=none\n", out_text)
            log_text = skip_log.read_text(encoding="utf-8")
            self.assertIn("README.md", log_text)
            self.assertIn(f"base_sha={base_sha}", log_text)

    def test_detect_changed_files_rejects_zero_sha(self) -> None:
        self.assertIsNone(cc.detect_changed_files(Path("."), cc.ZERO_SHA))
        self.assertIsNone(cc.detect_changed_files(Path("."), "not-a-sha"))


if __name__ == "__main__":
    unittest.main()
