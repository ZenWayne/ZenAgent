#!/usr/bin/env python3
"""Run ZenAgent CI verification inside a disposable Podman container (zero host compilation).

Features:
  - Packs tracked + non-ignored untracked worktree files into a temporary tarball
    without mounting the host checkout or leaving build artifacts on the host.
  - Uses the unified K3s C++ toolchain image (`127.0.0.1:30500/zen-ci-toolchain:ubuntu24-bazel8.4.2`
    by default, auto-pulling from the local loopback registry when absent).
  - Detects `~/.config/zen-cache/{ca.pem,readonly.header}` (regular non-symlink files)
    and mounts them read-only into `/run/zen-cache` so the disposable container reuses
    warm K3s `zen-bazel-cache` objects via `https://127.0.0.1:30843` (`PUT` strictly `403`).
  - Mounts the bounded named Podman volume `baton-ci-bazel-repo-cache:/ci-repo-cache`
    for external source archive caching (`--repository_cache`).

Uses only the Python 3 standard library.
"""

from __future__ import annotations

import argparse
from collections.abc import Callable, Mapping
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile

DEFAULT_TOOLCHAIN_IMAGE = "127.0.0.1:30500/zen-ci-toolchain:ubuntu24-bazel8.4.2"
DEFAULT_REPO_CACHE_VOLUME = "baton-ci-bazel-repo-cache"
VALID_SCOPES: tuple[str, ...] = ("build", "test", "all")
LOOPBACK_REGISTRY_PREFIXES: tuple[str, ...] = ("127.0.0.1:30500/", "localhost:30500/")
PROXY_ENV_NAMES: tuple[str, ...] = (
    "http_proxy",
    "https_proxy",
    "HTTP_PROXY",
    "HTTPS_PROXY",
    "no_proxy",
    "NO_PROXY",
)


def _is_nonempty_regular_file(path: Path) -> bool:
    try:
        if path.is_symlink():
            return False
        st = path.stat()
        return stat.S_ISREG(st.st_mode) and st.st_size > 0
    except OSError:
        return False


def detect_readonly_cache_files(
    host_cache_dir: Path | None = None,
    *,
    env: Mapping[str, str] | None = None,
) -> tuple[Path, Path] | None:
    """Return `(ca_pem, readonly_header)` when valid host read-only credentials exist."""
    source_env = os.environ if env is None else env
    if (source_env.get("CI_ZEN_CACHE_DISABLED") or "").strip().lower() in ("1", "true", "yes"):
        return None

    if host_cache_dir is None:
        raw = (source_env.get("ZEN_CACHE_HOST_DIR") or "").strip()
        host_cache_dir = Path(raw).expanduser() if raw else (Path.home() / ".config" / "zen-cache")

    try:
        if host_cache_dir.is_symlink() or not host_cache_dir.is_dir():
            return None
    except OSError:
        return None

    ca_pem = host_cache_dir / "ca.pem"
    readonly_header = host_cache_dir / "readonly.header"
    if _is_nonempty_regular_file(ca_pem) and _is_nonempty_regular_file(readonly_header):
        return ca_pem.resolve(), readonly_header.resolve()
    return None


def ensure_container_image(
    image: str,
    *,
    run_cmd: Callable[..., subprocess.CompletedProcess[bytes]] = subprocess.run,
    env: Mapping[str, str] | None = None,
) -> bool:
    """Verify `image` exists in Podman, auto-pulling from loopback K3s registry if needed."""
    exists = run_cmd(["podman", "image", "exists", image], capture_output=True, check=False)
    if exists.returncode == 0:
        return True

    if image.startswith(LOOPBACK_REGISTRY_PREFIXES):
        pull_env = dict(os.environ if env is None else env)
        for key in ("http_proxy", "https_proxy", "HTTP_PROXY", "HTTPS_PROXY", "all_proxy", "ALL_PROXY"):
            pull_env.pop(key, None)
        pull_env["NO_PROXY"] = "127.0.0.1,localhost"
        pull_env["no_proxy"] = "127.0.0.1,localhost"
        print(f"reproduce: pulling {image} from local K3s registry...", flush=True)
        pulled = run_cmd(
            ["podman", "pull", "--tls-verify=false", image],
            env=pull_env,
            check=False,
        )
        return pulled.returncode == 0

    return False


def create_worktree_snapshot(worktree: Path, snapshot_tar: Path) -> None:
    """Archive tracked and unignored files from `worktree` into `snapshot_tar`."""
    listed = subprocess.run(
        ["git", "-C", str(worktree), "ls-files", "-z", "-co", "--exclude-standard"],
        capture_output=True,
        check=True,
    )
    subprocess.run(
        ["tar", "--null", "--no-recursion", "-C", str(worktree), "-cf", str(snapshot_tar), "--files-from", "-"],
        input=listed.stdout,
        check=True,
    )


