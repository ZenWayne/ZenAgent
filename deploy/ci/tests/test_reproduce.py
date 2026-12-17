"""Unit tests for deploy/ci/reproduce.py."""

from __future__ import annotations

import os
from pathlib import Path
import tempfile
import unittest

from deploy.ci import reproduce


class ReproduceTest(unittest.TestCase):
    def test_detect_readonly_cache_files_validates_regular_files_and_rejects_symlinks(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cache_dir = Path(tmp) / "zen-cache"
            cache_dir.mkdir()
            ca = cache_dir / "ca.pem"
            hdr = cache_dir / "readonly.header"
            ca.write_text("-----BEGIN CERTIFICATE-----\n...\n", encoding="utf-8")
            hdr.write_text("Authorization: Bearer a.b.c\n", encoding="utf-8")

            found = reproduce.detect_readonly_cache_files(cache_dir, env={})
            self.assertIsNotNone(found)
            assert found is not None
            self.assertEqual(found[0], ca.resolve())
            self.assertEqual(found[1], hdr.resolve())

            # Disabled by env
            self.assertIsNone(
                reproduce.detect_readonly_cache_files(cache_dir, env={"CI_ZEN_CACHE_DISABLED": "1"})
            )

            # Symlinked header file is rejected
            hdr.unlink()
            secret = Path(tmp) / "other"
            secret.write_text("Authorization: Bearer a.b.c\n", encoding="utf-8")
            os.symlink(secret, hdr)
            self.assertIsNone(reproduce.detect_readonly_cache_files(cache_dir, env={}))

    def test_build_podman_run_command_mounts_readonly_credentials_and_repo_cache(self) -> None:
        cmd = reproduce.build_podman_run_command(
            image=reproduce.DEFAULT_TOOLCHAIN_IMAGE,
            scope="all",
            snapshot_tar=Path("/tmp/snap.tar"),
            readonly_cache_files=(Path("/host/ca.pem"), Path("/host/readonly.header")),
            env={"https_proxy": "http://127.0.0.1:10808"},
        )
        joined = " ".join(cmd)
        self.assertIn("/host/ca.pem:/run/zen-cache/ca.pem:ro", joined)
        self.assertIn("/host/readonly.header:/run/zen-cache/readonly.header:ro", joined)
        self.assertIn("CI_ZEN_CACHE_ORIGIN=https://127.0.0.1:30843", joined)
        self.assertIn("baton-ci-bazel-repo-cache:/ci-repo-cache", joined)
        self.assertIn("https_proxy=http://127.0.0.1:10808", joined)


if __name__ == "__main__":
    unittest.main()
