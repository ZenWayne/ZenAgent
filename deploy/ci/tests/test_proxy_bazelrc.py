"""Unit tests for deploy/ci/proxy-bazelrc.sh."""

from __future__ import annotations

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

CI_DIR = Path(__file__).resolve().parents[1]
SCRIPT_PATH = CI_DIR / "proxy-bazelrc.sh"
CHECKS_PATH = CI_DIR / "checks.sh"
sys.path.insert(0, str(CI_DIR))
import k3s_ci_job as kcj

EXPECTED_NON_PROXY_HOSTS: tuple[str, ...] = (
    "localhost",
    "127.0.0.1",
    "[::1]",
    "host.containers.internal",
    "zen-bazel-cache",
    "*.vm-local-infra",
    "*.svc",
    "*.cluster.local",
    "maven.aliyun.com",
    "*.aliyun.com",
    "mirrors.tencent.com",
    "mirrors.cloud.tencent.com",
    "cdn.azul.com",
    "*.azul.com",
    "bcr.bazel.build",
    "releases.bazel.build",
)


class ProxyBazelrcTests(unittest.TestCase):
    def _clean_env(self, overrides: dict[str, str] | None = None) -> dict[str, str]:
        env = {
            k: v
            for k, v in os.environ.items()
            if k not in {
                "http_proxy",
                "https_proxy",
                "HTTP_PROXY",
                "HTTPS_PROXY",
                "CI_DOWNLOAD_CONNECT_TIMEOUT_MS",
                "CI_DOWNLOAD_READ_TIMEOUT_MS",
            }
        }
        if overrides:
            env.update(overrides)
        return env

    def test_no_proxy_writes_only_timeouts(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "proxy.bazelrc"
            res = subprocess.run(
                ["bash", str(SCRIPT_PATH), str(out)],
                env=self._clean_env(),
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            content = out.read_text(encoding="utf-8")
            self.assertIn("-Dsun.net.client.defaultConnectTimeout=30000", content)
            self.assertIn("-Dsun.net.client.defaultReadTimeout=120000", content)
            self.assertNotIn("proxyHost", content)
            self.assertNotIn("nonProxyHosts", content)

    def test_proxy_writes_jvm_args_and_direct_mirror_whitelist(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "proxy.bazelrc"
            res = subprocess.run(
                ["bash", str(SCRIPT_PATH), str(out)],
                env=self._clean_env({"HTTPS_PROXY": "http://host.containers.internal:10809"}),
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            lines = out.read_text(encoding="utf-8").splitlines()
            self.assertIn("startup --host_jvm_args=-Dhttp.proxyHost=host.containers.internal", lines)
            self.assertIn("startup --host_jvm_args=-Dhttp.proxyPort=10809", lines)
            self.assertIn("startup --host_jvm_args=-Dhttps.proxyHost=host.containers.internal", lines)
            self.assertIn("startup --host_jvm_args=-Dhttps.proxyPort=10809", lines)

            non_proxy_prefix = "startup --host_jvm_args=-Dhttp.nonProxyHosts="
            non_proxy_lines = [line for line in lines if line.startswith(non_proxy_prefix)]
            self.assertEqual(len(non_proxy_lines), 1)
            hosts = non_proxy_lines[0][len(non_proxy_prefix) :].split("|")
            self.assertEqual(len(hosts), len(set(hosts)), "duplicate entries in http.nonProxyHosts")
            for expected in EXPECTED_NON_PROXY_HOSTS:
                self.assertIn(expected, hosts)

    def test_invalid_proxy_url_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "proxy.bazelrc"
            res = subprocess.run(
                ["bash", str(SCRIPT_PATH), str(out)],
                env=self._clean_env({"HTTPS_PROXY": "not-a-valid-proxy"}),
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("unsupported proxy form", res.stderr)

    def test_direct_mirror_domains_stay_aligned_across_ci_scripts(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "proxy.bazelrc"
            res = subprocess.run(
                ["bash", str(SCRIPT_PATH), str(out)],
                env=self._clean_env({"HTTPS_PROXY": "http://host.containers.internal:10809"}),
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            non_proxy_prefix = "startup --host_jvm_args=-Dhttp.nonProxyHosts="
            non_proxy_line = next(
                line for line in out.read_text(encoding="utf-8").splitlines() if line.startswith(non_proxy_prefix)
            )
            jvm_hosts = set(non_proxy_line[len(non_proxy_prefix) :].split("|"))

        checks_text = CHECKS_PATH.read_text(encoding="utf-8")
        match = re.search(r'^append_no_proxy\s+"([^"]+)"', checks_text, re.MULTILINE)
        self.assertIsNotNone(match, "checks.sh must invoke append_no_proxy with default direct domains")
        assert match is not None
        checks_hosts = set(match.group(1).split(","))

        for domain in kcj.DIRECT_NO_PROXY_DOMAINS:
            self.assertIn(domain, checks_hosts, f"checks.sh missing {domain}")
            jvm_pattern = f"*{domain}" if domain.startswith(".") else domain
            self.assertIn(jvm_pattern, jvm_hosts, f"proxy-bazelrc.sh missing {jvm_pattern}")


if __name__ == "__main__":
    unittest.main()
