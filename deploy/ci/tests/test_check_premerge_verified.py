"""Unit tests for deploy/ci/check_premerge_verified.py."""

from __future__ import annotations

from pathlib import Path
import tempfile
import unittest
from unittest import mock

from deploy.ci import check_premerge_verified as cpv

SHA_A = "a" * 40
SHA_B = "b" * 40
TREE_1 = "1" * 40


class CheckPremergeVerifiedTest(unittest.TestCase):
    def test_verified_tree_ref_format(self) -> None:
        self.assertEqual(cpv.verified_tree_ref("ci", TREE_1), f"refs/ci-verified/ci/{TREE_1}")

    def test_non_push_or_non_master_never_short_circuits(self) -> None:
        res_dispatch = cpv.check_verified_tree(
            suite="ci",
            source_root=Path("."),
            event_name="workflow_dispatch",
            ref="refs/heads/master",
        )
        self.assertFalse(res_dispatch["premerge_verified"])

        res_branch = cpv.check_verified_tree(
            suite="ci",
            source_root=Path("."),
            event_name="push",
            ref="refs/heads/feat/test",
        )
        self.assertFalse(res_branch["premerge_verified"])

    def test_master_push_hits_verified_tree(self) -> None:
        with (
            mock.patch.object(cpv, "_git_rev_parse", side_effect=[SHA_A, TREE_1]),
            mock.patch.object(cpv, "_git_ls_remote_ref", return_value=SHA_B) as mock_ls,
        ):
            res = cpv.check_verified_tree(
                suite="ci",
                source_root=Path("/tmp/src"),
                event_name="push",
                ref="refs/heads/master",
            )
        self.assertTrue(res["premerge_verified"])
        self.assertEqual(res["tree_sha"], TREE_1)
        self.assertEqual(res["verified_commit"], SHA_B)
        mock_ls.assert_called_once_with(
            Path("/tmp/src"),
            f"refs/ci-verified/ci/{TREE_1}",
            remote="origin",
            env=None,
        )

    def test_master_push_miss_runs_normal_ci(self) -> None:
        with (
            mock.patch.object(cpv, "_git_rev_parse", side_effect=[SHA_A, TREE_1]),
            mock.patch.object(cpv, "_git_ls_remote_ref", return_value=""),
        ):
            res = cpv.check_verified_tree(
                suite="ci",
                source_root=Path("/tmp/src"),
                event_name="push",
                ref="refs/heads/master",
            )
        self.assertFalse(res["premerge_verified"])
        self.assertEqual(res["tree_sha"], TREE_1)

    def test_cli_writes_output_and_skip_log_on_hit(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            gh_out = Path(tmp) / "out.txt"
            skip_log = Path(tmp) / "ci.log"
            with (
                mock.patch.object(cpv, "_git_rev_parse", side_effect=[SHA_A, TREE_1]),
                mock.patch.object(cpv, "_git_ls_remote_ref", return_value=SHA_B),
            ):
                rc = cpv.main(
                    [
                        "--suite",
                        "ci",
                        "--source",
                        tmp,
                        "--event-name",
                        "push",
                        "--ref",
                        "refs/heads/master",
                        "--github-output",
                        str(gh_out),
                        "--skip-log",
                        str(skip_log),
                    ]
                )
            self.assertEqual(rc, 0)
            self.assertIn("premerge_verified=true\n", gh_out.read_text(encoding="utf-8"))
            log_text = skip_log.read_text(encoding="utf-8")
            self.assertIn(f"tree_sha={TREE_1}", log_text)
            self.assertIn(f"verified_commit={SHA_B}", log_text)

    def test_unsupported_suite_raises(self) -> None:
        with self.assertRaises(ValueError):
            cpv.check_verified_tree(
                suite="unknown",
                source_root=Path("."),
                event_name="push",
                ref="refs/heads/master",
            )


if __name__ == "__main__":
    unittest.main()
