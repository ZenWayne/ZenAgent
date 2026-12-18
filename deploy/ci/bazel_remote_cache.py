#!/usr/bin/env python3
"""Configure and audit K3s shared `zen-bazel-cache` for ZenAgent Bazel builds.

Responsibilities:
  - Verify immutable C++ toolchain inventory (`/opt/zen-ci-toolchain/packages.txt`)
    and read `/opt/zen-ci-toolchain/cxx-abi.sha256` to build the cross-repo cache
    namespace `/zen-linux-amd64-<cxx_abi_sha256>`.
  - Support two strict authentication modes:
      1. Forgejo Actions OIDC (`CI_ZEN_CACHE_CA_B64` + `ACTIONS_ID_TOKEN_REQUEST_*`)
         with `PUT` upload enabled only for protected `master`/`main` pushes and
         verified Merge Queue `pre_merge` heads (`refs/pre-merge/pr-*`).
      2. Local disposable container read-only mount (`/run/zen-cache/{ca.pem,readonly.header}`)
         connecting to `https://127.0.0.1:30843` with `--remote_upload_local_results=false`.
  - Enforce an anti-poisoning `PUT` probe asserting `HTTP 403` whenever the active
    credential must be read-only at the Envoy gateway.
  - Lock `--nocache_test_results` and `--modify_execution_info=^TestRunner$=+no-cache`
    so unit test results are never cached or served from remote cache.
  - Summarize Bazel `--execution_log_json_file` records (`CppCompile` / `CppLink`
    remote hit rates and zero cached `TestRunner` spawns).

Uses only the Python 3 standard library.
"""

from __future__ import annotations

import argparse
import base64
from collections.abc import Callable, Mapping
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile
from urllib.parse import urlsplit, urlunsplit

CACHE_AUDIENCE = "zen-bazel-ci-cache"
DEFAULT_TOOLCHAIN_DIR = Path("/opt/zen-ci-toolchain")
DEFAULT_LOCAL_CACHE_DIR = Path("/run/zen-cache")
DEFAULT_JAVA_CACERTS = Path("/etc/ssl/certs/java/cacerts")

DEFAULT_LOCAL_ORIGIN = "https://127.0.0.1:30843"
DEFAULT_PODMAN_CI_ORIGIN = "https://host.containers.internal:30843"
DEFAULT_K3S_CI_ORIGIN = "https://zen-bazel-cache.vm-local-infra.svc.cluster.local:8443"

ALLOWED_CACHE_HOSTS: frozenset[str] = frozenset(
    {
        "127.0.0.1",
        "localhost",
        "host.containers.internal",
        "zen-bazel-cache",
        "zen-bazel-cache.vm-local-infra",
        "zen-bazel-cache.vm-local-infra.svc",
        "zen-bazel-cache.vm-local-infra.svc.cluster.local",
    }
)
ALLOWED_REPOSITORIES: frozenset[str] = frozenset({"wayne/zenagent", "wayne/zen"})
PROTECTED_BRANCH_REFS: frozenset[str] = frozenset({"refs/heads/master", "refs/heads/main"})

_HEX64_RE = re.compile(r"^[0-9a-f]{64}$")
_SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
_JWT_RE = re.compile(r"^[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+$")
_REQUEST_TOKEN_RE = re.compile(r"^[A-Za-z0-9._~+/=-]+$")
_WORKFLOW_REF_RE = re.compile(
    r"^wayne/(?:zenagent|zen)/\.forgejo/workflows/quality\.yml@refs/heads/(?:master|main)$"
)
_SUB_CLAIM_RE = re.compile(
    r"^repo:(?:wayne|wayne-[0-9]+)/(?:zenagent|zen)(?:-[0-9]+)?:ref:refs/heads/(?:master|main)$"
)

TRACKED_MNEMONICS: tuple[str, ...] = (
    "CppCompile",
    "CppLink",
    "ProtoCompile",
    "KotlinCompile",
    "TestRunner",
)


class CacheError(Exception):
    """Base error for remote cache configuration or verification failures."""


class CacheUnavailableError(CacheError):
    """Raised when remote cache prerequisites are absent or backend is unreachable."""


class CacheConfigError(CacheError):
    """Raised on explicit invalid configuration that must fail closed."""


class CacheSecurityError(CacheError):
    """Raised when read-only RBAC boundaries or test non-caching invariants fail."""


@dataclass(frozen=True)
class CacheEndpoint:
    origin: str
    host: str
    port: int
    cxx_abi_sha256: str

    @property
    def netloc(self) -> str:
        return f"{self.host}:{self.port}"

    @property
    def url(self) -> str:
        return f"{self.origin}/zen-linux-amd64-{self.cxx_abi_sha256}"


def write_private_file(path: Path, content: bytes, mode: int = 0o600) -> None:
    """Create a new private file with exact permissions (refusing pre-existing paths)."""
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode)
    with os.fdopen(fd, "wb") as handle:
        handle.write(content)


