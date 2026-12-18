"""Unit tests for deploy/ci/bazel_remote_cache.py."""

from __future__ import annotations

import base64
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time
import unittest

from deploy.ci import bazel_remote_cache as brc

FAKE_CA_PEM = b"-----BEGIN CERTIFICATE-----\nMIIBfakeCA==\n-----END CERTIFICATE-----\n"
FAKE_CA_B64 = base64.b64encode(FAKE_CA_PEM).decode("ascii")
HEAD_SHA = "a" * 40
OTHER_SHA = "b" * 40


def _make_jwt(claims: dict[str, object]) -> str:
    header = base64.urlsafe_b64encode(b'{"alg":"RS256","typ":"JWT"}').decode("ascii").rstrip("=")
    payload = base64.urlsafe_b64encode(json.dumps(claims).encode("utf-8")).decode("ascii").rstrip("=")
    return f"{header}.{payload}.fakesignature"


def _setup_toolchain_and_repo(root: Path) -> tuple[Path, Path, str, bytes]:
    ws = root / "ws"
    ws.mkdir()
    subprocess.run(["git", "init", "-q", str(ws)], check=True)
    subprocess.run(["git", "-C", str(ws), "config", "user.email", "ci@test.local"], check=True)
    subprocess.run(["git", "-C", str(ws), "config", "user.name", "CI"], check=True)
    (ws / "README.md").write_text("hi\n", encoding="utf-8")
    subprocess.run(["git", "-C", str(ws), "add", "README.md"], check=True)
    subprocess.run(["git", "-C", str(ws), "commit", "-q", "-m", "init"], check=True)
    sha = subprocess.check_output(["git", "-C", str(ws), "rev-parse", "HEAD"], text=True).strip()

    tc = root / "toolchain"
    tc.mkdir()
    pkgs = b"binutils=2.42\ng++=4:13.2.0\ngcc=4:13.2.0\nlibc6-dev=2.39\nlibstdc++-13-dev=13.3.0\nlinux-libc-dev=6.8\nzlib1g-dev=1.3\n"
    (tc / "packages.txt").write_bytes(pkgs)
    abi_inputs = b"arch=amd64\n" + pkgs
    (tc / "cxx-abi-inputs.txt").write_bytes(abi_inputs)
    abi_sha = hashlib.sha256(abi_inputs).hexdigest()
    (tc / "cxx-abi.sha256").write_text(f"{abi_sha}\n", encoding="utf-8")
    return ws, tc, sha, pkgs


