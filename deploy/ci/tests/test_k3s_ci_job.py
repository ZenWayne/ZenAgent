"""Unit tests for deploy/ci/k3s_ci_job.py."""

from __future__ import annotations

import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import k3s_ci_job as kcj


class K3sCiJobTests(unittest.TestCase):
    def test_normalize_in_cluster_image(self) -> None:
        self.assertEqual(
            kcj.normalize_in_cluster_image("127.0.0.1:30500/zen-ci-toolchain:ubuntu24-bazel8.4.2"),
            "registry.vm-local-infra.svc.cluster.local:5000/zen-ci-toolchain:ubuntu24-bazel8.4.2",
        )
        self.assertEqual(
            kcj.normalize_in_cluster_image("localhost:30500/zen-ci-toolchain:ubuntu24-bazel8.4.2"),
            "registry.vm-local-infra.svc.cluster.local:5000/zen-ci-toolchain:ubuntu24-bazel8.4.2",
        )
        self.assertEqual(
            kcj.normalize_in_cluster_image("registry.vm-local-infra.svc.cluster.local:5000/custom:v1"),
            "registry.vm-local-infra.svc.cluster.local:5000/custom:v1",
        )
        self.assertEqual(kcj.normalize_in_cluster_image(""), kcj.DEFAULT_TOOLCHAIN_IMAGE)

    def test_build_job_manifest_quality_defaults_and_proxy_filtering(self) -> None:
        manifest = kcj.build_job_manifest(
            job_name="zen-ci-quality-abc123",
            namespace="vm-ci",
            mode="quality",
            scope="all",
            image="127.0.0.1:30500/zen-ci-toolchain:ubuntu24-bazel8.4.2",
            env_overrides={
                "HTTP_PROXY": "http://127.0.0.1:10809",
                "HTTPS_PROXY": "http://192.168.10.217:10809",
                "ACTIONS_ID_TOKEN_REQUEST_URL": "http://forgejo/oidc",
                "ACTIONS_ID_TOKEN_REQUEST_TOKEN": "tok-123",
                "CI_CLASSIFICATION_MODE": "scoped",
                "CI_TARGET_SELECTION_MODE": "scoped",
                "GITHUB_ACTIONS": "true",
                "UNRELATED_SECRET": "must-not-pass",
            },
        )
        self.assertEqual(manifest["kind"], "Job")
        self.assertEqual(manifest["metadata"]["namespace"], "vm-ci")
        pod_spec = manifest["spec"]["template"]["spec"]
        self.assertFalse(pod_spec["automountServiceAccountToken"])
        self.assertFalse(pod_spec["enableServiceLinks"])

        ci_task = next(c for c in pod_spec["containers"] if c["name"] == "ci-task")
        self.assertEqual(
            ci_task["image"],
            "registry.vm-local-infra.svc.cluster.local:5000/zen-ci-toolchain:ubuntu24-bazel8.4.2",
        )
        self.assertEqual(ci_task["resources"]["limits"], {"cpu": "4", "memory": "3Gi"})
        env_map = {item["name"]: item["value"] for item in ci_task["env"]}
        self.assertEqual(env_map["CI_CONTAINER"], "1")
        self.assertEqual(env_map["GITHUB_WORKSPACE"], "/workspace")
        self.assertEqual(env_map["CI_WORKSPACE"], "/workspace/source")
        self.assertEqual(env_map["CI_COORDINATION_DIR"], "/ci-coordination")
        self.assertEqual(env_map["CI_BAZEL_REPO_CACHE_DIR"], "/ci-coordination/bazel-repo-cache")
        self.assertEqual(env_map["CI_ZEN_CACHE_ORIGIN"], kcj.DEFAULT_K3S_CACHE_ORIGIN)
        self.assertEqual(env_map["FORGEJO_ACTIONS"], "true")
        self.assertEqual(env_map["CI_CLASSIFICATION_MODE"], "scoped")
        self.assertEqual(env_map["CI_TARGET_SELECTION_MODE"], "scoped")
        self.assertEqual(env_map["HTTPS_PROXY"], "http://192.168.10.217:10809")
        self.assertNotIn("HTTP_PROXY", env_map)
        self.assertNotIn("UNRELATED_SECRET", env_map)
        no_proxy_entries = env_map["NO_PROXY"].split(",")
        self.assertEqual(no_proxy_entries, env_map["no_proxy"].split(","))
        for expected_host in kcj.DIRECT_NO_PROXY_DOMAINS:
            self.assertIn(expected_host, no_proxy_entries)
        self.assertIn("--local_test_jobs=4", ci_task["command"][2])
        self.assertNotIn("export NO_PROXY=", ci_task["command"][2])

        vol_names = {v["name"] for v in pod_spec["volumes"]}
        self.assertEqual(vol_names, {"workspace", "transfer", "output", "ci-coordination"})
        self.assertIn("--instrumentation_filter=^//agentflow[/:]", ci_task["command"][2])

    def test_build_job_manifest_without_pvc_and_nightly_mode(self) -> None:
        manifest = kcj.build_job_manifest(
            job_name="zen-ci-nightly-xyz789",
            namespace="vm-ci",
            mode="nightly-coverage",
            scope="all",
            image=kcj.DEFAULT_TOOLCHAIN_IMAGE,
            deps_cache_pvc=None,
        )
        pod_spec = manifest["spec"]["template"]["spec"]
        vol_names = {v["name"] for v in pod_spec["volumes"]}
        self.assertEqual(vol_names, {"workspace", "transfer", "output"})
        ci_task = next(c for c in pod_spec["containers"] if c["name"] == "ci-task")
        env_map = {item["name"]: item["value"] for item in ci_task["env"]}
        self.assertNotIn("CI_COORDINATION_DIR", env_map)
        self.assertIn("nightly.lcov", ci_task["command"][2])
        self.assertIn("--instrumentation_filter=^//agentflow[/:]", ci_task["command"][2])
        self.assertIn("compile.lock", ci_task["command"][2])
        no_proxy_entries = env_map["NO_PROXY"].split(",")
        self.assertEqual(no_proxy_entries, env_map["no_proxy"].split(","))
        for expected_host in kcj.DIRECT_NO_PROXY_DOMAINS:
            self.assertIn(expected_host, no_proxy_entries)
        self.assertNotIn("export NO_PROXY=", ci_task["command"][2])

    def test_build_job_manifest_merges_and_deduplicates_no_proxy(self) -> None:
        manifest = kcj.build_job_manifest(
            job_name="zen-ci-quality-noproxy",
            namespace="vm-ci",
            mode="quality",
            scope="build",
            image=kcj.DEFAULT_TOOLCHAIN_IMAGE,
            env_overrides={
                "NO_PROXY": "custom.internal,cdn.azul.com,127.0.0.1",
                "no_proxy": "other.internal,custom.internal",
            },
        )
        pod_spec = manifest["spec"]["template"]["spec"]
        ci_task = next(c for c in pod_spec["containers"] if c["name"] == "ci-task")
        env_map = {item["name"]: item["value"] for item in ci_task["env"]}
        entries = env_map["NO_PROXY"].split(",")
        self.assertEqual(entries, env_map["no_proxy"].split(","))
        self.assertEqual(len(entries), len(set(entries)))
        self.assertIn("custom.internal", entries)
        self.assertIn("other.internal", entries)
        for expected_host in kcj.DEFAULT_NO_PROXY_ENTRIES:
            self.assertIn(expected_host, entries)

    def test_resolve_cluster_target_in_cluster(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            sa_dir = Path(tmp)
            (sa_dir / "token").write_text("sa-token", encoding="utf-8")
            (sa_dir / "ca.crt").write_text("FAKE-CA", encoding="utf-8")
            (sa_dir / "namespace").write_text("vm-ci\n", encoding="utf-8")
            target = kcj.resolve_cluster_target(
                "vm-ci",
                sa_dir=sa_dir,
                env={"KUBERNETES_SERVICE_HOST": "10.43.0.1", "KUBERNETES_SERVICE_PORT": "443"},
            )
            self.assertTrue(target.in_cluster)
            self.assertTrue(Path(target.kubeconfig).is_file())
            cfg = json.loads(Path(target.kubeconfig).read_text(encoding="utf-8"))
            self.assertEqual(cfg["clusters"][0]["cluster"]["server"], "https://10.43.0.1:443")

            with self.assertRaises(kcj.K3sCiJobError):
                kcj.resolve_cluster_target(
                    "other-ns",
                    sa_dir=sa_dir,
                    env={"KUBERNETES_SERVICE_HOST": "10.43.0.1"},
                )

    def test_extract_output_tarball_blocks_traversal(self) -> None:
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w:gz") as tf:
            info = tarfile.TarInfo("../escape.txt")
            data = b"bad"
            info.size = len(data)
            tf.addfile(info, io.BytesIO(data))
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(kcj.K3sCiJobError):
                kcj.extract_output_tarball(buf.getvalue(), Path(tmp))

    def test_extract_output_tarball_wraps_corrupt_archive(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaises(kcj.K3sCiJobError):
                kcj.extract_output_tarball(b"not-a-tarball", Path(tmp))

    def test_poll_pod_status_detects_init_failure_and_pod_failed(self) -> None:
        target = kcj.ClusterTarget(kubeconfig="/tmp/fake", context="in-cluster", in_cluster=True)

        def make_pod_runner(pod: dict[str, object]):
            def _run(cmd: list[str], **_: object) -> subprocess.CompletedProcess[str]:
                return subprocess.CompletedProcess(cmd, 0, stdout=json.dumps({"items": [pod]}), stderr="")

            return _run

        pod_init_fail = {
            "metadata": {"name": "zen-init-fail"},
            "status": {
                "initContainerStatuses": [
                    {
                        "name": "snapshot-loader",
                        "state": {"terminated": {"exitCode": 137, "reason": "OOMKilled"}},
                    }
                ]
            },
        }
        name, state = kcj._poll_pod_status(target, "vm-ci", "job1", make_pod_runner(pod_init_fail))
        self.assertEqual(name, "zen-init-fail")
        self.assertEqual(state, "blocked:OOMKilled:exitCode=137")

        pod_evicted = {
            "metadata": {"name": "zen-evicted"},
            "status": {
                "phase": "Failed",
                "reason": "Evicted",
                "message": "The node was low on resource: ephemeral-storage.",
            },
        }
        name, state = kcj._poll_pod_status(target, "vm-ci", "job2", make_pod_runner(pod_evicted))
        self.assertEqual(name, "zen-evicted")
        self.assertTrue(state.startswith("blocked:Evicted:"))

        pod_create_err = {
            "metadata": {"name": "zen-create-err"},
            "status": {
                "containerStatuses": [
                    {
                        "name": "ci-task",
                        "state": {"waiting": {"reason": "CreateContainerError", "message": "bad cmd"}},
                    }
                ]
            },
        }
        _, state = kcj._poll_pod_status(target, "vm-ci", "job3", make_pod_runner(pod_create_err))
        self.assertTrue(state.startswith("blocked:CreateContainerError:"))

    def test_run_k3s_ci_job_lifecycle_and_cleanup(self) -> None:
        out_buf = io.BytesIO()
        with tarfile.open(fileobj=out_buf, mode="w:gz") as tf:
            payload = b'{"source_sha": "abc"}\n'
            info = tarfile.TarInfo("identity.json")
            info.size = len(payload)
            tf.addfile(info, io.BytesIO(payload))
            log_payload = b"ok\n"
            log_info = tarfile.TarInfo("ci.log")
            log_info.size = len(log_payload)
            tf.addfile(log_info, io.BytesIO(log_payload))
        output_tar = out_buf.getvalue()

        calls: list[list[str]] = []
        poll_count = 0

        def fake_runner(
            cmd: list[str],
            *,
            input_text: str | None = None,
            input_bytes: bytes | None = None,
            env: dict[str, str] | None = None,
        ) -> subprocess.CompletedProcess[object]:
            nonlocal poll_count
            calls.append(cmd)
            if "create" in cmd:
                return subprocess.CompletedProcess(cmd, 0, stdout="job.batch/test created\n", stderr="")
            if "get" in cmd and "pods" in cmd:
                poll_count += 1
                if poll_count == 1:
                    pod = {
                        "items": [
                            {
                                "metadata": {"name": "zen-pod-1"},
                                "status": {
                                    "initContainerStatuses": [
                                        {"name": "snapshot-loader", "state": {"running": {}}}
                                    ]
                                },
                            }
                        ]
                    }
                else:
                    pod = {
                        "items": [
                            {
                                "metadata": {"name": "zen-pod-1"},
                                "status": {
                                    "containerStatuses": [
                                        {"name": "ci-task", "state": {"terminated": {"exitCode": 0}}}
                                    ]
                                },
                            }
                        ]
                    }
                return subprocess.CompletedProcess(cmd, 0, stdout=json.dumps(pod), stderr="")
            if "exec" in cmd and "snapshot-loader" in cmd:
                self.assertIsNotNone(input_bytes)
                return subprocess.CompletedProcess(cmd, 0, stdout=b"", stderr=b"")
            if "exec" in cmd and "output-collector" in cmd and "tar" in cmd:
                return subprocess.CompletedProcess(cmd, 0, stdout=output_tar, stderr=b"")
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "src"
            out = Path(tmp) / "out"
            src.mkdir()
            (src / "README.md").write_text("hi\n", encoding="utf-8")
            rc = kcj.run_k3s_ci_job(
                mode="quality",
                scope="all",
                source_dir=src,
                output_dir=out,
                runner=fake_runner,
                target=kcj.ClusterTarget(kubeconfig="/tmp/fake", context="in-cluster", in_cluster=True),
                install_signals=False,
            )
            self.assertEqual(rc, 0)
            self.assertTrue((out / "identity.json").is_file())
            self.assertTrue((out / "ci.log").is_file())
            self.assertTrue(any("delete" in c and "job" in c for c in calls))

    def test_run_k3s_ci_job_deletes_job_on_sigterm(self) -> None:
        import os
        import signal

        calls: list[list[str]] = []

        def fake_runner(
            cmd: list[str],
            *,
            input_text: str | None = None,
            input_bytes: bytes | None = None,
            env: dict[str, str] | None = None,
        ) -> subprocess.CompletedProcess[object]:
            calls.append(cmd)
            if "create" in cmd:
                return subprocess.CompletedProcess(cmd, 0, stdout="job.batch/test created\n", stderr="")
            if "get" in cmd and "pods" in cmd:
                os.kill(os.getpid(), signal.SIGTERM)
                return subprocess.CompletedProcess(cmd, 0, stdout=json.dumps({"items": []}), stderr="")
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "src"
            out = Path(tmp) / "out"
            src.mkdir()
            (src / "README.md").write_text("hi\n", encoding="utf-8")
            rc = kcj.run_k3s_ci_job(
                mode="quality",
                scope="all",
                source_dir=src,
                output_dir=out,
                runner=fake_runner,
                target=kcj.ClusterTarget(kubeconfig="/tmp/fake", context="in-cluster", in_cluster=True),
                install_signals=True,
            )
            self.assertEqual(rc, 128 + signal.SIGTERM)
            self.assertTrue(any("delete" in c and "job" in c for c in calls))


if __name__ == "__main__":
    unittest.main()
