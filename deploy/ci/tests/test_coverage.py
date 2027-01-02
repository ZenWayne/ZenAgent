"""Unit tests for dual-track coverage scripts (coverage_diff, coverage_pr_comment, coverage_nightly)."""

from __future__ import annotations

import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock

from deploy.ci import coverage_diff as cd
from deploy.ci import coverage_nightly as cn
from deploy.ci import coverage_pr_comment as cpc


SAMPLE_LCOV = """\
TN:
SF:agentflow/core/runtime.cc
FN:10,agentflow::Runtime::Start()
FN:12,agentflow::Runtime::Stop(int, int)
FNDA:2,agentflow::Runtime::Start()
FNDA:0,agentflow::Runtime::Stop(int, int)
DA:10,2
DA:11,0
DA:12,1
DA:13,0
end_of_record
SF:agentflow/inference/backend.cc
FN:20,agentflow::Backend::Infer()
FNDA:3,agentflow::Backend::Infer()
DA:20,1
DA:21,1
end_of_record
SF:tests/unit/core/runtime_test.cc
FN:5,RuntimeTest_Basic
FNDA:1,RuntimeTest_Basic
DA:5,1
end_of_record
"""


class CoverageDiffTest(unittest.TestCase):
    def test_normalize_lcov_path_sandbox_prefixes(self) -> None:
        self.assertEqual(
            cd.normalize_lcov_path("/proc/self/cwd/agentflow/core/runtime.cc"),
            "agentflow/core/runtime.cc",
        )
        self.assertEqual(
            cd.normalize_lcov_path("/proc/self/cwd/./agentflow/core/runtime.cc"),
            "agentflow/core/runtime.cc",
        )
        self.assertEqual(
            cd.normalize_lcov_path(
                "/workspace/.ci/bazel-root/deadbeef/execroot/_main/agentflow/core/runtime.cc"
            ),
            "agentflow/core/runtime.cc",
        )
        self.assertEqual(
            cd.normalize_lcov_path(
                "/root/.cache/bazel/_bazel_root/1234/execroot/zenagent/agentflow/inference/backend.cc"
            ),
            "agentflow/inference/backend.cc",
        )
        self.assertEqual(
            cd.normalize_lcov_path("agentflow/execroot/foo/bar.cc"),
            "agentflow/execroot/foo/bar.cc",
        )

    def test_parse_lcov_and_compute_diff_coverage(self) -> None:
        lcov = cd.parse_lcov_text(SAMPLE_LCOV)
        self.assertIn("agentflow/core/runtime.cc", lcov)
        self.assertEqual(lcov["agentflow/core/runtime.cc"][10], 2)
        self.assertEqual(lcov["agentflow/core/runtime.cc"][11], 0)

        diff = (
            "diff --git a/agentflow/core/runtime.cc b/agentflow/core/runtime.cc\n"
            "+++ b/agentflow/core/runtime.cc\n"
            "@@ -10,0 +10,4 @@\n"
            "+++ b/tests/unit/core/runtime_test.cc\n"
            "@@ -5,0 +5,1 @@\n"
        )
        added = cd.parse_diff_added_lines(diff)
        summary = cd.compute_diff_coverage(added, lcov, threshold=70.0)
        # Only business C++ file counted (4 lines, 2 covered => 50.0%)
        self.assertEqual(summary["executable_lines"], 4)
        self.assertEqual(summary["covered_lines"], 2)
        self.assertEqual(summary["coverage_pct"], 50.0)
        self.assertFalse(summary["passed"])
        self.assertEqual(summary["files"][0]["uncovered_ranges"], ["11", "13"])

    def test_cli_warn_vs_enforce(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            repo.mkdir()
            subprocess.run(["git", "init", "-q", str(repo)], check=True)
            subprocess.run(["git", "-C", str(repo), "config", "user.email", "ci@test.local"], check=True)
            subprocess.run(["git", "-C", str(repo), "config", "user.name", "CI"], check=True)

            target = repo / "agentflow/core/runtime.cc"
            target.parent.mkdir(parents=True)
            target.write_text("// init\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(repo), "add", "."], check=True)
            subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "init"], check=True)
            base_sha = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()

            target.write_text("\n".join(f"int x{i} = {i};" for i in range(1, 15)) + "\n", encoding="utf-8")
            subprocess.run(["git", "-C", str(repo), "add", "."], check=True)
            subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "change"], check=True)

            lcov_path = Path(tmp) / "cov.lcov"
            lcov_path.write_text(SAMPLE_LCOV, encoding="utf-8")
            out_json = Path(tmp) / "summary.json"
            out_md = Path(tmp) / "summary.md"

            rc_warn = cd.main(
                [
                    "--repo-root",
                    str(repo),
                    "--base-ref",
                    base_sha,
                    "--lcov",
                    str(lcov_path),
                    "--mode",
                    "warn",
                    "--threshold",
                    "70",
                    "--summary-json",
                    str(out_json),
                    "--summary-md",
                    str(out_md),
                ]
            )
            self.assertEqual(rc_warn, 0)
            self.assertIn("<!-- zen-coverage-report -->", out_md.read_text(encoding="utf-8"))
            self.assertEqual(json.loads(out_json.read_text(encoding="utf-8"))["coverage_pct"], 50.0)

            rc_enforce = cd.main(
                [
                    "--repo-root",
                    str(repo),
                    "--base-ref",
                    base_sha,
                    "--lcov",
                    str(lcov_path),
                    "--mode",
                    "enforce",
                    "--threshold",
                    "70",
                ]
            )
            self.assertEqual(rc_enforce, 1)