class BazelRemoteCacheTest(unittest.TestCase):
    def test_missing_credentials_disables_cleanly_and_locks_test_nocache(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ws, tc, _, pkgs = _setup_toolchain_and_repo(root)
            scratch = root / "scratch"
            rc_out = scratch / "remote.rc"
            status_out = scratch / "status.json"

            status = brc.configure_remote_cache(
                workspace=ws,
                scratch=scratch,
                bazelrc_out=rc_out,
                status_out=status_out,
                env={},
                toolchain_dir=tc,
                local_cache_dir=root / "absent",
                dpkg_query_fn=lambda: pkgs,
            )
            self.assertFalse(status["enabled"])
            self.assertEqual(status["reason"], "missing_oidc_or_local_credentials")
            rc_text = rc_out.read_text(encoding="utf-8")
            self.assertIn("test --nocache_test_results", rc_text)
            self.assertIn("test --modify_execution_info=^TestRunner$=+no-cache", rc_text)
            self.assertNotIn("--remote_cache=", rc_text)

    def test_local_readonly_mode_verifies_403_probe_and_executes_credential_helper(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ws, tc, _, pkgs = _setup_toolchain_and_repo(root)
            local_dir = root / "zen-cache"
            local_dir.mkdir()
            (local_dir / "ca.pem").write_bytes(FAKE_CA_PEM)
            jwt = _make_jwt(
                {
                    "iss": "local-zen-cache-readonly",
                    "sub": "local:readonly",
                    "aud": "zen-bazel-ci-cache",
                    "role": "local_readonly",
                    "exp": int(time.time()) + 3600,
                }
            )
            (local_dir / "readonly.header").write_text(f"Authorization: Bearer {jwt}\n", encoding="utf-8")

            curl_calls: list[list[str]] = []

            def fake_run(cmd: list[str], **_: object) -> subprocess.CompletedProcess[bytes]:
                curl_calls.append(cmd)
                if "--head" in cmd:
                    return subprocess.CompletedProcess(cmd, 0, b"404", b"")
                if "PUT" in cmd:
                    return subprocess.CompletedProcess(cmd, 0, b"403", b"")
                raise AssertionError(f"unexpected subprocess call: {cmd}")

            scratch = root / "scratch"
            rc_out = scratch / "remote.rc"
            status = brc.configure_remote_cache(
                workspace=ws,
                scratch=scratch,
                bazelrc_out=rc_out,
                env={},
                toolchain_dir=tc,
                local_cache_dir=local_dir,
                java_cacerts=root / "no-cacerts",
                dpkg_query_fn=lambda: pkgs,
                run_cmd=fake_run,
            )
            self.assertTrue(status["enabled"])
            self.assertEqual(status["mode"], "local_readonly")
            self.assertFalse(status["upload"])
            self.assertTrue(status["readonly_probe_403"])
            self.assertEqual(status["origin"], "https://127.0.0.1:30843")
            self.assertEqual(len(curl_calls), 3)  # 1 HEAD + 2 PUT (ac, cas)

            rc_text = rc_out.read_text(encoding="utf-8")
            self.assertIn("build --remote_upload_local_results=false", rc_text)
            self.assertIn("test --modify_execution_info=^TestRunner$=+no-cache", rc_text)

            helper_line = next(line for line in rc_text.splitlines() if "--credential_helper=" in line)
            helper_path = Path(helper_line.split("=", 2)[2])
            matching = subprocess.run(
                [str(helper_path)],
                input='{"uri":"https://127.0.0.1:30843/zen-linux-amd64-00/cas/11"}',
                text=True,
                capture_output=True,
                check=True,
            )
            self.assertEqual(
                json.loads(matching.stdout),
                {"headers": {"Authorization": [f"Bearer {jwt}"]}},
            )

            other = subprocess.run(
                [str(helper_path)],
                input='{"uri":"https://bcr.bazel.build/modules/rules_cc/0.2.18/MODULE.bazel"}',
                text=True,
                capture_output=True,
                check=True,
            )
            self.assertEqual(json.loads(other.stdout), {"headers": {}})

    def test_readonly_put_probe_fails_closed_when_not_403(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ws, tc, _, pkgs = _setup_toolchain_and_repo(root)
            local_dir = root / "zen-cache"
            local_dir.mkdir()
            (local_dir / "ca.pem").write_bytes(FAKE_CA_PEM)
            jwt = _make_jwt({"sub": "local:readonly", "role": "local_readonly", "exp": int(time.time()) + 3600})
            (local_dir / "readonly.header").write_text(f"Authorization: Bearer {jwt}\n", encoding="utf-8")

            def fake_run(cmd: list[str], **_: object) -> subprocess.CompletedProcess[bytes]:
                if "--head" in cmd:
                    return subprocess.CompletedProcess(cmd, 0, b"200", b"")
                return subprocess.CompletedProcess(cmd, 0, b"200", b"")

            with self.assertRaises(brc.CacheSecurityError):
                brc.configure_remote_cache(
                    workspace=ws,
                    scratch=root / "scratch",
                    bazelrc_out=root / "scratch" / "remote.rc",
                    env={},
                    toolchain_dir=tc,
                    local_cache_dir=local_dir,
                    java_cacerts=root / "no-cacerts",
                    dpkg_query_fn=lambda: pkgs,
                    run_cmd=fake_run,
                )

    def test_oidc_master_push_and_pre_merge_enable_upload_while_pr_stays_readonly(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ws, tc, sha, pkgs = _setup_toolchain_and_repo(root)

            master_jwt = _make_jwt(
                {
                    "repository": "wayne/zenagent",
                    "workflow_ref": "wayne/zenagent/.forgejo/workflows/quality.yml@refs/heads/master",
                    "event_name": "push",
                    "ref": "refs/heads/master",
                    "ref_protected": "true",
                    "sub": "repo:wayne/zenagent:ref:refs/heads/master",
                    "exp": int(time.time()) + 600,
                }
            )

            def make_runner(token: str, put_code: bytes = b"403"):
                def _runner(cmd: list[str], **_: object) -> subprocess.CompletedProcess[bytes]:
                    if any("audience=zen-bazel-ci-cache" in arg for arg in cmd):
                        return subprocess.CompletedProcess(
                            cmd, 0, json.dumps({"value": token}).encode("utf-8"), b""
                        )
                    if "--head" in cmd:
                        return subprocess.CompletedProcess(cmd, 0, b"404", b"")
                    if "PUT" in cmd:
                        return subprocess.CompletedProcess(cmd, 0, put_code, b"")
                    raise AssertionError(f"unexpected cmd: {cmd}")
                return _runner

            # 1. Protected master push -> upload=True, no 403 probe
            push_status = brc.configure_remote_cache(
                workspace=ws,
                scratch=root / "s1",
                bazelrc_out=root / "s1" / "remote.rc",
                env={
                    "CI_ZEN_CACHE_CA_B64": FAKE_CA_B64,
                    "ACTIONS_ID_TOKEN_REQUEST_URL": "http://100.121.231.24:3001/api/actions/_apis/pipelines/oidc",
                    "ACTIONS_ID_TOKEN_REQUEST_TOKEN": "reqtok123",
                    "GITHUB_REPOSITORY": "wayne/zenagent",
                    "GITHUB_EVENT_NAME": "push",
                    "GITHUB_REF": "refs/heads/master",
                    "GITHUB_SHA": sha,
                },
                toolchain_dir=tc,
                java_cacerts=root / "no-cacerts",
                dpkg_query_fn=lambda: pkgs,
                run_cmd=make_runner(master_jwt),
            )
            self.assertTrue(push_status["enabled"])
            self.assertTrue(push_status["upload"])
            self.assertFalse(push_status["readonly_probe_403"])
            self.assertEqual(push_status["origin"], "https://host.containers.internal:30843")

            # 2. Merge Queue pre_merge workflow_dispatch -> upload=True when pre_merge ref verified,
            #    even when Forgejo 17 emits ref_protected="false" and numeric IDs in sub.
            dispatch_jwt = _make_jwt(
                {
                    "repository": "wayne/zenagent",
                    "workflow_ref": "wayne/zenagent/.forgejo/workflows/quality.yml@refs/heads/master",
                    "event_name": "workflow_dispatch",
                    "ref": "refs/heads/master",
                    "ref_protected": "false",
                    "sub": "repo:wayne-1/zenagent-2:ref:refs/heads/master",
                    "exp": int(time.time()) + 600,
                }
            )
            premerge_status = brc.configure_remote_cache(
                workspace=ws,
                scratch=root / "s2",
                bazelrc_out=root / "s2" / "remote.rc",
                env={
                    "CI_ZEN_CACHE_CA_B64": FAKE_CA_B64,
                    "ACTIONS_ID_TOKEN_REQUEST_URL": "http://100.121.231.24:3001/api/actions/_apis/pipelines/oidc",
                    "ACTIONS_ID_TOKEN_REQUEST_TOKEN": "reqtok123",
                    "GITHUB_REPOSITORY": "wayne/zenagent",
                    "GITHUB_EVENT_NAME": "workflow_dispatch",
                    "GITHUB_REF": "refs/heads/master",
                    "GITHUB_SHA": OTHER_SHA,
                },
                toolchain_dir=tc,
                java_cacerts=root / "no-cacerts",
                dpkg_query_fn=lambda: pkgs,
                run_cmd=make_runner(dispatch_jwt),
                pre_merge_verify_fn=lambda: True,
            )
            self.assertTrue(premerge_status["upload"])
            self.assertIn("merge_queue_pre_merge", str(premerge_status["reason"]))

            # 3. Unverified ad-hoc workflow_dispatch on master -> upload=False (client guard)
            adhoc_status = brc.configure_remote_cache(
                workspace=ws,
                scratch=root / "s3",
                bazelrc_out=root / "s3" / "remote.rc",
                env={
                    "CI_ZEN_CACHE_CA_B64": FAKE_CA_B64,
                    "ACTIONS_ID_TOKEN_REQUEST_URL": "http://100.121.231.24:3001/api/actions/_apis/pipelines/oidc",
                    "ACTIONS_ID_TOKEN_REQUEST_TOKEN": "reqtok123",
                    "GITHUB_REPOSITORY": "wayne/zenagent",
                    "GITHUB_EVENT_NAME": "workflow_dispatch",
                    "GITHUB_REF": "refs/heads/master",
                    "GITHUB_SHA": OTHER_SHA,
                },
                toolchain_dir=tc,
                java_cacerts=root / "no-cacerts",
                dpkg_query_fn=lambda: pkgs,
                run_cmd=make_runner(dispatch_jwt),
                pre_merge_verify_fn=lambda: False,
            )
            self.assertFalse(adhoc_status["upload"])
            self.assertEqual(adhoc_status["reason"], "client_guard_unverified_dispatch_source_ref")

            # 4. Pull request OIDC -> upload=False and 403 probe enforced
            pr_jwt = _make_jwt(
                {
                    "repository": "wayne/zenagent",
                    "workflow_ref": "wayne/zenagent/.forgejo/workflows/quality.yml@refs/pull/65/head",
                    "event_name": "pull_request",
                    "ref": "refs/pull/65/head",
                    "ref_protected": "false",
                    "sub": "repo:wayne/zenagent:pull_request",
                    "exp": int(time.time()) + 600,
                }
            )
            pr_status = brc.configure_remote_cache(
                workspace=ws,
                scratch=root / "s4",
                bazelrc_out=root / "s4" / "remote.rc",
                env={
                    "CI_ZEN_CACHE_CA_B64": FAKE_CA_B64,
                    "ACTIONS_ID_TOKEN_REQUEST_URL": "http://100.121.231.24:3001/api/actions/_apis/pipelines/oidc",
                    "ACTIONS_ID_TOKEN_REQUEST_TOKEN": "reqtok123",
                    "GITHUB_REPOSITORY": "wayne/zenagent",
                    "GITHUB_EVENT_NAME": "pull_request",
                    "GITHUB_REF": "refs/pull/65/head",
                    "GITHUB_SHA": sha,
                },
                toolchain_dir=tc,
                java_cacerts=root / "no-cacerts",
                dpkg_query_fn=lambda: pkgs,
                run_cmd=make_runner(pr_jwt, put_code=b"403"),
            )
            self.assertFalse(pr_status["upload"])
            self.assertTrue(pr_status["readonly_probe_403"])

    def test_summarize_execution_log_computes_hit_rate_and_rejects_cached_tests(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            log_path = Path(tmp) / "exec.json"
            # Concatenated pretty-printed JSON objects ("}{" boundary) as emitted by Bazel
            rec1 = json.dumps({"mnemonic": "CppCompile", "runner": "remote cache hit", "cacheHit": True}, indent=2)
            rec2 = json.dumps({"mnemonic": "CppLink", "runner": "remote cache hit", "cacheHit": True}, indent=2)
            rec3 = json.dumps({"mnemonic": "CppCompile", "runner": "processwrapper-sandbox", "cacheHit": False}, indent=2)
            rec4 = json.dumps({"mnemonic": "TestRunner", "runner": "processwrapper-sandbox", "cacheHit": False}, indent=2)
            log_path.write_text(f"{rec1}{rec2}{rec3}{rec4}\n", encoding="utf-8")

            out_path = Path(tmp) / "report.json"
            report = brc.summarize_execution_log(log_path, phase="test", output_path=out_path)
            self.assertEqual(report["cpp_remote_hits"], 2)
            self.assertEqual(report["cpp_total"], 3)
            self.assertAlmostEqual(float(report["cpp_remote_hit_rate_percent"]), 66.67, places=2)
            self.assertEqual(report["counts"]["TestRunner"]["remote_hit"], 0)

            bad_log = Path(tmp) / "bad-exec.json"
            bad_log.write_text(
                json.dumps(
                    {
                        "mnemonic": "TestRunner",
                        "targetLabel": "//tests/unit/core:foo_test",
                        "runner": "remote cache hit",
                        "cacheHit": True,
                    },
                    indent=2,
                )
                + "\n",
                encoding="utf-8",
            )
            with self.assertRaises(brc.CacheSecurityError):
                brc.summarize_execution_log(bad_log, phase="test")

    def test_rejects_disallowed_cache_origin(self) -> None:
        with self.assertRaises(brc.CacheConfigError):
            brc.resolve_cache_origin(
                mode="oidc",
                env={"CI_ZEN_CACHE_ORIGIN": "https://evil.example.com:8443"},
            )
        with self.assertRaises(brc.CacheConfigError):
            brc.resolve_cache_origin(
                mode="oidc",
                env={"CI_ZEN_CACHE_ORIGIN": "http://127.0.0.1:30843"},
            )

    def test_oidc_fetch_passes_noproxy_for_request_host_and_helper_matches_implicit_443(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ws, tc, sha, pkgs = _setup_toolchain_and_repo(root)
            jwt = _make_jwt(
                {
                    "repository": "wayne/zenagent",
                    "workflow_ref": "wayne/zenagent/.forgejo/workflows/quality.yml@refs/heads/master",
                    "event_name": "push",
                    "ref": "refs/heads/master",
                    "ref_protected": "true",
                    "sub": "repo:wayne/zenagent:ref:refs/heads/master",
                    "exp": int(time.time()) + 600,
                }
            )
            seen_oidc_cmds: list[list[str]] = []

            def fake_run(cmd: list[str], **_: object) -> subprocess.CompletedProcess[bytes]:
                if any("audience=zen-bazel-ci-cache" in arg for arg in cmd):
                    seen_oidc_cmds.append(cmd)
                    return subprocess.CompletedProcess(
                        cmd, 0, json.dumps({"value": jwt}).encode("utf-8"), b""
                    )
                if "--head" in cmd:
                    return subprocess.CompletedProcess(cmd, 0, b"404", b"")
                raise AssertionError(f"unexpected cmd: {cmd}")

            scratch = root / "scratch"
            rc_out = scratch / "remote.rc"
            status = brc.configure_remote_cache(
                workspace=ws,
                scratch=scratch,
                bazelrc_out=rc_out,
                env={
                    "CI_ZEN_CACHE_ORIGIN": "https://zen-bazel-cache",
                    "CI_ZEN_CACHE_CA_B64": FAKE_CA_B64,
                    "ACTIONS_ID_TOKEN_REQUEST_URL": "http://100.121.231.24:3001/api/actions/_apis/pipelines/oidc",
                    "ACTIONS_ID_TOKEN_REQUEST_TOKEN": "reqtok123",
                    "GITHUB_REPOSITORY": "wayne/zenagent",
                    "GITHUB_EVENT_NAME": "push",
                    "GITHUB_REF": "refs/heads/master",
                    "GITHUB_SHA": sha,
                },
                toolchain_dir=tc,
                java_cacerts=root / "no-cacerts",
                dpkg_query_fn=lambda: pkgs,
                run_cmd=fake_run,
            )
            self.assertTrue(status["enabled"])
            self.assertEqual(len(seen_oidc_cmds), 1)
            self.assertIn("--noproxy", seen_oidc_cmds[0])
            noproxy_idx = seen_oidc_cmds[0].index("--noproxy")
            self.assertEqual(seen_oidc_cmds[0][noproxy_idx + 1], "100.121.231.24")

            rc_text = rc_out.read_text(encoding="utf-8")
            helper_line = next(line for line in rc_text.splitlines() if "--credential_helper=" in line)
            helper_path = Path(helper_line.split("=", 2)[2])
            self.assertIn('"--noproxy"', helper_path.read_text(encoding="utf-8"))

            implicit_443 = subprocess.run(
                [str(helper_path)],
                input='{"uri":"https://zen-bazel-cache/zen-linux-amd64-00/cas/11"}',
                text=True,
                capture_output=True,
                check=True,
            )
            self.assertEqual(
                json.loads(implicit_443.stdout),
                {"headers": {"Authorization": [f"Bearer {jwt}"]}},
            )

            wrong_port = subprocess.run(
                [str(helper_path)],
                input='{"uri":"https://zen-bazel-cache:8443/zen-linux-amd64-00/cas/11"}',
                text=True,
                capture_output=True,
                check=True,
            )
            self.assertEqual(json.loads(wrong_port.stdout), {"headers": {}})

    def test_iter_execution_records_handles_nested_braces_ndjson_and_malformed_json(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            nested = {
                "mnemonic": "CppCompile",
                "runner": "remote cache hit",
                "cacheHit": True,
                "inputs": [
                    {"path": f"hdr_{i}.h", "digest": {"hash": "a" * 64, "sizeBytes": "12"}}
                    for i in range(50)
                ],
            }
            pretty_path = Path(tmp) / "pretty.json"
            pretty_path.write_text(json.dumps(nested, indent=2) * 3 + "\n", encoding="utf-8")
            records = list(brc.iter_execution_records(pretty_path))
            self.assertEqual(len(records), 3)

            ndjson_path = Path(tmp) / "ndjson.json"
            ndjson_path.write_text(
                json.dumps({"mnemonic": "CppCompile", "runner": "remote cache hit", "cacheHit": True}) + "\n"
                + json.dumps({"mnemonic": "CppLink", "runner": "local", "cacheHit": False}) + "\n",
                encoding="utf-8",
            )
            self.assertEqual(len(list(brc.iter_execution_records(ndjson_path))), 2)

            bad_path = Path(tmp) / "bad.json"
            bad_path.write_text("{\n  not valid json\n}\n", encoding="utf-8")
            with self.assertRaises(brc.CacheConfigError):
                list(brc.iter_execution_records(bad_path))

    def test_verify_pre_merge_head_ref_ignores_untrusted_env_override(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            ws = Path(tmp)

            def fake_ls_remote(cmd: list[str], **_: object) -> subprocess.CompletedProcess[str]:
                return subprocess.CompletedProcess(cmd, 0, "", "")

            self.assertFalse(
                brc.verify_pre_merge_head_ref(
                    ws,
                    HEAD_SHA,
                    env={"CI_PRE_MERGE_HEAD_VERIFIED": "1"},
                    run_cmd=fake_ls_remote,
                )
            )


if __name__ == "__main__":
    unittest.main()
