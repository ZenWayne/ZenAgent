#!/usr/bin/env bash
# Static contracts for the ZenAgent CI entry points. Runs no compiler.
#
# Used by the `classify` job of .forgejo/workflows/quality.yml and at the start of
# deploy/ci/checks.sh, so a broken CI contract fails before the expensive build.
set -euo pipefail
control=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
root=$(cd "$control/../.." && pwd)

lite_mode=0
if [[ ${1:-} == --lite ]]; then
  lite_mode=1
  export CI_ALLOW_LITE_CONTAINER=1
fi

if (( lite_mode == 0 )); then
  source "$control/container-guard.sh"
fi

die() { echo "ci contract: $*" >&2; exit 1; }

[[ -f $root/.bazelversion ]] || die '.bazelversion is missing'
pinned=$(tr -d '[:space:]' <"$root/.bazelversion")
image_bazel=$(sed -n 's/^ARG BAZEL_VERSION=\(.*\)$/\1/p' "$control/Containerfile")
[[ $image_bazel == "$pinned" ]] || die "deploy/ci/Containerfile ARG BAZEL_VERSION ($image_bazel) differs from .bazelversion ($pinned)"

if (( lite_mode == 0 )); then
  [[ $pinned == "$CI_BAZEL_VERSION" ]] || die ".bazelversion ($pinned) differs from the job image ($CI_BAZEL_VERSION)"
  actual=$(bazel --version 2>/dev/null || true)
  [[ $actual == "bazel $CI_BAZEL_VERSION" ]] || die "bazel inside the image is '$actual', expected 'bazel $CI_BAZEL_VERSION'"
  command -v lcov >/dev/null 2>&1 || die 'lcov is missing from the Bazel CI image (pipeline-standard §4)'
  # Container hardening checks (pipeline-standard §6.2)
  command -v tini >/dev/null 2>&1 || die 'tini is missing from the CI image (pipeline-standard §6.2)'
fi

[[ -d /etc/ssl/certs ]] || die 'CA certificates directory /etc/ssl/certs is missing (pipeline-standard §6.2)'

python3 - "$control/bazel-ci-config.json" <<'PY'
import json, sys
with open(sys.argv[1], encoding='utf-8') as handle:
    config = json.load(handle)
if config.get('schema_version') != 1:
    raise SystemExit('ci contract: unsupported bazel-ci-config schema_version')
for key in ('startup_options', 'build_options', 'test_options'):
    value = config.get(key)
    if not isinstance(value, list) or not all(isinstance(item, str) and item.startswith('-') for item in value):
        raise SystemExit(f'ci contract: bazel-ci-config {key} must be a list of options')
for required in ('--nocache_test_results', '--modify_execution_info=^TestRunner$=+no-cache', '--test_output=errors'):
    if required not in config['test_options']:
        raise SystemExit(f'ci contract: test options must keep {required}')
if any(opt.startswith('--disk_cache') and opt != '--disk_cache=' for opt in (*config['build_options'], *config['test_options'])):
    raise SystemExit('ci contract: persistent local --disk_cache is retired; use K3s shared zen-bazel-cache')
if 'disk_cache_max_mib' in config:
    raise SystemExit('ci contract: disk_cache_max_mib is retired; use repo_cache_max_mib')
min_disk = config.get('min_disk_gib')
if not isinstance(min_disk, int) or min_disk < 6:
    raise SystemExit('ci contract: bazel-ci-config min_disk_gib must be an integer >= 6')
min_mem = config.get('min_memory_mib')
if not isinstance(min_mem, int) or min_mem < 1536:
    raise SystemExit('ci contract: bazel-ci-config min_memory_mib must be an integer >= 1536')
warn_pct = config.get('disk_warn_percent')
hard_pct = config.get('disk_hard_limit_percent')
if not isinstance(warn_pct, int) or not isinstance(hard_pct, int) or not (50 <= warn_pct < hard_pct <= 90):
    raise SystemExit('ci contract: bazel-ci-config disk_warn_percent/disk_hard_limit_percent must satisfy 50 <= warn < hard <= 90')
repo_cache_max = config.get('repo_cache_max_mib')
if not isinstance(repo_cache_max, int) or not (256 <= repo_cache_max <= 4096):
    raise SystemExit('ci contract: bazel-ci-config repo_cache_max_mib must be an integer in [256, 4096]')
dl_conn = config.get('download_connect_timeout_ms')
dl_read = config.get('download_read_timeout_ms')
if not isinstance(dl_conn, int) or dl_conn < 1000 or not isinstance(dl_read, int) or dl_read < 5000:
    raise SystemExit('ci contract: bazel-ci-config download timeout fields are invalid')
print(f'ci contract: min_disk_gib {min_disk}, min_memory_mib {min_mem}, disk_watermark {warn_pct}%/{hard_pct}%, repo_cache_max {repo_cache_max}MiB')
PY