class CoveragePrCommentTest(unittest.TestCase):
    def test_sanitize_markdown_redacts_secrets_and_ensures_marker(self) -> None:
        cleaned = cpc.sanitize_markdown("token=ghp_supersecret123\nok")
        self.assertIn(cpc.MARKER, cleaned)
        self.assertNotIn("ghp_supersecret123", cleaned)
        self.assertIn("[REDACTED]", cleaned)


class CoverageNightlyTest(unittest.TestCase):
    def test_aggregate_and_regression_detection(self) -> None:
        lcov = cd.parse_lcov_text(SAMPLE_LCOV)
        funcs = cd.parse_lcov_functions_text(SAMPLE_LCOV)
        agg = cn.aggregate_lcov_coverage(lcov, lcov_functions=funcs)
        # 6 executable business lines (4 in core + 2 in inference), 4 covered => 66.67%
        self.assertEqual(agg["executable_lines"], 6)
        self.assertEqual(agg["covered_lines"], 4)
        self.assertEqual(agg["coverage_pct"], 66.67)
        # 3 executable business functions (2 in core + 1 in inference), 2 covered => 66.67%
        self.assertEqual(agg["executable_functions"], 3)
        self.assertEqual(agg["covered_functions"], 2)
        self.assertEqual(agg["function_coverage_pct"], 66.67)
        self.assertEqual(agg["modules"]["agentflow/core"]["coverage_pct"], 50.0)
        self.assertEqual(agg["modules"]["agentflow/core"]["function_coverage_pct"], 50.0)
        self.assertEqual(agg["modules"]["agentflow/inference"]["coverage_pct"], 100.0)
        self.assertEqual(agg["modules"]["agentflow/inference"]["function_coverage_pct"], 100.0)
        # Function names containing commas (C++ parameter lists / templates) are preserved intact.
        self.assertIn("agentflow::Runtime::Stop(int, int)", funcs["agentflow/core/runtime.cc"])

        baseline = {
            "coverage_pct": 70.0,
            "modules": {
                "agentflow/core": {"coverage_pct": 55.0},
                "agentflow/inference": {"coverage_pct": 100.0},
            },
        }
        regs = cn.detect_regressions(agg, baseline, threshold_pct=1.0)
        scopes = {r["scope"] for r in regs}
        self.assertEqual(scopes, {"overall", "agentflow/core"})

        md = cn.render_summary_md(
            {
                "timestamp": "2027-01-02T00:00:00Z",
                "sha": "0123456789abcdef",
                "branch": "master",
                "run_url": "http://100.121.231.24:3001/wayne/zenagent/actions/runs/1",
                **agg,
            },
            regs,
        )
        self.assertIn("Overall Function Coverage: **66.67%** (`2/3`)", md)
        self.assertIn("| `agentflow/core` | 2/4 | 50.00% | 1/2 | 50.00% |", md)

    def test_parse_lcov_functions_supports_lcov2_and_duplicate_sf_blocks(self) -> None:
        lcov2_text = (
            "TN:\n"
            "SF:agentflow/core/runtime.cc\n"
            "FN:10,25,agentflow::Runtime::Start()\n"
            "FN:30,45,agentflow::Runtime::Stop(int, int)\n"
            "FN:50,60,agentflow::Runtime::Unused()\n"
            "FN:bad,ignored()\n"
            "FN:70,\n"
            "FN:80,90,\n"
            "FNDA:2,agentflow::Runtime::Start()\n"
            "FNDA:0,agentflow::Runtime::Stop(int, int)\n"
            "end_of_record\n"
            "SF:agentflow/core/runtime.cc\n"
            "FN:10,25,agentflow::Runtime::Start()\n"
            "FNDA:0,agentflow::Runtime::Start()\n"
            "FNDA:4,agentflow::Runtime::Stop(int, int)\n"
            "end_of_record\n"
        )
        funcs = cd.parse_lcov_functions_text(lcov2_text)
        self.assertEqual(
            funcs["agentflow/core/runtime.cc"],
            {
                "agentflow::Runtime::Start()": 2,
                "agentflow::Runtime::Stop(int, int)": 4,
                "agentflow::Runtime::Unused()": 0,
            },
        )
        agg = cn.aggregate_lcov_coverage(
            {"agentflow/core/runtime.cc": {10: 2, 30: 4}},
            lcov_functions=funcs,
        )
        self.assertEqual(agg["executable_functions"], 3)
        self.assertEqual(agg["covered_functions"], 2)
        self.assertEqual(agg["function_coverage_pct"], 66.67)

    def test_render_summary_md_backward_compatible_without_function_fields(self) -> None:
        legacy_entry = {
            "timestamp": "2027-01-01T00:00:00Z",
            "sha": "abcdef0123456789",
            "branch": "master",
            "run_url": "",
            "covered_lines": 10,
            "executable_lines": 20,
            "coverage_pct": 50.0,
            "modules": {
                "agentflow/core": {
                    "covered_lines": 10,
                    "executable_lines": 20,
                    "coverage_pct": 50.0,
                }
            },
        }
        md = cn.render_summary_md(legacy_entry, [])
        self.assertIn("Overall Function Coverage: `n/a`", md)
        self.assertIn("| Module | Covered / Executable | Coverage |", md)
        self.assertIn("| `agentflow/core` | 10/20 | 50.00% |", md)

    def test_push_history_entry_and_regression_alert_e2e(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            bare_remote = tmp_path / "remote.git"
            repo = tmp_path / "repo"
            subprocess.run(["git", "init", "--bare", "-q", str(bare_remote)], check=True)
            subprocess.run(["git", "init", "-q", str(repo)], check=True)
            subprocess.run(["git", "-C", str(repo), "remote", "add", "origin", str(bare_remote)], check=True)

            lcov_high = tmp_path / "high.lcov"
            lcov_high.write_text(
                "TN:\nSF:agentflow/core/runtime.cc\nFN:1,f()\nFNDA:1,f()\nDA:1,1\nDA:2,1\nend_of_record\n",
                encoding="utf-8",
            )
            rc1 = cn.main(
                [
                    "--repo-root",
                    str(repo),
                    "--lcov",
                    str(lcov_high),
                    "--sha",
                    "1111111111111111",
                    "--push-history",
                    "--summary-json",
                    str(tmp_path / "s1.json"),
                ]
            )
            self.assertEqual(rc1, 0)

            lcov_low = tmp_path / "low.lcov"
            lcov_low.write_text(
                "TN:\nSF:agentflow/core/runtime.cc\nFN:1,f()\nFNDA:0,f()\nDA:1,1\nDA:2,0\nend_of_record\n",
                encoding="utf-8",
            )
            alert_md = tmp_path / "alert.md"
            with (
                mock.patch.dict(
                    "os.environ",
                    {"FEISHU_COVERAGE_WEBHOOK_URL": "https://open.feishu.cn/open-apis/bot/v2/hook/test"},
                    clear=False,
                ),
                mock.patch.object(cn, "send_feishu_alert") as alert_mock,
            ):
                rc2 = cn.main(
                    [
                        "--repo-root",
                        str(repo),
                        "--lcov",
                        str(lcov_low),
                        "--sha",
                        "2222222222222222",
                        "--push-history",
                        "--send-alert",
                        "--regression-threshold",
                        "1.0",
                        "--alert-md",
                        str(alert_md),
                    ]
                )
            self.assertEqual(rc2, 0)
            self.assertTrue(alert_md.is_file())
            self.assertIn("Regressions Detected", alert_md.read_text(encoding="utf-8"))
            alert_mock.assert_called_once()

            raw_history = subprocess.check_output(
                ["git", "--git-dir", str(bare_remote), "show", "refs/heads/coverage-history:coverage-history.jsonl"],
                text=True,
            )
            records = [json.loads(line) for line in raw_history.splitlines() if line.strip()]
            self.assertEqual([r["sha"] for r in records], ["1111111111111111", "2222222222222222"])
            self.assertEqual(records[0]["coverage_pct"], 100.0)
            self.assertEqual(records[1]["coverage_pct"], 50.0)

    def test_nightly_workflow_schedule_and_k3s_cpp_contract(self) -> None:
        wf_path = Path(__file__).resolve().parents[3] / ".forgejo/workflows/nightly-coverage.yml"
        text = wf_path.read_text(encoding="utf-8")
        self.assertRegex(text, r"(?m)^  schedule:\s*$")
        self.assertRegex(text, r"(?m)^    - cron: '0 19 \* \* \*'\s*$")
        self.assertIn("runs-on: ${{ inputs.runner || 'k3s-cpp' }}", text)
        self.assertIn("results/remote-cache-status.json", text)

    def test_cli_fail_closed_on_zero_executable_lines(self) -> None:
        empty_business_lcov = (
            "TN:\n"
            "SF:tests/unit/core/runtime_test.cc\n"
            "DA:5,1\n"
            "end_of_record\n"
        )
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            lcov_path = tmp_path / "empty.lcov"
            lcov_path.write_text(empty_business_lcov, encoding="utf-8")
            out_json = tmp_path / "summary.json"
            out_md = tmp_path / "summary.md"

            with mock.patch.object(cn, "push_history_entry") as push_mock:
                rc = cn.main(
                    [
                        "--repo-root",
                        str(tmp_path),
                        "--lcov",
                        str(lcov_path),
                        "--sha",
                        "0123456789abcdef",
                        "--push-history",
                        "--summary-json",
                        str(out_json),
                        "--summary-md",
                        str(out_md),
                    ]
                )
            self.assertEqual(rc, 1)
            push_mock.assert_not_called()
            summary = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(summary["executable_lines"], 0)
            self.assertTrue(out_md.is_file())

            with mock.patch.object(cn, "push_history_entry", return_value=None) as push_mock:
                rc_allow = cn.main(
                    [
                        "--repo-root",
                        str(tmp_path),
                        "--lcov",
                        str(lcov_path),
                        "--sha",
                        "0123456789abcdef",
                        "--allow-empty",
                    ]
                )
            self.assertEqual(rc_allow, 0)
            push_mock.assert_not_called()


if __name__ == "__main__":
    unittest.main()
