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
#   CI_BAZEL_REPO_CACHE_DIR optional shared dependency cache (--repository_cache,
#                           must be outside workspace, LRU-capped at 2 GiB)
#   CI_ZEN_CACHE_ORIGIN     optional K3s zen-bazel-cache HTTPS origin override
#   CI_ZEN_CACHE_CA_B64     base64 PEM CA for Forgejo OIDC remote cache mode
#   CI_ZEN_CACHE_CAPTURE    record Bazel execution log & cache hit summary (default 1 when remote cache enabled)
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

read -r config_min_disk_gib config_min_memory_mib disk_warn_pct disk_hard_pct repo_cache_max_mib dl_connect_ms dl_read_ms < <(
  python3 - "$control/bazel-ci-config.json" <<'PY'
import json, sys
cfg = json.load(open(sys.argv[1], encoding="utf-8"))
print(
    cfg["min_disk_gib"],
    cfg["min_memory_mib"],
    cfg.get("disk_warn_percent", 80),
    cfg.get("disk_hard_limit_percent", 85),
    cfg.get("repo_cache_max_mib", 2048),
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
  --repo-cache-max-mib "$repo_cache_max_mib" \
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

# Shared --repository_cache (validated outside workspace by cache_governance.py).
# Local 15 GiB --disk_cache is retired (--disk_cache= explicitly disables any fallback);
# compile artifacts use K3s shared zen-bazel-cache while test results are never cached.
resolved_repo_cache=$(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["repository_cache"])' "$cache_gov_json")
build_options+=("--disk_cache=")
test_options+=("--disk_cache=")
if [[ -n $resolved_repo_cache ]]; then
  build_options+=("--repository_cache=${resolved_repo_cache}")
  test_options+=("--repository_cache=${resolved_repo_cache}")
  log "layered cache: repository_cache=${resolved_repo_cache}"
fi

remote_cache_rc=$scratch/bazel-remote-cache.rc
remote_cache_status=$results/remote-cache-status.json
python3 "$control/bazel_remote_cache.py" configure \
  --workspace "$workspace" \
  --scratch "$scratch" \
  --bazelrc-out "$remote_cache_rc" \
  --status-out "$remote_cache_status" >/dev/null

# Strip Forgejo / OIDC minting tokens from the environment before spawning Bazel
# or any unit test subprocesses.
unset FORGEJO_FETCH_TOKEN GH_TOKEN ACTIONS_ID_TOKEN_REQUEST_TOKEN ACTIONS_ID_TOKEN_REQUEST_URL CI_ZEN_CACHE_CA_B64

read -r rc_enabled rc_mode rc_upload rc_probe rc_host rc_endpoint rc_abi rc_reason < <(
  python3 - "$remote_cache_status" <<'PY'
import json, sys
s = json.load(open(sys.argv[1], encoding="utf-8"))
print(
    str(bool(s.get("enabled"))).lower(),
    s.get("mode") or "none",
    str(bool(s.get("upload"))).lower(),
    str(bool(s.get("readonly_probe_403"))).lower(),
    s.get("host") or "-",
    s.get("endpoint") or "-",
    s.get("cxx_abi_sha256") or "-",
    (s.get("reason") or "-").replace(" ", "_"),
)
PY
)
append_no_proxy() {
  local additions=$1 var cur entry
  local -a items=()
  IFS=',' read -r -a items <<<"$additions"
  for var in NO_PROXY no_proxy; do
    cur=${!var:-}
    for entry in "${items[@]}"; do
      [[ -n $entry ]] || continue
      case ",$cur," in
        *,"$entry",*) ;;
        *) cur=${cur:+${cur},}$entry ;;
      esac
    done
    export "$var=$cur"
  done
}

