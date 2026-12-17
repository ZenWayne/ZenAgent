#!/usr/bin/env bash
# The single locked entry point for ZenAgent CI verification.
#
# Runs only inside the disposable Forgejo job container (see docs/ci/README.md).
# Never invoked on the host: AGENTS.md forbids host compilation, and
# container-guard.sh refuses to continue outside the container.
#
# Usage: checks.sh <build|test|all>
#   build  bazel build //agentflow/...
#   test   bazel test  //tests/unit/...
#   all    both, in that order
#
# Environment (set by .forgejo/workflows/quality.yml):
#   CI_WORKSPACE            private source copy inside the container (required)
#   CI_SCRATCH              private scratch dir for bazel output and reports
#   CI_MIN_DISK_GIB         minimum free disk before starting; default is
#                           min_disk_gib in deploy/ci/bazel-ci-config.json
#   CI_MIN_MEMORY_MIB       minimum available memory before starting; default is
#                           min_memory_mib in deploy/ci/bazel-ci-config.json
#   CI_RESULTS              results directory (default $CI_SCRATCH/results)
#   CI_COORDINATION_DIR     optional host-mounted lock dir outside workspace
#                           for cross-repo compile.lock coordination
#   CI_BAZEL_REPO_CACHE_DIR optional layered dependency cache (--repository_cache,
#                           must be outside workspace)
#   CI_BAZEL_DISK_CACHE_DIR optional layered build artifact cache (--disk_cache,
#                           keyed by <project>-<os>-<arch>-bazel<ver>-<lockhash>,
#                           LRU-pruned at 80% / disabled at 85% disk watermark,
#                           never caches test results)
#
# Test evidence: $CI_RESULTS/testlogs/<package>/<target>/test.xml holds the raw
# GTest XML for every executed target, copied out of the Bazel output tree so it
# survives the disposable container.
set -euo pipefail
control=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$control/../.." && pwd)

[[ $# == 1 ]] || { echo 'usage: checks.sh <build|test|all>' >&2; exit 1; }
scope=$1
case $scope in build|test|all) ;; *) echo "unknown scope: $scope" >&2; exit 1 ;; esac

source "$control/container-guard.sh"

