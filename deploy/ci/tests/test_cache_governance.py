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

    def test_in_workspace_or_symlinked_repo_cache_rejected_and_disk_cache_retired(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = Path(tmp) / "ws"
            scratch = Path(tmp) / "scratch"
            inside_repo = ws / "repo_cache"
            outside_disk = Path(tmp) / "legacy_disk_cache"
            for d in (ws, scratch, inside_repo, outside_disk):
                d.mkdir(parents=True, exist_ok=True)

            with mock.patch.object(cg, "disk_usage_stats", return_value=(40, 50)):
                res = cg.evaluate_cache_and_watermark(
                    workspace=ws,
                    scratch=scratch,
                    bazel_version="8.4.2",
                    repo_cache_dir=str(inside_repo),
                    disk_cache_dir=str(outside_disk),
                )
            self.assertTrue(res["preflight_ok"])
            self.assertEqual(res["repository_cache"], "")
            self.assertEqual(res["disk_cache"], "")
            self.assertTrue(any("retired" in w for w in res["warnings"]))
            self.assertTrue(any("CI_BAZEL_REPO_CACHE_DIR" in w for w in res["warnings"]))

    def test_repo_cache_auto_created_and_lru_pruned_at_warn_watermark(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = Path(tmp) / "ws"
            scratch = Path(tmp) / "scratch"
            repo_cache = Path(tmp) / "mount" / "bazel-repo-cache"
            ws.mkdir()
            scratch.mkdir()

            with mock.patch.object(cg, "disk_usage_stats", return_value=(86, 32)):
                res_init = cg.evaluate_cache_and_watermark(
                    workspace=ws,
                    scratch=scratch,
                    bazel_version="8.4.2",
                    repo_cache_dir=str(repo_cache),
                    repo_cache_max_mib=2,
                )
            self.assertTrue(res_init["preflight_ok"])
            self.assertEqual(res_init["repository_cache"], str(repo_cache.resolve()))
            self.assertEqual(res_init["disk_cache"], "")

            old_f = repo_cache / "old.tar.gz"
            new_f = repo_cache / "new.tar.gz"
            old_f.write_bytes(b"a" * (800 * 1024))
            new_f.write_bytes(b"b" * (800 * 1024))
            os.utime(old_f, (1000, 1000))
            os.utime(new_f, (2000, 2000))

            # At 86% >= 80% warn_percent with floor disabled, 2 MiB quota halves to 1 MiB -> old_f evicted.
            with mock.patch.object(cg, "disk_usage_stats", return_value=(86, 32)):
                res_pruned = cg.evaluate_cache_and_watermark(
                    workspace=ws,
                    scratch=scratch,
                    bazel_version="8.4.2",
                    repo_cache_dir=str(repo_cache),
                    repo_cache_max_mib=2,
                    repo_cache_warn_floor_mib=0,
                )
            self.assertEqual(res_pruned["pruned_files"], 1)
            self.assertFalse(old_f.exists())
            self.assertTrue(new_f.exists())

    def test_warn_watermark_preserves_active_working_set_floor(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = Path(tmp) / "ws"
            scratch = Path(tmp) / "scratch"
            repo_cache = Path(tmp) / "mount" / "bazel-repo-cache"
            ws.mkdir()
            scratch.mkdir()
            repo_cache.mkdir(parents=True)

            recorded_targets: list[int] = []

            def fake_prune(cache_root: Path, target_max_bytes: int) -> tuple[int, int]:
                recorded_targets.append(target_max_bytes)
                return 0, 0

            with (
                mock.patch.object(cg, "disk_usage_stats", return_value=(83, 32)),
                mock.patch.object(cg, "prune_lru_cache", side_effect=fake_prune),
            ):
                res_3072 = cg.evaluate_cache_and_watermark(
                    workspace=ws,
                    scratch=scratch,
                    bazel_version="8.4.2",
                    repo_cache_dir=str(repo_cache),
                    repo_cache_max_mib=3072,
                )
                res_2048 = cg.evaluate_cache_and_watermark(
                    workspace=ws,
                    scratch=scratch,
                    bazel_version="8.4.2",
                    repo_cache_dir=str(repo_cache),
                    repo_cache_max_mib=2048,
                )

            self.assertTrue(res_3072["preflight_ok"])
            self.assertTrue(res_2048["preflight_ok"])
            expected_floor = 1792 * 1024 * 1024
            self.assertEqual(recorded_targets, [expected_floor, expected_floor])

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

    def test_hard_watermark_fails_closed_when_free_space_below_safety_floor(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = Path(tmp) / "ws"
            scratch = Path(tmp) / "scratch"
            ws.mkdir()
            scratch.mkdir()

            with mock.patch.object(cg, "disk_usage_stats", return_value=(85, 8)):
                res_low = cg.evaluate_cache_and_watermark(
                    workspace=ws,
                    scratch=scratch,
                    bazel_version="8.4.2",
                    min_disk_gib=6,
                )
            self.assertFalse(res_low["preflight_ok"])
            self.assertIn("85%", str(res_low["fail_reason"]))


if __name__ == "__main__":
    unittest.main()
