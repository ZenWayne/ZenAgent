"""Unit tests for deploy/ci/write_identity.py."""

from __future__ import annotations

import json
from pathlib import Path
import tempfile
import unittest

from deploy.ci import write_identity as wi

IMAGE_HEX = "f" * 64


class WriteIdentityTest(unittest.TestCase):
    def test_resolves_image_id_and_digest_from_containerenv(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cenv = Path(tmp) / ".containerenv"
            cenv.write_text(
                f'engine="podman-5.0"\nimage="localhost/zen-ci:ubuntu24.04-bazel8.4.2"\nimageid="{IMAGE_HEX}"\n',
                encoding="utf-8",
            )
            identity = wi.build_identity(
                source_sha="a" * 40,
                configuration_sha="b" * 40,
                env={"CI_IMAGE": "zen-ci:ubuntu24.04-bazel8.4.2", "CI_BAZEL_VERSION": "8.4.2"},
                containerenv_path=cenv,
            )
        self.assertEqual(identity["image_id"], IMAGE_HEX)
        self.assertEqual(identity["image_digest"], f"sha256:{IMAGE_HEX}")
        self.assertEqual(identity["image_digest_source"], "containerenv")
        self.assertEqual(identity["image"], "zen-ci:ubuntu24.04-bazel8.4.2")

    def test_falls_back_to_toolchain_fingerprint_when_containerenv_empty(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            cenv = Path(tmp) / ".containerenv"
            cenv.write_text("", encoding="utf-8")
            fake_bin = Path(tmp) / "bazel"
            fake_bin.write_bytes(b"bazel-8.4.2-binary")
            identity = wi.build_identity(
                source_sha="a" * 40,
                configuration_sha="a" * 40,
                env={"CI_IMAGE": "zen-ci:ubuntu24.04-bazel8.4.2"},
                containerenv_path=cenv,
                fingerprint_paths=(fake_bin,),
            )
        self.assertEqual(identity["image_digest_source"], "toolchain_fingerprint")
        self.assertTrue(str(identity["image_digest"]).startswith("sha256:"))
        self.assertEqual(len(str(identity["image_id"])), 64)

    def test_cli_writes_short_circuit_fields(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "identity.json"
            cenv = Path(tmp) / "missing"
            rc = wi.main(
                [
                    "--output",
                    str(out),
                    "--source-sha",
                    "a" * 40,
                    "--configuration-sha",
                    "a" * 40,
                    "--short-circuited",
                    "--short-circuit-reason",
                    "all 1 changed file(s) match non-business whitelist",
                    "--domains",
                    "none",
                    "--containerenv",
                    str(cenv),
                ]
            )
            self.assertEqual(rc, 0)
            data = json.loads(out.read_text(encoding="utf-8"))
            self.assertTrue(data["short_circuited"])
            self.assertEqual(data["domains"], "none")
            self.assertTrue(str(data["image_digest"]).startswith("sha256:") or data["image_digest"] == "unknown")


if __name__ == "__main__":
    unittest.main()
