#!/usr/bin/env python3
"""Write ZenAgent CI `identity.json` with container image ID/digest metadata.

Uses only the Python 3 standard library. Resolves image identity in order:
1. Podman `/run/.containerenv` `imageid` field;
2. Explicit `CI_IMAGE_DIGEST` / `CI_IMAGE_ID` environment variables;
3. Deterministic SHA-256 fingerprint of the container's immutable toolchain
   (`/etc/os-release`, `/var/lib/dpkg/status`, `/usr/local/bin/bazel`,
   `/usr/local/bin/node`) when Docker-compat runners create an empty
   `/run/.containerenv`.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
from typing import Any

_HEX64_RE = re.compile(r"^[0-9a-f]{64}$")
_CONTAINERENV_LINE_RE = re.compile(r'^([A-Za-z_][A-Za-z0-9_]*)=(.*)$')
_DEFAULT_FINGERPRINT_PATHS: tuple[Path, ...] = (
    Path("/etc/os-release"),
    Path("/var/lib/dpkg/status"),
    Path("/usr/local/bin/bazel"),
    Path("/usr/local/bin/node"),
)


def parse_containerenv(path: Path = Path("/run/.containerenv")) -> dict[str, str]:
    """Parse Podman's `/run/.containerenv` key=value lines."""
    if not path.is_file():
        return {}
    try:
        raw = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return {}
    values: dict[str, str] = {}
    for line in raw.splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        match = _CONTAINERENV_LINE_RE.match(stripped)
        if not match:
            continue
        key, val = match.group(1), match.group(2).strip()
        if len(val) >= 2 and val[0] == val[-1] and val[0] in ("'", '"'):
            val = val[1:-1]
        values[key] = val
    return values


def compute_toolchain_fingerprint(paths: tuple[Path, ...] = _DEFAULT_FINGERPRINT_PATHS) -> str:
    """Compute a deterministic 64-hex SHA-256 digest of immutable image files."""
    hasher = hashlib.sha256()
    hashed_any = False
    for path in paths:
        if not path.is_file():
            continue
        try:
            hasher.update(str(path).encode("utf-8"))
            hasher.update(b"\x00")
            with path.open("rb") as handle:
                while True:
                    chunk = handle.read(1024 * 1024)
                    if not chunk:
                        break
                    hasher.update(chunk)
            hasher.update(b"\n")
            hashed_any = True
        except OSError:
            continue
    return hasher.hexdigest() if hashed_any else ""


def resolve_image_identity(
    *,
    env: dict[str, str] | None = None,
    containerenv_path: Path = Path("/run/.containerenv"),
    fingerprint_paths: tuple[Path, ...] = _DEFAULT_FINGERPRINT_PATHS,
) -> tuple[str, str, str]:
    """Return `(image_id, image_digest, source)` from container metadata or fingerprint."""
    source_env = os.environ if env is None else env
    meta = parse_containerenv(containerenv_path)

    meta_id = (meta.get("imageid") or "").strip().lower()
    if meta_id.startswith("sha256:"):
        meta_id = meta_id[len("sha256:") :]
    if meta_id:
        digest = (source_env.get("CI_IMAGE_DIGEST") or "").strip() or (
            f"sha256:{meta_id}" if _HEX64_RE.match(meta_id) else "unknown"
        )
        return meta_id, digest, "containerenv"

    env_digest = (source_env.get("CI_IMAGE_DIGEST") or "").strip()
    env_id = (source_env.get("CI_IMAGE_ID") or "").strip().lower()
    if env_id.startswith("sha256:"):
        env_id = env_id[len("sha256:") :]
    if env_digest or env_id:
        resolved_id = env_id or (env_digest[len("sha256:") :] if env_digest.startswith("sha256:") else "unknown")
        resolved_digest = env_digest or (f"sha256:{resolved_id}" if _HEX64_RE.match(resolved_id) else "unknown")
        return resolved_id, resolved_digest, "env"

    fp = compute_toolchain_fingerprint(fingerprint_paths)
    if fp:
        return fp, f"sha256:{fp}", "toolchain_fingerprint"

    return "unknown", "unknown", "unavailable"


def build_identity(
    *,
    source_sha: str,
    configuration_sha: str,
    short_circuited: bool = False,
    short_circuit_reason: str = "",
    domains: str = "",
    env: dict[str, str] | None = None,
    containerenv_path: Path = Path("/run/.containerenv"),
    fingerprint_paths: tuple[Path, ...] = _DEFAULT_FINGERPRINT_PATHS,
) -> dict[str, Any]:
    source_env = os.environ if env is None else env
    image_id, image_digest, digest_source = resolve_image_identity(
        env=source_env,
        containerenv_path=containerenv_path,
        fingerprint_paths=fingerprint_paths,
    )
    payload: dict[str, Any] = {
        "schema_version": 1,
        "source_sha": source_sha,
        "configuration_sha": configuration_sha,
        "image": source_env.get("CI_IMAGE"),
        "image_id": image_id,
        "image_digest": image_digest,
        "image_digest_source": digest_source,
        "bazel_version": source_env.get("CI_BAZEL_VERSION"),
        "run_id": source_env.get("GITHUB_RUN_ID"),
        "job": source_env.get("GITHUB_JOB"),
        "attempt": source_env.get("GITHUB_RUN_ATTEMPT"),
    }
    if short_circuited:
        payload["short_circuited"] = True
        payload["short_circuit_reason"] = short_circuit_reason
    if domains:
        payload["domains"] = domains
    return payload


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Write ZenAgent CI identity.json.")
    parser.add_argument("--output", type=Path, required=True, help="Output path for identity.json.")
    parser.add_argument("--source-sha", required=True, help="Resolved source commit SHA.")
    parser.add_argument("--configuration-sha", required=True, help="Resolved CI configuration commit SHA.")
    parser.add_argument("--short-circuited", action="store_true", help="Mark run as short-circuited.")
    parser.add_argument("--short-circuit-reason", default="", help="Reason for short-circuiting.")
    parser.add_argument("--domains", default="", help="Classified CI domains.")
    parser.add_argument(
        "--containerenv",
        type=Path,
        default=Path("/run/.containerenv"),
        help="Path to containerenv metadata file.",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    identity = build_identity(
        source_sha=args.source_sha,
        configuration_sha=args.configuration_sha,
        short_circuited=args.short_circuited,
        short_circuit_reason=args.short_circuit_reason,
        domains=args.domains,
        containerenv_path=args.containerenv,
    )
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open("w", encoding="utf-8") as handle:
        json.dump(identity, handle, indent=2)
        handle.write("\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