def build_podman_run_command(
    *,
    image: str,
    scope: str,
    snapshot_tar: Path,
    readonly_cache_files: tuple[Path, Path] | None,
    repo_cache_volume: str = DEFAULT_REPO_CACHE_VOLUME,
    env: Mapping[str, str] | None = None,
) -> list[str]:
    """Construct the disposable `podman run` command line."""
    source_env = os.environ if env is None else env
    cmd: list[str] = [
        "podman",
        "run",
        "--rm",
        "--interactive",
        "--network",
        "host",
        "--memory=3g",
        "--memory-swap=3g",
        "--cpus=4",
        "--pids-limit=512",
        "--volume",
        f"{snapshot_tar}:/src.tar:ro",
    ]

    if repo_cache_volume:
        cmd.extend(
            [
                "--volume",
                f"{repo_cache_volume}:/ci-repo-cache",
                "-e",
                "CI_BAZEL_REPO_CACHE_DIR=/ci-repo-cache/bazel-repo-cache",
            ]
        )

    if readonly_cache_files is not None:
        ca_pem, readonly_header = readonly_cache_files
        cache_origin = (source_env.get("CI_ZEN_CACHE_ORIGIN") or "").strip() or "https://127.0.0.1:30843"
        cmd.extend(
            [
                "--volume",
                f"{ca_pem}:/run/zen-cache/ca.pem:ro",
                "--volume",
                f"{readonly_header}:/run/zen-cache/readonly.header:ro",
                "-e",
                f"CI_ZEN_CACHE_ORIGIN={cache_origin}",
            ]
        )

    for key in (*PROXY_ENV_NAMES, "CI_ZEN_CACHE_REQUIRED", "CI_ZEN_CACHE_DISABLED"):
        val = source_env.get(key)
        if val:
            cmd.extend(["-e", f"{key}={val}"])

    capture = source_env.get("CI_ZEN_CACHE_CAPTURE", "1")
    cmd.extend(
        [
            "-e",
            "CI_CONTAINER=1",
            "-e",
            f"CI_IMAGE={image}",
            "-e",
            f"CI_ZEN_CACHE_CAPTURE={capture}",
        ]
    )

    inner_script = (
        "mkdir -p /workspace/zen\n"
        "tar -xf /src.tar -C /workspace/zen\n"
        "export CI_WORKSPACE=/workspace/zen CI_SCRATCH=/workspace/.ci CI_RESULTS=/workspace/results\n"
        "cd /workspace/zen\n"
        'bash deploy/ci/checks.sh "$1"\n'
        'echo "--- artifact summary (inside the disposable container) ---"\n'
        "cat /workspace/results/identity.json\n"
        "[[ -f /workspace/results/remote-cache-status.json ]] && cat /workspace/results/remote-cache-status.json\n"
        "[[ -f /workspace/results/build-cache-report.json ]] && cat /workspace/results/build-cache-report.json\n"
        "[[ -f /workspace/results/test-cache-report.json ]] && cat /workspace/results/test-cache-report.json\n"
        "[[ -f /workspace/results/test-report.json ]] && cat /workspace/results/test-report.json\n"
        "true\n"
    )

    cmd.extend([image, "bash", "-euo", "pipefail", "-c", inner_script, "bash", scope])
    return cmd


def build_parser() -> argparse.ArgumentParser:
    default_worktree = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(
        prog="reproduce.py",
        description="Reproduce ZenAgent CI inside a disposable Podman container (zero host compilation).",
    )
    parser.add_argument("scope", nargs="?", default="all", choices=VALID_SCOPES)
    parser.add_argument("worktree", nargs="?", type=Path, default=default_worktree)
    return parser


def main(argv: list[str] | None = None) -> int:
    if argv is not None and any(a not in VALID_SCOPES and not a.startswith("-") for a in argv[:1]):
        print("usage: reproduce.sh [build|test|all] [worktree]", file=sys.stderr)
        return 1

    args = build_parser().parse_args(argv)
    if shutil.which("podman") is None:
        print("reproduce: podman is required", file=sys.stderr)
        return 1

    worktree = args.worktree.resolve()
    if not worktree.is_dir():
        print(f"reproduce: worktree does not exist: {worktree}", file=sys.stderr)
        return 1

    image = (os.environ.get("CI_IMAGE_TAG") or "").strip() or DEFAULT_TOOLCHAIN_IMAGE
    if not ensure_container_image(image):
        print(f"reproduce: missing image {image}; pull or build it with:", file=sys.stderr)
        print(f"  NO_PROXY=127.0.0.1,localhost podman pull --tls-verify=false {DEFAULT_TOOLCHAIN_IMAGE}", file=sys.stderr)
        print(f"  # or: podman build --network host -t {image} -f deploy/ci/Containerfile .", file=sys.stderr)
        return 1

    readonly_files = detect_readonly_cache_files()
    if readonly_files is not None:
        print("reproduce: mounting read-only K3s zen-bazel-cache credentials (https://127.0.0.1:30843)", flush=True)
    else:
        print("reproduce: ~/.config/zen-cache/{ca.pem,readonly.header} not found; running without remote cache", flush=True)

    repo_volume = os.environ.get("CI_BAZEL_REPO_CACHE_VOLUME", DEFAULT_REPO_CACHE_VOLUME).strip()

    fd, snapshot_str = tempfile.mkstemp(prefix="zen-ci-snapshot-", suffix=".tar")
    os.close(fd)
    snapshot = Path(snapshot_str)
    try:
        create_worktree_snapshot(worktree, snapshot)
        short_sha_res = subprocess.run(
            ["git", "-C", str(worktree), "rev-parse", "--short", "HEAD"],
            capture_output=True,
            text=True,
            check=False,
        )
        short_sha = short_sha_res.stdout.strip() if short_sha_res.returncode == 0 else "unknown"
        size_kib = max(1, snapshot.stat().st_size // 1024)
        print(f"reproduce: snapshot {size_kib}KiB from {worktree}@{short_sha}", flush=True)

        cmd = build_podman_run_command(
            image=image,
            scope=args.scope,
            snapshot_tar=snapshot,
            readonly_cache_files=readonly_files,
            repo_cache_volume=repo_volume,
        )
        completed = subprocess.run(cmd, check=False)
        return completed.returncode
    finally:
        try:
            snapshot.unlink()
        except OSError:
            pass


if __name__ == "__main__":
    raise SystemExit(main())