# Keep local/cluster services and fast domestic mirrors/CDNs off the egress proxy.
append_no_proxy "127.0.0.1,localhost,host.containers.internal,zen-bazel-cache,.svc,.cluster.local,maven.aliyun.com,.aliyun.com,mirrors.tencent.com,mirrors.cloud.tencent.com,cdn.azul.com,.azul.com,bcr.bazel.build,releases.bazel.build"

if [[ $rc_enabled == "true" ]]; then
  append_no_proxy "$rc_host"
  log "remote cache: enabled mode=$rc_mode upload=$rc_upload probe_403=$rc_probe abi=$rc_abi endpoint=$rc_endpoint ($rc_reason)"
else
  log "remote cache: disabled ($rc_reason); using private container scratch output tree"
fi

capture_exec_log=0
if [[ $rc_enabled == "true" || ${CI_ZEN_CACHE_CAPTURE:-0} == "1" ]]; then
  capture_exec_log=1
fi

bazel_cmd=(bazel "${startup[@]}" "--output_user_root=$scratch/bazel" "--bazelrc=$proxy_rc" "--bazelrc=$remote_cache_rc")
bazel_server_used=0

cleanup_on_exit() {
  if (( bazel_server_used )) && [[ -d $workspace ]]; then
    ( cd "$workspace" && "${bazel_cmd[@]}" shutdown >/dev/null 2>&1 ) || true
  fi
  if [[ -n $compile_lock_fd ]]; then
    exec 6>&- || true
    compile_lock_fd=""
  fi
}
trap cleanup_on_exit EXIT

target_selection_json=$results/target-selection.json
bazel_cmd_json=$(python3 -c 'import json,sys; print(json.dumps(sys.argv[1:]))' "${bazel_cmd[@]}")
ts_started=$(date -u +%s)
ts_d_b=$(free_gib)
ts_m_b=$(avail_mem_mib)
target_selection_mode=${CI_TARGET_SELECTION_MODE:-full}
if [[ $target_selection_mode == "scoped" ]]; then
  bazel_server_used=1
fi
python3 "$control/bazel_target_selector.py" \
  --workspace "$workspace" \
  --base-sha "${CI_COMPARISON_BASE:-}" \
  --mode "$target_selection_mode" \
  --scope "$scope" \
  --bazel-cmd-json "$bazel_cmd_json" \
  --repo-cache "${resolved_repo_cache:-}" \
  --output "$target_selection_json" >/dev/null
record_metric "target_select" "$ts_started" "ok" "$ts_d_b" "$(free_gib)" "$ts_m_b" "$(avail_mem_mib)"

