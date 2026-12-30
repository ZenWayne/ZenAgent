"""Unit tests for deploy/ci/bazel_target_selector.py."""

from __future__ import annotations

import json
from pathlib import Path
import subprocess
import tempfile
import unittest

from deploy.ci import bazel_target_selector as bts

BASE_SHA = "a" * 40


def _proc(rc: int = 0, stdout: str = "", stderr: str = "") -> subprocess.CompletedProcess[str]:
    return subprocess.CompletedProcess(args=[], returncode=rc, stdout=stdout, stderr=stderr)


class BazelTargetSelectorTest(unittest.TestCase):
    def _make_workspace(self, tmp: str) -> Path:
        ws = Path(tmp) / "ws"
        (ws / "agentflow" / "core").mkdir(parents=True)
        (ws / "agentflow" / "core" / "BUILD.bazel").write_text("# pkg\n", encoding="utf-8")
        (ws / "agentflow" / "core" / "cancel.cc").write_text("// src\n", encoding="utf-8")
        (ws / "tests" / "unit" / "core").mkdir(parents=True)
        (ws / "tests" / "unit" / "core" / "BUILD.bazel").write_text("# test pkg\n", encoding="utf-8")
        (ws / "tests" / "unit" / "core" / "cancel_test.cc").write_text("// test\n", encoding="utf-8")
        return ws

    def test_full_mode_returns_default_targets_without_fallback(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = self._make_workspace(tmp)
            res = bts.select_targets(
                workspace=ws,
                base_sha=BASE_SHA,
                mode="full",
                scope="all",
                bazel_cmd=["bazel"],
                run_cmd=lambda *_, **__: self.fail("should not invoke subprocess in full mode"),
            )
            self.assertEqual(res.effective_mode, "full")
            self.assertFalse(res.fallback)
            self.assertEqual(res.build_targets, ("//agentflow/...",))
            self.assertEqual(res.test_targets, ("//tests/unit/...",))

    def test_scoped_mode_falls_back_when_base_missing_or_zero(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = self._make_workspace(tmp)
            for bad in ("", "0" * 40, "short"):
                res = bts.select_targets(
                    workspace=ws,
                    base_sha=bad,
                    mode="scoped",
                    scope="all",
                    bazel_cmd=["bazel"],
                )
                self.assertEqual(res.effective_mode, "full")
                self.assertTrue(res.fallback)

    def test_scoped_mode_falls_back_on_global_config_or_bzl_change(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = self._make_workspace(tmp)
            for global_path in (
                "MODULE.bazel",
                "WORKSPACE.bazel",
                ".bazelrc",
                "bazel/defs.bzl",
                "deploy/ci/checks.sh",
                ".forgejo/workflows/quality.yml",
                "agentflow/custom.bzl",
            ):
                def fake_cmd(args: list[str], *, p: str = global_path, **_: object) -> subprocess.CompletedProcess[str]:
                    if "rev-parse" in args:
                        return _proc(0, BASE_SHA)
                    if "diff" in args:
                        return _proc(0, f"{p}\nagentflow/core/cancel.cc\n")
                    raise AssertionError(f"unexpected cmd: {args}")

                res = bts.select_targets(
                    workspace=ws,
                    base_sha=BASE_SHA,
                    mode="scoped",
                    scope="all",
                    bazel_cmd=["bazel"],
                    run_cmd=fake_cmd,
                )
                self.assertEqual(res.effective_mode, "full", global_path)
                self.assertTrue(res.fallback, global_path)
                self.assertIn("global", res.fallback_reason, global_path)

    def test_scoped_mode_selects_rdeps_and_filters_non_business_files(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = self._make_workspace(tmp)
            queries: list[str] = []

            def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
                if "rev-parse" in args:
                    return _proc(0, BASE_SHA)
                if "diff" in args:
                    return _proc(0, "docs/ci/README.md\nagentflow/core/cancel.cc\n")
                if "query" in args:
                    expr = args[-1]
                    queries.append(expr)
                    if "//agentflow/..." in expr:
                        return _proc(0, "//agentflow/core:cancel\n//agentflow/core:runtime\n")
                    if "//tests/unit/..." in expr:
                        return _proc(0, "//tests/unit/core:cancel_test\n")
                raise AssertionError(f"unexpected cmd: {args}")

            res = bts.select_targets(
                workspace=ws,
                base_sha=BASE_SHA,
                mode="scoped",
                scope="all",
                bazel_cmd=["bazel", "--nosystem_rc"],
                repo_cache="/ci-coordination/bazel-repo-cache",
                run_cmd=fake_cmd,
            )
            self.assertEqual(res.effective_mode, "scoped")
            self.assertFalse(res.fallback)
            self.assertEqual(res.mapped_labels, ("//agentflow/core:cancel.cc",))
            self.assertEqual(res.build_targets, ("//agentflow/core:cancel", "//agentflow/core:runtime"))
            self.assertEqual(res.test_targets, ("//tests/unit/core:cancel_test",))
            self.assertEqual(len(queries), 2)
            self.assertIn('"//agentflow/core:cancel.cc"', queries[0])

    def test_scoped_mode_test_only_change_succeeds_with_empty_build_targets(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = self._make_workspace(tmp)

            def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
                if "rev-parse" in args:
                    return _proc(0, BASE_SHA)
                if "diff" in args:
                    return _proc(0, "tests/unit/core/cancel_test.cc\n")
                if "query" in args:
                    expr = args[-1]
                    if "//agentflow/..." in expr:
                        return _proc(0, "")
                    if "//tests/unit/..." in expr:
                        return _proc(0, "//tests/unit/core:cancel_test\n")
                raise AssertionError(f"unexpected cmd: {args}")

            res = bts.select_targets(
                workspace=ws,
                base_sha=BASE_SHA,
                mode="scoped",
                scope="all",
                bazel_cmd=["bazel"],
                run_cmd=fake_cmd,
            )
            self.assertEqual(res.effective_mode, "scoped")
            self.assertFalse(res.fallback)
            self.assertEqual(res.build_targets, ())
            self.assertEqual(res.test_targets, ("//tests/unit/core:cancel_test",))

    def test_scoped_mode_falls_back_when_test_rdeps_empty(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = self._make_workspace(tmp)

            def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
                if "rev-parse" in args:
                    return _proc(0, BASE_SHA)
                if "diff" in args:
                    return _proc(0, "agentflow/core/cancel.cc\n")
                if "query" in args:
                    expr = args[-1]
                    if "//agentflow/..." in expr:
                        return _proc(0, "//agentflow/core:cancel\n")
                    return _proc(0, "")
                raise AssertionError(f"unexpected cmd: {args}")

            res = bts.select_targets(
                workspace=ws,
                base_sha=BASE_SHA,
                mode="scoped",
                scope="all",
                bazel_cmd=["bazel"],
                run_cmd=fake_cmd,
            )
            self.assertEqual(res.effective_mode, "full")
            self.assertTrue(res.fallback)
            self.assertIn("zero //tests/unit/...", res.fallback_reason)

    def test_scoped_mode_deleted_file_expands_to_package_all(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = self._make_workspace(tmp)
            label = bts.map_path_to_bazel_label(ws, "agentflow/core/removed.cc")
            self.assertEqual(label, "//agentflow/core:all")

    def test_scoped_mode_query_timeout_falls_back(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = self._make_workspace(tmp)

            def fake_cmd(args: list[str], **_: object) -> subprocess.CompletedProcess[str]:
                if "rev-parse" in args:
                    return _proc(0, BASE_SHA)
                if "diff" in args:
                    return _proc(0, "agentflow/core/cancel.cc\n")
                if "query" in args:
                    raise subprocess.TimeoutExpired(cmd=args, timeout=10.0)
                raise AssertionError(f"unexpected cmd: {args}")

            res = bts.select_targets(
                workspace=ws,
                base_sha=BASE_SHA,
                mode="scoped",
                scope="all",
                bazel_cmd=["bazel"],
                run_cmd=fake_cmd,
            )
            self.assertEqual(res.effective_mode, "full")
            self.assertTrue(res.fallback)
            self.assertIn("timed out", res.fallback_reason)

    def test_cli_writes_output_json(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = self._make_workspace(tmp)
            out = Path(tmp) / "target-selection.json"
            rc = bts.main(["--workspace", str(ws), "--mode", "full", "--scope", "all", "--output", str(out)])
            self.assertEqual(rc, 0)
            data = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(data["effective_mode"], "full")
            self.assertEqual(data["build_targets"], ["//agentflow/..."])
            self.assertEqual(data["test_targets"], ["//tests/unit/..."])


if __name__ == "__main__":
    unittest.main()
