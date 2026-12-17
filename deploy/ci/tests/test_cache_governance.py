"""Unit tests for deploy/ci/cache_governance.py."""

from __future__ import annotations

import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock

from deploy.ci import cache_governance as cg


class CacheGovernanceTest(unittest.TestCase):
    def test_cache_key_encodes_four_elements_and_changes_on_lockfile(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = Path(tmp) / "ws"
            ws.mkdir()
            (ws / ".bazelversion").write_text("8.4.2\n", encoding="utf-8")
            (ws / "MODULE.bazel.lock").write_text('{"v": 1}\n', encoding="utf-8")

            key1 = cg.compute_cache_key(ws, bazel_version="8.4.2", os_name="linux", arch="x86_64")
            self.assertTrue(key1.startswith("zen-linux-x86_64-bazel8.4.2-"))

            (ws / "MODULE.bazel.lock").write_text('{"v": 2}\n', encoding="utf-8")
            key2 = cg.compute_cache_key(ws, bazel_version="8.4.2", os_name="linux", arch="x86_64")
            self.assertNotEqual(key1, key2)

    def test_in_workspace_cache_dirs_are_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = Path(tmp) / "ws"
            scratch = Path(tmp) / "scratch"
            inside_repo = ws / "repo_cache"
            inside_disk = ws / "disk_cache"
            for d in (ws, scratch, inside_repo, inside_disk):
                d.mkdir(parents=True, exist_ok=True)

            with mock.patch.object(cg, "disk_usage_stats", return_value=(40, 50)):
                res = cg.evaluate_cache_and_watermark(
                    workspace=ws,
                    scratch=scratch,
                    bazel_version="8.4.2",
                    repo_cache_dir=str(inside_repo),
                    disk_cache_dir=str(inside_disk),
                )
            self.assertTrue(res["preflight_ok"])
            self.assertEqual(res["repository_cache"], "")
            self.assertEqual(res["disk_cache"], "")
            self.assertEqual(len(res["warnings"]), 2)

    def test_lru_pruning_evicts_oldest_files_first(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "cache"
            root.mkdir()
            old_f = root / "old.bin"
            mid_f = root / "mid.bin"
            new_f = root / "new.bin"
            for fp in (old_f, mid_f, new_f):
                fp.write_bytes(b"x" * 1000)
            os.utime(old_f, (1000, 1000))
            os.utime(mid_f, (2000, 2000))
            os.utime(new_f, (3000, 3000))

            removed, reclaimed = cg.prune_lru_cache(root, target_max_bytes=1500)
            self.assertEqual(removed, 2)
            self.assertEqual(reclaimed, 2000)
            self.assertFalse(old_f.exists())
            self.assertFalse(mid_f.exists())
            self.assertTrue(new_f.exists())

    def test_hard_watermark_disables_persistent_disk_cache_and_fails_when_free_low(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = Path(tmp) / "ws"
            scratch = Path(tmp) / "scratch"
            disk_cache = Path(tmp) / "disk_cache"
            for d in (ws, scratch, disk_cache):
                d.mkdir()

            # 85% used with ample free space (40 GiB): preflight passes with warning, disk cache disabled.
            with mock.patch.object(cg, "disk_usage_stats", return_value=(85, 40)):
                res_ample = cg.evaluate_cache_and_watermark(
                    workspace=ws,
                    scratch=scratch,
                    bazel_version="8.4.2",
                    disk_cache_dir=str(disk_cache),
                )
            self.assertTrue(res_ample["preflight_ok"])
            self.assertEqual(res_ample["disk_cache"], "")
            self.assertTrue(any("85%" in w for w in res_ample["warnings"]))

            # 85% used with critically low free space (8 GiB < 12 GiB): fails closed.
            with mock.patch.object(cg, "disk_usage_stats", return_value=(85, 8)):
                res_low = cg.evaluate_cache_and_watermark(
                    workspace=ws,
                    scratch=scratch,
                    bazel_version="8.4.2",
                    min_disk_gib=6,
                )
            self.assertFalse(res_low["preflight_ok"])
            self.assertIn("85%", res_low["fail_reason"])

    def test_separate_cache_pvc_watermark_triggers_prune_and_disable(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = Path(tmp) / "ws"
            scratch = Path(tmp) / "scratch"
            disk_cache = Path(tmp) / "disk_cache"
            for d in (ws, scratch, disk_cache):
                d.mkdir()

            def fake_stats(path: Path) -> tuple[int, int]:
                if path.resolve() == disk_cache.resolve():
                    return (90, 5)
                return (40, 50)

            with mock.patch.object(cg, "disk_usage_stats", side_effect=fake_stats):
                res = cg.evaluate_cache_and_watermark(
                    workspace=ws,
                    scratch=scratch,
                    bazel_version="8.4.2",
                    disk_cache_dir=str(disk_cache),
                )
            self.assertTrue(res["preflight_ok"])
            self.assertEqual(res["disk_cache"], "")
            self.assertTrue(any("cache=90%" in w for w in res["warnings"]))


if __name__ == "__main__":
    unittest.main()