mapfile -t selected_build_targets < <(python3 -c 'import json,sys; print("\n".join(json.load(open(sys.argv[1]))["build_targets"]))' "$target_selection_json")
mapfile -t selected_test_targets < <(python3 -c 'import json,sys; print("\n".join(json.load(open(sys.argv[1]))["test_targets"]))' "$target_selection_json")
# Drop empty trailing lines when a target list is empty (e.g. test-only scoped change).
if [[ ${#selected_build_targets[@]} -eq 1 && -z ${selected_build_targets[0]} ]]; then
  selected_build_targets=()
fi
if [[ ${#selected_test_targets[@]} -eq 1 && -z ${selected_test_targets[0]} ]]; then
  selected_test_targets=()
fi

read -r ts_eff ts_fb ts_reason < <(
  python3 - "$target_selection_json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1], encoding="utf-8"))
print(
    d.get("effective_mode") or "full",
    str(bool(d.get("fallback"))).lower(),
    (d.get("fallback_reason") or "-").replace(" ", "_"),
)
PY
)
log "target selection: requested=$target_selection_mode effective=$ts_eff fallback=$ts_fb build_targets=${#selected_build_targets[@]} test_targets=${#selected_test_targets[@]} ($ts_reason)"

run_build() {
  local bep=$results/build.bep.jsonl
  local exec_log=$scratch/build-execution.json
  local cache_report=$results/build-cache-report.json
  local extra_opts=()
  if (( capture_exec_log )); then
    rm -f "$exec_log"
    extra_opts+=("--execution_log_json_file=$exec_log" "--noexecution_log_sort")
  fi
  local started d_b m_b step_status="ok"
  started=$(date -u +%s)
  d_b=$(free_gib)
  m_b=$(avail_mem_mib)
  bazel_server_used=1
  log "build: ${selected_build_targets[*]} (${d_b}GiB free, ${m_b}MiB MemAvailable)"
  if ! ( cd "$workspace" && "${bazel_cmd[@]}" build "${selected_build_targets[@]}" "${build_options[@]}" "${extra_opts[@]}" \
      "--build_event_json_file=$bep" ); then
    status=1
    step_status="failed"
  fi
  record_metric "build" "$started" "$step_status" "$d_b" "$(free_gib)" "$m_b" "$(avail_mem_mib)"

  if (( capture_exec_log )) && [[ -f $exec_log ]]; then
    if summary_json=$(python3 "$control/bazel_remote_cache.py" summarize --exec-log "$exec_log" --phase build --output "$cache_report"); then
      log "remote cache summary (build): $summary_json"
    else
      status=1
    fi
  fi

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
  local exec_log=$scratch/test-execution.json
  local cache_report=$results/test-cache-report.json
  local extra_opts=()
  if (( capture_exec_log )); then
    rm -f "$exec_log"
    extra_opts+=("--execution_log_json_file=$exec_log" "--noexecution_log_sort")
  fi
  local started d_b m_b step_status="ok"
  started=$(date -u +%s)
  d_b=$(free_gib)
  m_b=$(avail_mem_mib)
  bazel_server_used=1
  log "test: ${selected_test_targets[*]} (${d_b}GiB free, ${m_b}MiB MemAvailable)"
  if ! ( cd "$workspace" && "${bazel_cmd[@]}" test "${selected_test_targets[@]}" "${test_options[@]}" "${extra_opts[@]}" \
      "--build_event_json_file=$bep" ); then
    status=1
    step_status="failed"
  fi
  record_metric "test" "$started" "$step_status" "$d_b" "$(free_gib)" "$m_b" "$(avail_mem_mib)"

  if (( capture_exec_log )) && [[ -f $exec_log ]]; then
    if summary_json=$(python3 "$control/bazel_remote_cache.py" summarize --exec-log "$exec_log" --phase test --output "$cache_report"); then
      log "remote cache summary (test): $summary_json"
    else
      status=1
    fi
  fi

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

run_all() {
  local build_bep=$results/build.bep.jsonl
  local test_bep=$results/test.bep.jsonl
  local build_exec_log=$scratch/build-execution.json
  local test_exec_log=$scratch/test-execution.json
  local build_cache_report=$results/build-cache-report.json
  local test_cache_report=$results/test-cache-report.json
  local extra_build_opts=()
  local extra_test_opts=()
  if (( capture_exec_log )); then
    rm -f "$build_exec_log" "$test_exec_log"
    extra_build_opts+=("--execution_log_json_file=$build_exec_log" "--noexecution_log_sort")
    extra_test_opts+=("--execution_log_json_file=$test_exec_log" "--noexecution_log_sort")
  fi

  local all_targets=()
  local t
  declare -A seen_targets=()
  for t in "${selected_build_targets[@]}" "${selected_test_targets[@]}"; do
    [[ -n $t ]] || continue
    if [[ -z ${seen_targets[$t]:-} ]]; then
      seen_targets[$t]=1
      all_targets+=("$t")
    fi
  done

  # Phase 1: Compile both build and test targets with --jobs=2 on the resident
  # Bazel server (keeps peak memory within 3Gi while warming the Skyframe graph).
  local b_started b_d_b b_m_b b_status="ok"
  b_started=$(date -u +%s)
  b_d_b=$(free_gib)
  b_m_b=$(avail_mem_mib)
  bazel_server_used=1
  log "build (resident server, --jobs=2): ${#all_targets[@]} target(s) (${b_d_b}GiB free, ${b_m_b}MiB MemAvailable)"
  if ! ( cd "$workspace" && "${bazel_cmd[@]}" build \
      "${all_targets[@]}" "${build_options[@]}" "${extra_build_opts[@]}" \
      "--build_event_json_file=$build_bep" ); then
    status=1
    b_status="failed"
  fi
  record_metric "build" "$b_started" "$b_status" "$b_d_b" "$(free_gib)" "$b_m_b" "$(avail_mem_mib)"

  if (( capture_exec_log )) && [[ -f $build_exec_log ]]; then
    if summary_json=$(python3 "$control/bazel_remote_cache.py" summarize --exec-log "$build_exec_log" --phase build --output "$build_cache_report"); then
      log "remote cache summary (build): $summary_json"
    else
      status=1
    fi
  fi

  local vb_started vb_d_b vb_m_b vb_status="ok"
  vb_started=$(date -u +%s)
  vb_d_b=$(free_gib)
  vb_m_b=$(avail_mem_mib)
  if ! python3 "$control/verify-results.py" build "$build_bep"; then
    status=1
    vb_status="failed"
  fi
  record_metric "verify_build" "$vb_started" "$vb_status" "$vb_d_b" "$(free_gib)" "$vb_m_b" "$(avail_mem_mib)"

  # Phase 2: Only run when Phase 1 build succeeded (all test binaries already
  # compiled with --jobs=2), so --jobs=4 --local_test_jobs=4 executes GTests
  # at true 4-way concurrency on the warm resident Bazel server with zero
  # additional C++ compilation risk.
  if [[ $b_status == "ok" ]]; then
    local t_started t_d_b t_m_b t_status="ok"
    t_started=$(date -u +%s)
    t_d_b=$(free_gib)
    t_m_b=$(avail_mem_mib)
    log "test (resident server, --jobs=4 --local_test_jobs=4): ${#selected_test_targets[@]} target(s) (${t_d_b}GiB free, ${t_m_b}MiB MemAvailable)"
    if ! ( cd "$workspace" && "${bazel_cmd[@]}" test \
        "${selected_test_targets[@]}" "${test_options[@]}" "--jobs=4" "${extra_test_opts[@]}" \
        "--build_event_json_file=$test_bep" ); then
      status=1
      t_status="failed"
    fi
    record_metric "test" "$t_started" "$t_status" "$t_d_b" "$(free_gib)" "$t_m_b" "$(avail_mem_mib)"

    if (( capture_exec_log )) && [[ -f $test_exec_log ]]; then
      if summary_json=$(python3 "$control/bazel_remote_cache.py" summarize --exec-log "$test_exec_log" --phase test --output "$test_cache_report"); then
        log "remote cache summary (test): $summary_json"
      else
        status=1
      fi
    fi

    local vt_started vt_d_b vt_m_b vt_status="ok"
    vt_started=$(date -u +%s)
    vt_d_b=$(free_gib)
    vt_m_b=$(avail_mem_mib)
    if ! python3 "$control/verify-results.py" test "$test_bep" \
      "--testlogs=$workspace/bazel-testlogs" \
      "--xml-out=$results/testlogs" \
      "--report=$results/test-report.json"; then
      status=1
      vt_status="failed"
    fi
    record_metric "verify_test" "$vt_started" "$vt_status" "$vt_d_b" "$(free_gib)" "$vt_m_b" "$(avail_mem_mib)"
  fi
  log "all finished; $(free_gib)GiB free"
}

case $scope in
  build) run_build ;;
  test) run_test ;;
  all) run_all ;;
esac

total_status="ok"
[[ $status -eq 0 ]] || total_status="failed"
record_metric "total" "$run_started_epoch" "$total_status" "$preflight_disk_before" "$(free_gib)" "$preflight_mem_before" "$(avail_mem_mib)"

log "scope $scope finished with status $status"
exit "$status"