def _is_nonempty_regular_file(path: Path) -> bool:
    try:
        if path.is_symlink():
            return False
        st = path.stat()
        return stat.S_ISREG(st.st_mode) and st.st_size > 0
    except OSError:
        return False


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _sha256_file(path: Path) -> str:
    hasher = hashlib.sha256()
    with path.open("rb") as handle:
        while True:
            chunk = handle.read(65536)
            if not chunk:
                break
            hasher.update(chunk)
    return hasher.hexdigest()


def decode_jwt_claims_unverified(token: str) -> dict[str, object]:
    """Decode base64url JWT payload claims for client-side Envoy policy alignment.

    Envoy performs cryptographic RS256 verification against Forgejo/local JWKS;
    the client inspects payload claims only to decide upload eligibility and
    whether Envoy must deny `PUT` probes with `403`.
    """
    cleaned = token.strip()
    if not _JWT_RE.fullmatch(cleaned):
        raise CacheConfigError("malformed JWT format")
    parts = cleaned.split(".")
    payload_b64 = parts[1]
    padded = payload_b64 + "=" * (-len(payload_b64) % 4)
    try:
        raw = base64.urlsafe_b64decode(padded.encode("ascii"))
        claims = json.loads(raw.decode("utf-8"))
    except (ValueError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise CacheConfigError(f"invalid JWT payload encoding: {exc}") from exc
    if not isinstance(claims, dict):
        raise CacheConfigError("JWT payload must be a JSON object")
    return claims


def resolve_cache_origin(
    *,
    mode: str,
    env: Mapping[str, str],
) -> tuple[str, str, int]:
    """Resolve and validate `(origin, host, port)` for `zen-bazel-cache`."""
    raw = (env.get("CI_ZEN_CACHE_ORIGIN") or "").strip()
    if not raw:
        if mode == "local_readonly":
            raw = DEFAULT_LOCAL_ORIGIN
        elif (env.get("KUBERNETES_SERVICE_HOST") or "").strip():
            raw = DEFAULT_K3S_CI_ORIGIN
        else:
            raw = DEFAULT_PODMAN_CI_ORIGIN

    parsed = urlsplit(raw)
    if (
        parsed.scheme != "https"
        or parsed.username is not None
        or parsed.password is not None
        or parsed.path not in ("", "/")
        or parsed.query
        or parsed.fragment
    ):
        raise CacheConfigError(
            f"CI_ZEN_CACHE_ORIGIN must be https://<host>:<port> without path/query: {raw!r}"
        )
    host = (parsed.hostname or "").strip().lower()
    try:
        port = parsed.port
    except ValueError as exc:
        raise CacheConfigError(f"invalid port in CI_ZEN_CACHE_ORIGIN {raw!r}: {exc}") from exc
    if not host or host not in ALLOWED_CACHE_HOSTS:
        raise CacheConfigError(
            f"cache host {host!r} is not in allowed SAN whitelist {sorted(ALLOWED_CACHE_HOSTS)}"
        )
    resolved_port = 443 if port is None else port
    if not (1 <= resolved_port <= 65535):
        raise CacheConfigError(f"cache port out of range: {resolved_port}")
    return f"https://{host}:{resolved_port}", host, resolved_port


def read_and_verify_toolchain_abi(
    toolchain_dir: Path = DEFAULT_TOOLCHAIN_DIR,
    *,
    dpkg_query_fn: Callable[[], bytes] | None = None,
) -> str:
    """Verify container package inventory and return the 64-hex `cxx-abi.sha256`."""
    packages_file = toolchain_dir / "packages.txt"
    abi_file = toolchain_dir / "cxx-abi.sha256"
    abi_inputs_file = toolchain_dir / "cxx-abi-inputs.txt"

    if not _is_nonempty_regular_file(packages_file) or not _is_nonempty_regular_file(abi_file):
        raise CacheUnavailableError(
            f"toolchain metadata missing under {toolchain_dir} (expected packages.txt and cxx-abi.sha256)"
        )

    abi_sha = abi_file.read_text(encoding="utf-8").strip().lower()
    if not _HEX64_RE.fullmatch(abi_sha):
        raise CacheConfigError(f"invalid cxx-abi.sha256 digest in {abi_file}: {abi_sha!r}")

    if abi_inputs_file.exists():
        if not _is_nonempty_regular_file(abi_inputs_file):
            raise CacheConfigError(f"invalid cxx-abi-inputs.txt at {abi_inputs_file}")
        if _sha256_file(abi_inputs_file) != abi_sha:
            raise CacheConfigError("cxx-abi.sha256 does not match cxx-abi-inputs.txt checksum")

    query = dpkg_query_fn
    if query is None:
        def _default_dpkg() -> bytes:
            return subprocess.check_output(
                ["dpkg-query", "-W", "-f=${binary:Package}=${Version}\n"],
                timeout=15,
            )
        query = _default_dpkg

    raw_packages = query()
    sorted_inventory = b"\n".join(sorted(line for line in raw_packages.splitlines() if line)) + b"\n"
    if _sha256_bytes(sorted_inventory) != _sha256_file(packages_file):
        raise CacheConfigError(
            "running container dpkg inventory differs from /opt/zen-ci-toolchain/packages.txt"
        )
    return abi_sha


def fetch_oidc_cache_token(
    request_url: str,
    request_token: str,
    temp_dir: Path,
    *,
    run_cmd: Callable[..., subprocess.CompletedProcess[bytes]] | None = None,
) -> str:
    """Fetch an OIDC JWT (`aud=zen-bazel-ci-cache`) from Forgejo Actions."""
    if not _REQUEST_TOKEN_RE.fullmatch(request_token):
        raise CacheConfigError("ACTIONS_ID_TOKEN_REQUEST_TOKEN contains unexpected characters")

    parsed = urlsplit(request_url)
    if parsed.scheme not in ("http", "https") or not parsed.netloc:
        raise CacheConfigError("ACTIONS_ID_TOKEN_REQUEST_URL must be an http(s) URL")
    query = f"{parsed.query}&" if parsed.query else ""
    full_url = urlunsplit(parsed._replace(query=f"{query}audience={CACHE_AUDIENCE}"))

    req_header = temp_dir / "oidc-request.header"
    write_private_file(req_header, f"Authorization: Bearer {request_token}\n".encode("ascii"))
    runner = subprocess.run if run_cmd is None else run_cmd
    noproxy_args = ["--noproxy", parsed.hostname] if parsed.hostname else []
    try:
        res = runner(
            [
                "curl",
                "--fail",
                "--silent",
                "--show-error",
                "--connect-timeout",
                "5",
                "--max-time",
                "15",
                *noproxy_args,
                "--header",
                f"@{req_header}",
                full_url,
            ],
            capture_output=True,
            check=False,
            timeout=20,
        )
    finally:
        try:
            req_header.unlink()
        except OSError:
            pass

    if res.returncode != 0:
        raise CacheUnavailableError(
            f"failed to request Forgejo OIDC token (curl exit {res.returncode})"
        )
    try:
        payload = json.loads(res.stdout.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise CacheUnavailableError(f"invalid OIDC token JSON response: {exc}") from exc

    token = payload.get("value") if isinstance(payload, dict) else None
    if not isinstance(token, str) or not _JWT_RE.fullmatch(token.strip()):
        raise CacheUnavailableError("OIDC token response did not return a valid JWT")
    return token.strip()


def envoy_claims_allow_put(claims: Mapping[str, object]) -> bool:
    """Return True iff `claims` match Envoy's `protected_master_push` or `merge_queue_pre_merge` RBAC."""
    repo = str(claims.get("repository") or "")
    workflow_ref = str(claims.get("workflow_ref") or "")
    event_name = str(claims.get("event_name") or "")
    ref = str(claims.get("ref") or "")
    ref_protected = str(claims.get("ref_protected") or "").lower()
    sub = str(claims.get("sub") or "")

    return (
        repo in ALLOWED_REPOSITORIES
        and ref in PROTECTED_BRANCH_REFS
        and ref_protected == "true"
        and event_name in {"push", "workflow_dispatch"}
        and bool(_WORKFLOW_REF_RE.fullmatch(workflow_ref))
        and bool(_SUB_CLAIM_RE.fullmatch(sub))
    )


def verify_pre_merge_head_ref(
    workspace: Path,
    head_sha: str,
    *,
    env: Mapping[str, str],
    run_cmd: Callable[..., subprocess.CompletedProcess[str]] | None = None,
) -> bool:
    """Verify whether `head_sha` is an active Merge Queue head (`refs/pre-merge/pr-*`) on Forgejo."""
    normalized_sha = head_sha.strip().lower()
    if not _SHA40_RE.fullmatch(normalized_sha):
        return False

    cmd_env = dict(env)
    cmd_env["GIT_TERMINAL_PROMPT"] = "0"
    token = (cmd_env.get("FORGEJO_FETCH_TOKEN") or cmd_env.get("GH_TOKEN") or "").strip()
    server_url = (cmd_env.get("FORGEJO_SERVER_URL") or cmd_env.get("GITHUB_SERVER_URL") or "").strip().rstrip("/")
    if token and server_url:
        auth_b64 = base64.b64encode(f"oauth2:{token}".encode("utf-8")).decode("ascii")
        cmd_env["GIT_CONFIG_COUNT"] = "1"
        cmd_env["GIT_CONFIG_KEY_0"] = f"http.{server_url}/.extraheader"
        cmd_env["GIT_CONFIG_VALUE_0"] = f"Authorization: Basic {auth_b64}"

    runner = subprocess.run if run_cmd is None else run_cmd
    try:
        res = runner(
            ["git", "-C", str(workspace), "ls-remote", "--", "origin", "refs/pre-merge/pr-*"],
            capture_output=True,
            text=True,
            check=False,
            env=cmd_env,
            timeout=20,
        )
    except (OSError, subprocess.SubprocessError):
        return False
    if res.returncode != 0:
        return False

    for line in (res.stdout or "").splitlines():
        parts = line.strip().split("\t")
        if len(parts) == 2 and parts[1].startswith("refs/pre-merge/pr-"):
            if parts[0].strip().lower() == normalized_sha:
                return True
    return False


def evaluate_upload_policy(
    *,
    mode: str,
    env: Mapping[str, str],
    workspace_head_sha: str,
    jwt_claims: Mapping[str, object],
    pre_merge_head_verified: bool = False,
) -> tuple[bool, bool, str]:
    """Return `(upload_allowed, should_probe_403, policy_reason)`."""
    if mode != "oidc":
        return False, True, "local_readonly_token"

    envoy_writable = envoy_claims_allow_put(jwt_claims)
    if not envoy_writable:
        event_name = str(jwt_claims.get("event_name") or env.get("GITHUB_EVENT_NAME") or "unknown")
        ref = str(jwt_claims.get("ref") or env.get("GITHUB_REF") or "unknown")
        return False, True, f"readonly_oidc({event_name}:{ref})"

    repo = (env.get("GITHUB_REPOSITORY") or "").strip()
    ref = (env.get("GITHUB_REF") or "").strip()
    event_name = (env.get("GITHUB_EVENT_NAME") or "").strip()
    github_sha = (env.get("GITHUB_SHA") or "").strip().lower()
    head_sha = workspace_head_sha.strip().lower()

    if repo not in ALLOWED_REPOSITORIES or ref not in PROTECTED_BRANCH_REFS or not _SHA40_RE.fullmatch(head_sha):
        return False, False, "client_guard_env_mismatch"

    if event_name == "push":
        if head_sha == github_sha:
            return True, False, f"protected_push({ref})"
        return False, False, "client_guard_push_sha_mismatch"

    if event_name == "workflow_dispatch":
        if head_sha == github_sha:
            return True, False, f"protected_branch_dispatch({ref})"
        if pre_merge_head_verified:
            return True, False, f"merge_queue_pre_merge({ref})"
        return False, False, "client_guard_unverified_dispatch_source_ref"

    return False, False, f"client_guard_event({event_name})"


def probe_cache_gateway(
    *,
    endpoint: CacheEndpoint,
    ca_path: Path,
    auth_header_path: Path,
    expect_put_403: bool,
    run_cmd: Callable[..., subprocess.CompletedProcess[bytes]] | None = None,
) -> bool:
    """Verify TLS + auth via `HEAD`, and when `expect_put_403` is True assert `PUT` is `403`."""
    runner = subprocess.run if run_cmd is None else run_cmd
    zero_key = "0" * 64
    base_curl = [
        "curl",
        "--silent",
        "--show-error",
        "--output",
        "/dev/null",
        "--write-out",
        "%{http_code}",
        "--connect-timeout",
        "5",
        "--max-time",
        "12",
        "--noproxy",
        endpoint.host,
        "--cacert",
        str(ca_path),
        "--header",
        f"@{auth_header_path}",
    ]

    head_res = runner(
        [*base_curl, "--head", f"{endpoint.url}/cas/{zero_key}"],
        capture_output=True,
        check=False,
        timeout=15,
    )
    head_code = head_res.stdout.decode("ascii", errors="replace").strip()
    if head_res.returncode != 0 or head_code not in ("200", "404"):
        raise CacheUnavailableError(
            f"remote cache HEAD probe failed (curl_rc={head_res.returncode}, http={head_code or 'none'})"
        )

    if not expect_put_403:
        return False

    for kind in ("ac", "cas"):
        # Invalid single-byte payload prevents an accidentally permissive backend
        # from storing a valid zero-digest entry while testing Envoy RBAC.
        put_res = runner(
            [*base_curl, "--request", "PUT", "--data-binary", "@-", f"{endpoint.url}/{kind}/{zero_key}"],
            input=b"\x80",
            capture_output=True,
            check=False,
            timeout=15,
        )
        put_code = put_res.stdout.decode("ascii", errors="replace").strip()
        if re.fullmatch(r"5[0-9]{2}", put_code):
            raise CacheUnavailableError(
                f"remote cache PUT probe hit gateway/backend {put_code} on {kind}"
            )
        if put_res.returncode != 0 or put_code != "403":
            raise CacheSecurityError(
                f"read-only cache anti-poisoning PUT probe was not denied for {kind} "
                f"(curl_rc={put_res.returncode}, HTTP {put_code or 'none'})"
            )
    return True


def _build_credential_helper_source(expected_host: str, expected_port: int) -> bytes:
    script = f"""#!/usr/bin/env python3
import base64
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time
from urllib.parse import urlsplit, urlunsplit

EXPECTED_HOST = "{expected_host}"
EXPECTED_PORT = {expected_port}
AUDIENCE = "{CACHE_AUDIENCE}"
JWT_RE = re.compile(r"^[A-Za-z0-9_-]+\\.[A-Za-z0-9_-]+\\.[A-Za-z0-9_-]+$")


def _jwt_exp(token: str) -> int:
    parts = token.split(".")
    if len(parts) != 3:
        return 0
    padded = parts[1] + "=" * (-len(parts[1]) % 4)
    try:
        claims = json.loads(base64.urlsafe_b64decode(padded.encode("ascii")).decode("utf-8"))
        exp = claims.get("exp") if isinstance(claims, dict) else 0
        return int(exp) if isinstance(exp, (int, float)) else 0
    except Exception:
        return 0


def _refresh_oidc(auth_dir: Path) -> str:
    mint_cfg_path = auth_dir / "oidc-mint.json"
    if not mint_cfg_path.is_file():
        return ""
    cfg = json.loads(mint_cfg_path.read_text(encoding="utf-8"))
    req_url = str(cfg.get("request_url") or "")
    req_token = str(cfg.get("request_token") or "")
    if not req_url or not req_token:
        return ""
    parsed = urlsplit(req_url)
    query = f"{{parsed.query}}&" if parsed.query else ""
    full_url = urlunsplit(parsed._replace(query=f"{{query}}audience={{AUDIENCE}}"))
    noproxy_args = ["--noproxy", parsed.hostname] if parsed.hostname else []
    tmp_hdr = auth_dir / f"oidc-req-{{os.getpid()}}.header"
    fd = os.open(tmp_hdr, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "wb") as handle:
        handle.write(f"Authorization: Bearer {{req_token}}\\n".encode("ascii"))
    try:
        out = subprocess.check_output(
            [
                "curl", "--fail", "--silent", "--show-error",
                "--connect-timeout", "5", "--max-time", "15",
                *noproxy_args,
                "--header", f"@{{tmp_hdr}}", full_url,
            ],
            timeout=20,
        )
    finally:
        try:
            tmp_hdr.unlink()
        except OSError:
            pass
    payload = json.loads(out.decode("utf-8"))
    tok = payload.get("value") if isinstance(payload, dict) else None
    if isinstance(tok, str) and JWT_RE.fullmatch(tok.strip()):
        cleaned = tok.strip()
        tmp_auth = auth_dir / f"cache-auth-{{os.getpid()}}.tmp"
        fd2 = os.open(tmp_auth, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd2, "wb") as handle:
            handle.write(f"Authorization: Bearer {{cleaned}}\\n".encode("ascii"))
        tmp_auth.replace(auth_dir / "cache-auth.header")
        return cleaned
    return ""


PREFIX = "Authorization: Bearer "
uri = urlsplit(json.load(sys.stdin)["uri"])
headers = {{}}
try:
    uri_port = 443 if uri.port is None else uri.port
except ValueError:
    uri_port = -1
if (uri.scheme, (uri.hostname or "").lower(), uri_port) == ("https", EXPECTED_HOST, EXPECTED_PORT):
    here = Path(__file__).resolve().parent
    raw = (here / "cache-auth.header").read_text(encoding="ascii").strip()
    token = raw[len(PREFIX):].strip() if raw.startswith(PREFIX) else ""
    exp = _jwt_exp(token) if token else 0
    if (not token or (exp > 0 and time.time() + 120 >= exp)) and (here / "oidc-mint.json").is_file():
        try:
            refreshed = _refresh_oidc(here)
            if refreshed:
                token = refreshed
        except Exception:
            pass
    if token:
        headers["Authorization"] = [f"Bearer {{token}}"]
json.dump({{"headers": headers}}, sys.stdout)
"""
    return script.encode("ascii")


def _create_java_truststore(
    *,
    ca_path: Path,
    truststore_path: Path,
    alias: str,
    java_cacerts: Path = DEFAULT_JAVA_CACERTS,
    run_cmd: Callable[..., subprocess.CompletedProcess[bytes]] | None = None,
) -> bool:
    if not _is_nonempty_regular_file(java_cacerts) or shutil.which("keytool") is None:
        return False
    shutil.copyfile(java_cacerts, truststore_path)
    truststore_path.chmod(0o600)
    runner = subprocess.run if run_cmd is None else run_cmd
    res = runner(
        [
            "keytool",
            "-importcert",
            "-noprompt",
            "-alias",
            alias,
            "-file",
            str(ca_path),
            "-keystore",
            str(truststore_path),
            "-storepass",
            "changeit",
        ],
        capture_output=True,
        check=False,
        timeout=20,
    )
    if res.returncode != 0:
        raise CacheUnavailableError(f"keytool failed to import cache CA (exit {res.returncode})")
    return True


def configure_remote_cache(
    *,
    workspace: Path,
    scratch: Path,
    bazelrc_out: Path,
    status_out: Path | None = None,
    env: Mapping[str, str] | None = None,
    toolchain_dir: Path | None = None,
    local_cache_dir: Path | None = None,
    java_cacerts: Path = DEFAULT_JAVA_CACERTS,
    dpkg_query_fn: Callable[[], bytes] | None = None,
    run_cmd: Callable[..., subprocess.CompletedProcess[bytes]] | None = None,
    pre_merge_verify_fn: Callable[[], bool] | None = None,
) -> dict[str, object]:
    """Configure remote cache credentials and emit `bazelrc_out` + structured status dict."""
    source_env = os.environ if env is None else env
    required = (source_env.get("CI_ZEN_CACHE_REQUIRED") or "").strip().lower() in ("1", "true", "yes")
    disabled = (source_env.get("CI_ZEN_CACHE_DISABLED") or "").strip().lower() in ("1", "true", "yes")

    bazelrc_out.parent.mkdir(parents=True, exist_ok=True)
    # Always lock test non-caching even when remote cache is disabled/unavailable.
    locked_lines = [
        "test --nocache_test_results",
        "test --modify_execution_info=^TestRunner$=+no-cache",
    ]

    def _emit_disabled(reason: str) -> dict[str, object]:
        bazelrc_out.write_text("\n".join(locked_lines) + "\n", encoding="utf-8")
        os.chmod(bazelrc_out, 0o600)
        status_payload: dict[str, object] = {
            "schema_version": 1,
            "enabled": False,
            "mode": "none",
            "origin": "",
            "endpoint": "",
            "cxx_abi_sha256": "",
            "upload": False,
            "readonly_probe_403": False,
            "reason": reason,
        }
        if status_out is not None:
            status_out.parent.mkdir(parents=True, exist_ok=True)
            status_out.write_text(json.dumps(status_payload, indent=2) + "\n", encoding="utf-8")
        return status_payload

    if disabled:
        if required:
            raise CacheConfigError("CI_ZEN_CACHE_DISABLED and CI_ZEN_CACHE_REQUIRED cannot both be set")
        return _emit_disabled("disabled_by_env")

    resolved_toolchain_dir = toolchain_dir or Path(
        (source_env.get("CI_ZEN_TOOLCHAIN_DIR") or "").strip() or str(DEFAULT_TOOLCHAIN_DIR)
    )
    resolved_local_dir = local_cache_dir or Path(
        (source_env.get("CI_ZEN_CACHE_LOCAL_DIR") or "").strip() or str(DEFAULT_LOCAL_CACHE_DIR)
    )

    ca_b64 = (source_env.get("CI_ZEN_CACHE_CA_B64") or "").strip()
    oidc_url = (source_env.get("ACTIONS_ID_TOKEN_REQUEST_URL") or "").strip()
    oidc_token = (source_env.get("ACTIONS_ID_TOKEN_REQUEST_TOKEN") or "").strip()

    local_ca = resolved_local_dir / "ca.pem"
    local_header = resolved_local_dir / "readonly.header"
    has_oidc_inputs = bool(ca_b64 and oidc_url and oidc_token)
    has_local_inputs = _is_nonempty_regular_file(local_ca) and _is_nonempty_regular_file(local_header)

    if not has_oidc_inputs and not has_local_inputs:
        reason = "missing_oidc_or_local_credentials"
        if required:
            raise CacheUnavailableError(f"remote cache required but unavailable: {reason}")
        return _emit_disabled(reason)

    mode = "oidc" if has_oidc_inputs else "local_readonly"

    try:
        abi_sha = read_and_verify_toolchain_abi(resolved_toolchain_dir, dpkg_query_fn=dpkg_query_fn)
        origin, host, port = resolve_cache_origin(mode=mode, env=source_env)
        endpoint = CacheEndpoint(origin=origin, host=host, port=port, cxx_abi_sha256=abi_sha)

        scratch.mkdir(parents=True, exist_ok=True)
        auth_dir = Path(tempfile.mkdtemp(prefix="zen-cache-", dir=scratch))
        os.chmod(auth_dir, 0o700)

        ca_file = auth_dir / "cache-ca.pem"
        auth_header_file = auth_dir / "cache-auth.header"

        if mode == "oidc":
            if len(ca_b64) > 32768:
                raise CacheConfigError("CI_ZEN_CACHE_CA_B64 exceeds maximum allowed size (32 KiB)")
            try:
                ca_bytes = base64.b64decode(ca_b64.replace("\n", "").replace("\r", ""), validate=True)
            except ValueError as exc:
                raise CacheConfigError(f"invalid base64 in CI_ZEN_CACHE_CA_B64: {exc}") from exc
            if b"BEGIN CERTIFICATE" not in ca_bytes:
                raise CacheConfigError("CI_ZEN_CACHE_CA_B64 is not a PEM certificate")
            write_private_file(ca_file, ca_bytes)
            jwt_token = fetch_oidc_cache_token(oidc_url, oidc_token, auth_dir, run_cmd=run_cmd)
            jwt_claims = decode_jwt_claims_unverified(jwt_token)
            write_private_file(auth_header_file, f"Authorization: Bearer {jwt_token}\n".encode("ascii"))
            write_private_file(
                auth_dir / "oidc-mint.json",
                json.dumps({"request_url": oidc_url, "request_token": oidc_token}).encode("utf-8"),
            )
        else:
            ca_bytes = local_ca.read_bytes()
            if b"BEGIN CERTIFICATE" not in ca_bytes:
                raise CacheConfigError(f"local CA file {local_ca} is not a PEM certificate")
            raw_header = local_header.read_text(encoding="utf-8").strip()
            if "\n" in raw_header or "\r" in raw_header or not raw_header.startswith("Authorization: Bearer "):
                raise CacheConfigError(f"malformed Authorization header in {local_header}")
            jwt_token = raw_header[len("Authorization: Bearer ") :].strip()
            jwt_claims = decode_jwt_claims_unverified(jwt_token)
            write_private_file(ca_file, ca_bytes)
            write_private_file(auth_header_file, f"Authorization: Bearer {jwt_token}\n".encode("ascii"))

        head_res = subprocess.run(
            ["git", "-C", str(workspace), "rev-parse", "HEAD"],
            capture_output=True,
            text=True,
            check=False,
            timeout=10,
        )
        workspace_head_sha = head_res.stdout.strip().lower() if head_res.returncode == 0 else ""

        pre_merge_ok = False
        if (
            mode == "oidc"
            and (source_env.get("GITHUB_EVENT_NAME") or "").strip() == "workflow_dispatch"
            and workspace_head_sha
            and workspace_head_sha != (source_env.get("GITHUB_SHA") or "").strip().lower()
        ):
            if pre_merge_verify_fn is not None:
                pre_merge_ok = pre_merge_verify_fn()
            else:
                pre_merge_ok = verify_pre_merge_head_ref(workspace, workspace_head_sha, env=source_env)

        upload_allowed, should_probe_403, policy_reason = evaluate_upload_policy(
            mode=mode,
            env=source_env,
            workspace_head_sha=workspace_head_sha,
            jwt_claims=jwt_claims,
            pre_merge_head_verified=pre_merge_ok,
        )

        probed_403 = probe_cache_gateway(
            endpoint=endpoint,
            ca_path=ca_file,
            auth_header_path=auth_header_file,
            expect_put_403=should_probe_403,
            run_cmd=run_cmd,
        )

        helper_path = auth_dir / "credential-helper.py"
        write_private_file(
            helper_path,
            _build_credential_helper_source(endpoint.host, endpoint.port),
            mode=0o700,
        )

        truststore_path = auth_dir / "cache-truststore.jks"
        has_truststore = _create_java_truststore(
            ca_path=ca_file,
            truststore_path=truststore_path,
            alias=endpoint.host,
            java_cacerts=java_cacerts,
            run_cmd=run_cmd,
        )

        upload_str = "true" if upload_allowed else "false"
        rc_lines: list[str] = []
        if has_truststore:
            rc_lines.append(f"startup --host_jvm_args=-Djavax.net.ssl.trustStore={truststore_path}")
        rc_lines.extend(
            [
                f"build --remote_cache={endpoint.url}",
                f"build --remote_upload_local_results={upload_str}",
                "build --remote_download_outputs=all",
                "build --remote_verify_downloads",
                f"build --tls_certificate={ca_file}",
                f"build --credential_helper={endpoint.host}={helper_path}",
                "build --credential_helper_cache_duration=3m",
                *locked_lines,
            ]
        )
        bazelrc_out.write_text("\n".join(rc_lines) + "\n", encoding="utf-8")
        os.chmod(bazelrc_out, 0o600)

        status_payload = {
            "schema_version": 1,
            "enabled": True,
            "mode": mode,
            "origin": endpoint.origin,
            "host": endpoint.host,
            "port": endpoint.port,
            "endpoint": endpoint.url,
            "cxx_abi_sha256": abi_sha,
            "upload": upload_allowed,
            "readonly_probe_403": probed_403,
            "reason": policy_reason,
        }
        if status_out is not None:
            status_out.parent.mkdir(parents=True, exist_ok=True)
            status_out.write_text(json.dumps(status_payload, indent=2) + "\n", encoding="utf-8")
        return status_payload

    except CacheUnavailableError as exc:
        if required:
            raise
        return _emit_disabled(f"unavailable: {exc}")


def iter_execution_records(path: Path):
    """Yield spawn dictionaries from a Bazel `--execution_log_json_file` output."""
    with path.open(encoding="utf-8") as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_size > 512 * 1024 * 1024:
            raise CacheConfigError(f"invalid or oversized Bazel execution log: {path}")

        lines: list[str] = []
        size = 0
        for line in stream:
            if not lines and not line.strip():
                continue
            stripped = line.rstrip("\r\n")
            joined = stripped == "}{"
            lines.append("}\n" if joined else line)
            size += len(lines[-1])
            if size > 16 * 1024 * 1024:
                raise CacheConfigError("oversized Bazel spawn record (> 16 MiB)")
            # Only attempt JSON decoding at top-level object boundaries (`}`, `}{`,
            # or single-line NDJSON objects) so deeply nested `inputs[].digest` closing
            # braces do not trigger O(K^2) parsing on large CppCompile execution logs.
            if not joined and stripped != "}" and not (len(lines) == 1 and stripped.endswith("}")):
                continue
            try:
                record = json.loads("".join(lines))
            except json.JSONDecodeError as exc:
                raise CacheConfigError(f"malformed Bazel execution log JSON record: {exc}") from exc
            if isinstance(record, dict):
                yield record
            lines = ["{\n"] if joined else []
            size = 2 if joined else 0

        if lines:
            raise CacheConfigError("incomplete trailing record in Bazel execution log")


def summarize_execution_log(
    exec_log: Path,
    *,
    phase: str = "build",
    output_path: Path | None = None,
) -> dict[str, object]:
    """Summarize remote cache hit rates and assert zero cached `TestRunner` spawns."""
    counts: dict[str, dict[str, int]] = {}
    total_spawns = 0

    for spawn in iter_execution_records(exec_log):
        total_spawns += 1
        mnemonic = str(spawn.get("mnemonic") or "Unknown")
        runner = str(spawn.get("runner") or "")
        cache_hit = spawn.get("cacheHit") is True

        if cache_hit:
            bucket = "remote_hit" if runner == "remote cache hit" else "other_hit"
        else:
            bucket = "executed" if runner and runner != "remote cache hit" else "unknown"

        if mnemonic == "TestRunner" and cache_hit:
            target = spawn.get("targetLabel") or "<unknown>"
            raise CacheSecurityError(
                f"TestRunner spawn for {target} reported a cache hit (runner={runner!r}); "
                "unit test results must never be cached"
            )

        if mnemonic in TRACKED_MNEMONICS:
            entry = counts.setdefault(
                mnemonic,
                {"remote_hit": 0, "other_hit": 0, "executed": 0, "unknown": 0},
            )
            entry[bucket] += 1

    cpp_remote_hits = sum(counts.get(m, {}).get("remote_hit", 0) for m in ("CppCompile", "CppLink"))
    cpp_total = sum(
        sum(counts.get(m, {}).values())
        for m in ("CppCompile", "CppLink")
    )
    hit_rate = round((cpp_remote_hits / cpp_total) * 100.0, 2) if cpp_total > 0 else 0.0

    report: dict[str, object] = {
        "schema_version": 1,
        "phase": phase,
        "total_spawns": total_spawns,
        "counts": counts,
        "cpp_remote_hits": cpp_remote_hits,
        "cpp_total": cpp_total,
        "cpp_remote_hit_rate_percent": hit_rate,
    }
    if output_path is not None:
        output_path.parent.mkdir(parents=True, exist_ok=True)
        output_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return report


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="bazel_remote_cache.py",
        description="Configure and summarize K3s shared zen-bazel-cache for ZenAgent.",
    )
    sub = parser.add_subparsers(dest="subcommand", required=True)

    cfg = sub.add_parser("configure", help="Configure remote cache credentials and write bazelrc.")
    cfg.add_argument("--workspace", type=Path, required=True)
    cfg.add_argument("--scratch", type=Path, required=True)
    cfg.add_argument("--bazelrc-out", type=Path, required=True)
    cfg.add_argument("--status-out", type=Path, default=None)

    summ = sub.add_parser("summarize", help="Summarize Bazel execution log cache hits.")
    summ.add_argument("--exec-log", type=Path, required=True)
    summ.add_argument("--phase", choices=("build", "test", "coverage"), default="build")
    summ.add_argument("--output", type=Path, default=None)

    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        if args.subcommand == "configure":
            result = configure_remote_cache(
                workspace=args.workspace.resolve(),
                scratch=args.scratch.resolve(),
                bazelrc_out=args.bazelrc_out.resolve(),
                status_out=args.status_out.resolve() if args.status_out else None,
            )
            print(json.dumps(result, ensure_ascii=False))
            return 0

        if args.subcommand == "summarize":
            report = summarize_execution_log(
                args.exec_log.resolve(),
                phase=args.phase,
                output_path=args.output.resolve() if args.output else None,
            )
            print(json.dumps(report, ensure_ascii=False))
            return 0
    except CacheSecurityError as exc:
        print(f"zen remote cache security violation: {exc}", file=sys.stderr)
        return 2
    except CacheError as exc:
        print(f"zen remote cache error: {exc}", file=sys.stderr)
        return 1
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