workspace=$(realpath -- "$CI_WORKSPACE")
scratch=$(realpath -m -- "${CI_SCRATCH:-/workspace/.ci}")
results=$(realpath -m -- "${CI_RESULTS:-$scratch/results}")
mkdir -p "$scratch" "$results"
[[ $scratch != "$workspace" && $scratch != "$workspace"/* ]] \
  || { echo 'CI_SCRATCH must be outside the source tree' >&2; exit 1; }

metrics_file=$results/phase-metrics.jsonl
: >"$metrics_file"
run_started_epoch=$(date -u +%s)
status=0

log() { printf '[%s] %s\n' "$(date -u +%H:%M:%SZ)" "$*"; }
# Free space on the scratch filesystem, in GiB. Logged around every scope so a
# run records the peak it actually needed instead of the guess in the config.
free_gib() { df -Pk "$scratch" | awk 'NR==2 {printf "%d", $4 / 1024 / 1024}'; }
disk_used_pct() { df -Pk "$scratch" | awk 'NR==2 {gsub(/%/, "", $5); printf "%d", $5}'; }
# Available host memory from /proc/meminfo, in MiB.
avail_mem_mib() {
  awk '$1=="MemAvailable:" && $3=="kB" {printf "%d", $2 / 1024}' /proc/meminfo 2>/dev/null || echo 0
}
# Available cgroup v2 headroom in MiB (or -1 if unconstrained / unavailable).
cgroup_headroom_mib() {
  local max_file=/sys/fs/cgroup/memory.max cur_file=/sys/fs/cgroup/memory.current
  if [[ -r $max_file && -r $cur_file ]]; then
    local max_val cur_val
    max_val=$(cat "$max_file" 2>/dev/null || true)
    cur_val=$(cat "$cur_file" 2>/dev/null || true)
    if [[ $max_val =~ ^[0-9]+$ && $cur_val =~ ^[0-9]+$ ]]; then
      if (( max_val > cur_val )); then
        echo $(( (max_val - cur_val) / 1024 / 1024 ))
      else
        echo 0
      fi
      return 0
    fi
  fi
  echo -1
}

record_metric() {
  local phase=$1 started_epoch=$2 phase_status=$3 disk_before=$4 disk_after=$5 mem_before=$6 mem_after=$7
  local finished_epoch duration used_pct_after
  finished_epoch=$(date -u +%s)
  duration=$(( finished_epoch - started_epoch ))
  used_pct_after=$(disk_used_pct)
  python3 - "$metrics_file" "$phase" "$started_epoch" "$finished_epoch" "$duration" \
    "$phase_status" "$disk_before" "$disk_after" "$used_pct_after" "$mem_before" "$mem_after" "${source_sha:-unknown}" <<'PY'
import json, sys
from datetime import datetime, timezone

path, phase, start_s, end_s, dur_s, status, d_b, d_a, d_pct, m_b, m_a, sha = sys.argv[1:13]
entry = {
    "schema_version": 1,
    "phase": phase,
    "started_at": datetime.fromtimestamp(int(start_s), tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "finished_at": datetime.fromtimestamp(int(end_s), tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "duration_sec": int(dur_s),
    "status": status,
    "free_disk_gib_before": int(d_b),
    "free_disk_gib_after": int(d_a),
    "disk_used_percent_after": int(d_pct),
    "mem_available_mib_before": int(m_b),
    "mem_available_mib_after": int(m_a),
    "source_sha": sha,
}
with open(path, "a", encoding="utf-8") as handle:
    handle.write(json.dumps(entry, ensure_ascii=False) + "\n")
PY
}

# ── Preflight ───────────────────────────────────────────────────────
preflight_started=$(date -u +%s)
preflight_disk_before=$(free_gib)
preflight_mem_before=$(avail_mem_mib)

source "$control/contract-check.sh"

read -r config_min_disk_gib config_min_memory_mib disk_warn_pct disk_hard_pct disk_cache_max_mib dl_connect_ms dl_read_ms < <(
  python3 - "$control/bazel-ci-config.json" <<'PY'
import json, sys
cfg = json.load(open(sys.argv[1], encoding="utf-8"))
print(
    cfg["min_disk_gib"],
    cfg["min_memory_mib"],
    cfg.get("disk_warn_percent", 80),
    cfg.get("disk_hard_limit_percent", 85),
    cfg.get("disk_cache_max_mib", 15360),
    cfg.get("download_connect_timeout_ms", 30000),
    cfg.get("download_read_timeout_ms", 120000),
)
PY
)
min_disk_gib=${CI_MIN_DISK_GIB:-$config_min_disk_gib}
min_memory_mib=${CI_MIN_MEMORY_MIB:-$config_min_memory_mib}

cache_gov_json=$scratch/cache-governance.json
cache_gov_rc=0
python3 "$control/cache_governance.py" \
  --workspace "$workspace" \
  --scratch "$scratch" \
  --bazel-version "$CI_BAZEL_VERSION" \
  --warn-percent "$disk_warn_pct" \
  --hard-limit-percent "$disk_hard_pct" \
  --min-disk-gib "$min_disk_gib" \
  --disk-cache-max-mib "$disk_cache_max_mib" \
  --repo-cache-dir "${CI_BAZEL_REPO_CACHE_DIR:-}" \
  --disk-cache-dir "${CI_BAZEL_DISK_CACHE_DIR:-}" \
  >"$cache_gov_json" || cache_gov_rc=$?

python3 - "$cache_gov_json" <<'PY'
import json, sys
data = json.load(open(sys.argv[1], encoding="utf-8"))
for w in data.get("warnings") or []:
    print(f"::warning::{w}")
if data.get("pruned_files", 0) > 0:
    mib = data["pruned_bytes"] / (1024 * 1024)
    print(f"cache governance: pruned {data['pruned_files']} file(s) ({mib:.1f} MiB)")
if not data.get("preflight_ok"):
    print(f"ci preflight: {data.get('fail_reason', 'disk watermark exceeded')}", file=sys.stderr)
    raise SystemExit(1)
PY
[[ $cache_gov_rc -eq 0 ]] || exit 1

available_gib=$(free_gib)
used_pct=$(disk_used_pct)

available_mem_mib=$(avail_mem_mib)
[[ $available_mem_mib -ge $min_memory_mib ]] || {
  echo "ci preflight: ${available_mem_mib}MiB MemAvailable, ${min_memory_mib}MiB required" >&2
  exit 1
}

cg_headroom=$(cgroup_headroom_mib)
if (( cg_headroom >= 0 && cg_headroom < min_memory_mib )); then
  echo "ci preflight: ${cg_headroom}MiB cgroup memory headroom, ${min_memory_mib}MiB required" >&2
  exit 1
fi

log "preflight: ${available_gib}GiB free (${used_pct}% used, warn=${disk_warn_pct}%/hard=${disk_hard_pct}%, ${min_disk_gib}GiB req), ${available_mem_mib}MiB MemAvailable (${min_memory_mib}MiB req, cgroup_headroom=${cg_headroom}MiB), image $CI_IMAGE, bazel $CI_BAZEL_VERSION"

source_sha=$(git -C "$workspace" rev-parse HEAD 2>/dev/null || echo unknown)
configuration_sha=$(git -C "$root" rev-parse HEAD 2>/dev/null || echo unknown)
python3 "$control/write_identity.py" \
  --output "$results/identity.json" \
  --source-sha "$source_sha" \
  --configuration-sha "$configuration_sha"
log "source $source_sha (config $configuration_sha)"
record_metric "preflight" "$preflight_started" "ok" "$preflight_disk_before" "$(free_gib)" "$preflight_mem_before" "$(avail_mem_mib)"

# ── Optional cross-repo compile.lock coordination ───────────────────
compile_lock_fd=""
if [[ -n ${CI_COORDINATION_DIR:-} && -d ${CI_COORDINATION_DIR} && -w ${CI_COORDINATION_DIR} ]] && command -v flock >/dev/null 2>&1; then
  coord_dir=$(realpath -- "$CI_COORDINATION_DIR")
  if [[ $coord_dir != "$workspace" && $coord_dir != "$workspace"/* ]]; then
    lock_started=$(date -u +%s)
    lock_disk_before=$(free_gib)
    lock_mem_before=$(avail_mem_mib)
    exec 6>>"$coord_dir/compile.lock"
    flock --exclusive 6
    compile_lock_fd=6
    log "acquired shared compile.lock in $coord_dir"
    record_metric "compile_lock" "$lock_started" "ok" "$lock_disk_before" "$(free_gib)" "$lock_mem_before" "$(avail_mem_mib)"
  else
    log "ignoring CI_COORDINATION_DIR inside workspace ($coord_dir)"
  fi
else
  log "compile.lock coordination not mounted; relying on workflow concurrency and container preflight"
fi

# ── Bazel invocation ────────────────────────────────────────────────
proxy_rc=$scratch/bazel-proxy.rc
CI_DOWNLOAD_CONNECT_TIMEOUT_MS="$dl_connect_ms" \
CI_DOWNLOAD_READ_TIMEOUT_MS="$dl_read_ms" \
  bash "$control/proxy-bazelrc.sh" "$proxy_rc"

mapfile -t startup < <(python3 -c 'import json,sys;print("\n".join(json.load(open(sys.argv[1]))["startup_options"]))' "$control/bazel-ci-config.json")
mapfile -t build_options < <(python3 -c 'import json,sys;print("\n".join(json.load(open(sys.argv[1]))["build_options"]))' "$control/bazel-ci-config.json")
mapfile -t test_options < <(python3 -c 'import json,sys;print("\n".join(json.load(open(sys.argv[1]))["test_options"]))' "$control/bazel-ci-config.json")

# Layered Bazel cache (opt-in, validated outside workspace by cache_governance.py;
# test results are never cached because --nocache_test_results is locked).
resolved_repo_cache=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["repository_cache"])' "$cache_gov_json")
resolved_disk_cache=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["disk_cache"])' "$cache_gov_json")
if [[ -n $resolved_repo_cache ]]; then
  build_options+=("--repository_cache=${resolved_repo_cache}")
  test_options+=("--repository_cache=${resolved_repo_cache}")
  log "layered cache: repository_cache=${resolved_repo_cache}"
fi
if [[ -n $resolved_disk_cache ]]; then
  build_options+=("--disk_cache=${resolved_disk_cache}")
  test_options+=("--disk_cache=${resolved_disk_cache}")
  log "layered cache: disk_cache=${resolved_disk_cache}"
fi

bazel_cmd=(bazel "${startup[@]}" "--output_user_root=$scratch/bazel" "--bazelrc=$proxy_rc")

run_build() {
  local bep=$results/build.bep.jsonl
  local started d_b m_b step_status="ok"
  started=$(date -u +%s)
  d_b=$(free_gib)
  m_b=$(avail_mem_mib)
  log "build: //agentflow/... (${d_b}GiB free, ${m_b}MiB MemAvailable)"
  if ! ( cd "$workspace" && "${bazel_cmd[@]}" build //agentflow/... "${build_options[@]}" \
      "--build_event_json_file=$bep" ); then
    status=1
    step_status="failed"
  fi
  record_metric "build" "$started" "$step_status" "$d_b" "$(free_gib)" "$m_b" "$(avail_mem_mib)"

  local v_started v_d_b v_m_b v_status="ok"
  v_started=$(date -u +%s)
  v_d_b=$(free_gib)
  v_m_b=$(avail_mem_mib)
  if ! python3 "$control/verify-results.py" build "$bep"; then
    status=1
    v_status="failed"
  fi
  record_metric "verify_build" "$v_started" "$v_status" "$v_d_b" "$(free_gib)" "$v_m_b" "$(avail_mem_mib)"
  log "build finished; $(free_gib)GiB free"
}

run_test() {
  local bep=$results/test.bep.jsonl
  local started d_b m_b step_status="ok"
  started=$(date -u +%s)
  d_b=$(free_gib)
  m_b=$(avail_mem_mib)
  log "test: //tests/unit/... (${d_b}GiB free, ${m_b}MiB MemAvailable)"
  if ! ( cd "$workspace" && "${bazel_cmd[@]}" test //tests/unit/... "${test_options[@]}" \
      "--build_event_json_file=$bep" ); then
    status=1
    step_status="failed"
  fi
  record_metric "test" "$started" "$step_status" "$d_b" "$(free_gib)" "$m_b" "$(avail_mem_mib)"

  local v_started v_d_b v_m_b v_status="ok"
  v_started=$(date -u +%s)
  v_d_b=$(free_gib)
  v_m_b=$(avail_mem_mib)
  if ! python3 "$control/verify-results.py" test "$bep" \
    "--testlogs=$workspace/bazel-testlogs" \
    "--xml-out=$results/testlogs" \
    "--report=$results/test-report.json"; then
    status=1
    v_status="failed"
  fi
  record_metric "verify_test" "$v_started" "$v_status" "$v_d_b" "$(free_gib)" "$v_m_b" "$(avail_mem_mib)"
  log "test finished; $(free_gib)GiB free"
}

case $scope in
  build) run_build ;;
  test) run_test ;;
  all) run_build; run_test ;;
esac

if [[ -n $compile_lock_fd ]]; then
  exec 6>&-
fi

total_status="ok"
[[ $status -eq 0 ]] || total_status="failed"
record_metric "total" "$run_started_epoch" "$total_status" "$preflight_disk_before" "$(free_gib)" "$preflight_mem_before" "$(avail_mem_mib)"

log "scope $scope finished with status $status"
exit "$status"