# The workflow used to pin its own CI_MIN_DISK_GIB, which silently overrode the
# config. One threshold, one place.
if grep -qE 'CI_MIN_DISK_GIB|CI_MIN_MEMORY_MIB' "$root"/.forgejo/workflows/*.yml; then
  die 'the workflow must not set CI_MIN_DISK_GIB/CI_MIN_MEMORY_MIB; use bazel-ci-config.json'
fi

for script in "$control"/*.sh "$root"/scripts/ops/pre-merge-gate.sh; do
  [[ -f $script ]] || continue
  bash -n "$script" || die "syntax error in ${script#"$root"/}"
done

for py_script in "$control"/*.py; do
  [[ -f $py_script ]] || continue
  python3 -m py_compile "$py_script" || die "python syntax error in ${py_script#"$root"/}"
done

# The workspace mount guard is the only thing keeping a bind-mounted host
# checkout out of the build. Exercise the predicate against fixtures: the runner
# workspace mount is expected, a workspace that is itself a mount or sits below
# any other mount is not, and mountinfo's \040 escapes must be decoded.
#
# Everything here is local to the function: this file is sourced by checks.sh
# after it has already computed its own `workspace`.
check_mount_guard() {
  local probe runner_ws build_ws guard fixture sample case_workspace case_runner
  probe=$(mktemp -d)
  runner_ws=/workspace/wayne/zenagent
  build_ws=$runner_ws/source
  printf '%s\n' \
    '22 1 0:21 / / rw,relatime - overlay overlay rw,lowerdir=/a' \
    '31 22 0:29 / /proc rw,nosuid - proc proc rw' \
    >"$probe/image-fs"
  printf '%s\n' \
    '22 1 0:21 / / rw,relatime - overlay overlay rw,lowerdir=/a' \
    "56 22 0:60 $runner_ws $runner_ws rw,relatime - ext4 /dev/nvme0n1p2 rw" \
    >"$probe/runner-workspace"
  printf '%s\n' \
    '22 1 0:21 / / rw,relatime - overlay overlay rw,lowerdir=/a' \
    "56 22 0:60 /home/wayne/tools/zen $build_ws rw,relatime - ext4 /dev/nvme0n1p2 rw" \
    >"$probe/checkout-at-workspace"
  cat "$probe/runner-workspace" >"$probe/nested-checkout"
  tail -n 1 "$probe/checkout-at-workspace" >>"$probe/nested-checkout"
  cat "$probe/checkout-at-workspace" >"$probe/nested-checkout-reversed"
  tail -n 1 "$probe/runner-workspace" >>"$probe/nested-checkout-reversed"
  printf '%s\n' \
    '22 1 0:21 / / rw,relatime - overlay overlay rw,lowerdir=/a' \
    '57 22 0:61 /mnt/scratch /mnt/scratch rw,relatime - ext4 /dev/sdb rw' \
    >"$probe/foreign-mount"
  printf '%s\n' \
    '22 1 0:21 / / rw,relatime - overlay overlay rw,lowerdir=/a' \
    '56 22 0:60 /mnt/my\040checkout /mnt/my\040checkout rw,relatime - ext4 /dev/sdb rw' \
    >"$probe/escaped-mount"

  guard="$control/container-guard.sh"
  bash "$guard" --probe "$probe/image-fs" "$build_ws" \
    || die 'mount guard rejects a workspace on the container filesystem'
  bash "$guard" --probe "$probe/runner-workspace" "$build_ws" "$runner_ws" \
    || die 'mount guard rejects a workspace inside the runner workspace mount'
  for fixture in "runner-workspace|$build_ws|" \
                 "checkout-at-workspace|$build_ws|$runner_ws" \
                 "nested-checkout|$build_ws|$runner_ws" \
                 "nested-checkout-reversed|$build_ws|$runner_ws" \
                 "nested-checkout|$build_ws/child|$runner_ws" \
                 "nested-checkout-reversed|$build_ws/child|$runner_ws" \
                 "foreign-mount|/mnt/scratch/build|$runner_ws"; do
    IFS='|' read -r sample case_workspace case_runner <<<"$fixture"
    if bash "$guard" --probe "$probe/$sample" "$case_workspace" \
        ${case_runner:+"$case_runner"} >/dev/null; then
      die "mount guard misses a host mount (fixture $sample)"
    fi
  done
  if bash "$guard" --probe "$probe/escaped-mount" '/mnt/my checkout/zen' \
      "$runner_ws" >/dev/null; then
    die 'mount guard does not decode mountinfo path escapes'
  fi
  rm -rf "$probe"
}

check_mount_guard

[[ $(sed -n 's/^ARG BAZEL_SHA256=\(.*\)$/\1/p' "$control/Containerfile") =~ ^[0-9a-f]{64}$ ]] \
  || die 'deploy/ci/Containerfile must pin a full BAZEL_SHA256'
[[ $(sed -n 's/^ARG NODE_SHA256=\(.*\)$/\1/p' "$control/Containerfile.lite") =~ ^[0-9a-f]{64}$ ]] \
  || die 'deploy/ci/Containerfile.lite must pin a full NODE_SHA256'

for workflow in "$root"/.forgejo/workflows/*.yml; do
  [[ -f $workflow ]] || continue
  grep -q 'runs-on:' "$workflow" || die "${workflow#"$root"/} has no runs-on"
  grep -qE 'container:|deploy/ci/k3s_ci_job\.py' "$workflow" || die "${workflow#"$root"/} must run compilation in an isolated container or K3s Job, never on the runner host"
  if grep -qE '^\s*(paths-ignore|paths):' "$workflow"; then
    die "${workflow#"$root"/} must not use workflow-level paths/paths-ignore (Baton Pipeline Standard §1.3)"
  fi
done

quality_wf="$root/.forgejo/workflows/quality.yml"
[[ -f $quality_wf ]] || die '.forgejo/workflows/quality.yml is missing (Baton Pipeline Standard §7.1)'
if grep -qE '^\s*cancel-in-progress:\s*true\s*$' "$quality_wf"; then
  die '.forgejo/workflows/quality.yml must not set unconditional cancel-in-progress: true (Baton Pipeline Standard §5.1)'
fi
grep -qE '^\s*name:\s*quality\s*$' "$quality_wf" \
  || die '.forgejo/workflows/quality.yml must expose a job named exactly "quality" for Baton required_jobs'

echo "ci contract: ok (image ${CI_IMAGE:-runner}, mode $( (( lite_mode )) && echo lite || echo full ), workspace ${CI_WORKSPACE:-$root})"
