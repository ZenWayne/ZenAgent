#!/usr/bin/env bash
# Copyright 2026 ZenWayne
# SPDX-License-Identifier: Apache-2.0

#
# build_jni_arm64.sh — Build the agentflow JNI shared library for Android
# arm64-v8a via Bazel, optionally strip static symbols in release mode, verify
# ELF properties (aarch64, no DT_TEXTREL, JNI exports), and stage the .so into
# the target jniLibs directory.
#
# Usage:
#   ./build_jni_arm64.sh [options]
#
# Options:
#   --release          Build with -c opt + strip + llvm-strip (default)
#   --debug            Build unstripped debug/fastbuild artifact
#   --with-litert      Include LiteRT-LM on-device runtime (default)
#   --no-litert        Build lightweight cloud-only .so without LiteRT-LM
#   --cloud            Alias for --no-litert
#   --output-dir DIR   Override staging jniLibs/<abi> directory
#   --no-stage         Skip copying to jniLibs (build and verify only)
#   -h, --help         Show this help message
#
# Environment overrides:
#   ZEN_ROOT           Repository root (default: directory containing this script)
#   JNILIBS_DIR        Staging dir (default: ${ZEN_ROOT}/../zen_mobile/app/src/main/jniLibs/arm64-v8a)
#   BUILD_MODE         release | debug (default: release)
#   WITH_LITERT        true | false (default: true)
#   ANDROID_NDK_HOME   Path to Android NDK (required)
#   BAZEL_BIN          Bazel/Bazelisk executable (default: bazelisk if found, else bazel)
#   http_proxy / https_proxy  Optional proxy; translated for Bazel JVM via deploy/ci/proxy-bazelrc.sh
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ZEN_ROOT="${ZEN_ROOT:-$SCRIPT_DIR}"
ABI="${ABI:-arm64-v8a}"
SO_NAME="${SO_NAME:-libagentflow_jni.so}"
TARGET="${TARGET:-//jni:libagentflow_jni.so}"

BUILD_MODE="${BUILD_MODE:-release}"
WITH_LITERT="${WITH_LITERT:-true}"
STAGE_JNILIBS="${STAGE_JNILIBS:-1}"
JNILIBS_DIR="${JNILIBS_DIR:-${ZEN_ROOT}/../zen_mobile/app/src/main/jniLibs/${ABI}}"

usage() {
  sed -n '3,28p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --release)
      BUILD_MODE="release"
      shift
      ;;
    --debug)
      BUILD_MODE="debug"
      shift
      ;;
    --with-litert)
      WITH_LITERT="true"
      shift
      ;;
    --no-litert|--cloud)
      WITH_LITERT="false"
      shift
      ;;
    --output-dir)
      [[ $# -ge 2 ]] || { echo "[build_jni_arm64] ERROR: --output-dir requires an argument" >&2; exit 2; }
      JNILIBS_DIR="$2"
      STAGE_JNILIBS=1
      shift 2
      ;;
    --no-stage)
      STAGE_JNILIBS=0
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "[build_jni_arm64] ERROR: unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

case "$BUILD_MODE" in
  release) BAZEL_CONFIG="android_arm64_release" ;;
  debug)   BAZEL_CONFIG="android_arm64" ;;
  *)
    echo "[build_jni_arm64] ERROR: invalid BUILD_MODE='$BUILD_MODE' (expected release or debug)" >&2
    exit 2
    ;;
esac

case "$WITH_LITERT" in
  true|1)  LITERT_FLAGS=() ;;
  false|0) LITERT_FLAGS=("--define=with_litert=false") ;;
  *)
    echo "[build_jni_arm64] ERROR: invalid WITH_LITERT='$WITH_LITERT' (expected true or false)" >&2
    exit 2
    ;;
esac

if [[ -z "${ANDROID_NDK_HOME:-}" ]]; then
  echo "[build_jni_arm64] ERROR: ANDROID_NDK_HOME is not set" >&2
  exit 1
fi
if [[ ! -d "$ANDROID_NDK_HOME" ]]; then
  echo "[build_jni_arm64] ERROR: ANDROID_NDK_HOME does not exist: $ANDROID_NDK_HOME" >&2
  exit 1
fi
export ANDROID_NDK_ROOT="$ANDROID_NDK_HOME"
export USE_BAZEL_VERSION="${USE_BAZEL_VERSION:-$(cat "${ZEN_ROOT}/.bazelversion" 2>/dev/null || echo 8.4.2)}"

if [[ -z "${BAZEL_BIN:-}" ]]; then
  if command -v bazelisk >/dev/null 2>&1; then
    BAZEL_BIN="bazelisk"
  elif command -v bazel >/dev/null 2>&1; then
    BAZEL_BIN="bazel"
  else
    echo "[build_jni_arm64] ERROR: neither bazelisk nor bazel found on PATH" >&2
    exit 1
  fi
fi

# Derive throwaway Bazel JVM proxy config from environment (never hardcode addresses).
TMP_DIR="$(mktemp -d -t zen-jni-arm64-XXXXXX)"
trap 'rm -rf "$TMP_DIR"' EXIT
PROXY_RC="${TMP_DIR}/bazel-proxy.rc"
bash "${ZEN_ROOT}/deploy/ci/proxy-bazelrc.sh" "$PROXY_RC"

# Locate NDK LLVM tools if present.
NDK_LLVM_BIN=""
for candidate in "${ANDROID_NDK_HOME}"/toolchains/llvm/prebuilt/*/bin; do
  if [[ -d "$candidate" ]]; then
    NDK_LLVM_BIN="$candidate"
    break
  fi
done

LLVM_STRIP="${LLVM_STRIP:-}"
if [[ -z "$LLVM_STRIP" && -n "$NDK_LLVM_BIN" && -x "${NDK_LLVM_BIN}/llvm-strip" ]]; then
  LLVM_STRIP="${NDK_LLVM_BIN}/llvm-strip"
elif [[ -z "$LLVM_STRIP" ]] && command -v llvm-strip >/dev/null 2>&1; then
  LLVM_STRIP="$(command -v llvm-strip)"
fi

LLVM_READELF="${LLVM_READELF:-}"
if [[ -z "$LLVM_READELF" && -n "$NDK_LLVM_BIN" && -x "${NDK_LLVM_BIN}/llvm-readelf" ]]; then
  LLVM_READELF="${NDK_LLVM_BIN}/llvm-readelf"
elif [[ -z "$LLVM_READELF" ]] && command -v readelf >/dev/null 2>&1; then
  LLVM_READELF="$(command -v readelf)"
fi

LLVM_NM="${LLVM_NM:-}"
if [[ -z "$LLVM_NM" && -n "$NDK_LLVM_BIN" && -x "${NDK_LLVM_BIN}/llvm-nm" ]]; then
  LLVM_NM="${NDK_LLVM_BIN}/llvm-nm"
elif [[ -z "$LLVM_NM" ]] && command -v nm >/dev/null 2>&1; then
  LLVM_NM="$(command -v nm)"
fi

# --- build -----------------------------------------------------------------
cd "$ZEN_ROOT"
echo "[build_jni_arm64] building $TARGET (--config=$BAZEL_CONFIG ${LITERT_FLAGS[*]:-})"
"$BAZEL_BIN" "--bazelrc=${PROXY_RC}" build --config="$BAZEL_CONFIG" ${LITERT_FLAGS[@]+"${LITERT_FLAGS[@]}"} "$TARGET"

# --- locate the freshly built .so ------------------------------------------
# Resolve via `bazel cquery` so we pick the arm64 output, not a stale host one.
BIN_PATH="$("$BAZEL_BIN" "--bazelrc=${PROXY_RC}" cquery --config="$BAZEL_CONFIG" ${LITERT_FLAGS[@]+"${LITERT_FLAGS[@]}"} --output=files "$TARGET" 2>/dev/null | tail -1)"
if [[ -z "$BIN_PATH" || ! -f "$BIN_PATH" ]]; then
  BIN_PATH="${ZEN_ROOT}/bazel-bin/jni/${SO_NAME}"
fi
if [[ ! -f "$BIN_PATH" ]]; then
  echo "[build_jni_arm64] ERROR: built .so not found at: $BIN_PATH" >&2
  exit 1
fi

# Work on a writable temp copy so strip never mutates Bazel's output tree.
WORK_SO="${TMP_DIR}/${SO_NAME}"
cp -f "$BIN_PATH" "$WORK_SO"
chmod u+w "$WORK_SO"

# --- strip static symbols in release mode ----------------------------------
if [[ "$BUILD_MODE" == "release" ]]; then
  if [[ -n "$LLVM_STRIP" ]]; then
    RAW_BYTES="$(wc -c < "$WORK_SO")"
    "$LLVM_STRIP" --strip-unneeded "$WORK_SO"
    STRIPPED_BYTES="$(wc -c < "$WORK_SO")"
    echo "[build_jni_arm64] stripped with $(basename "$LLVM_STRIP"): ${RAW_BYTES} -> ${STRIPPED_BYTES} bytes"
  else
    echo "[build_jni_arm64] WARN: llvm-strip not found; relying on Bazel --strip=always only" >&2
  fi
fi

# --- verify ELF architecture, no DT_TEXTREL, and JNI exports ---------------
ARCH="$(file -b "$WORK_SO")"
case "$ARCH" in
  *aarch64*|*"ARM aarch64"*) : ;;
  *)
    echo "[build_jni_arm64] ERROR: built .so is NOT arm64 (got: $ARCH)" >&2
    exit 1
    ;;
esac

if [[ -n "$LLVM_READELF" ]]; then
  READELF_OUT="$("$LLVM_READELF" -d "$WORK_SO")"
  if grep -Fq 'TEXTREL' <<< "$READELF_OUT"; then
    echo "[build_jni_arm64] ERROR: built .so contains DT_TEXTREL (rejected by Android loader)" >&2
    exit 1
  fi
fi

if [[ -n "$LLVM_NM" ]]; then
  NM_OUT="$("$LLVM_NM" -D --defined-only "$WORK_SO")"
  if ! grep -Fq 'Java_agentflow_jni_NativeBridge_runAgent' <<< "$NM_OUT"; then
    echo "[build_jni_arm64] ERROR: expected JNI symbol Java_agentflow_jni_NativeBridge_runAgent not exported" >&2
    exit 1
  fi
fi

FINAL_BYTES="$(wc -c < "$WORK_SO")"
FINAL_MIB="$(awk -v b="$FINAL_BYTES" 'BEGIN { printf "%.2f", b / 1048576.0 }')"
echo "[build_jni_arm64] verified arm64 ELF (${FINAL_MIB} MiB, mode=${BUILD_MODE}, with_litert=${WITH_LITERT})"

# --- stage immediately ------------------------------------------------------
if [[ "$STAGE_JNILIBS" == "1" ]]; then
  STAGED_SO="${JNILIBS_DIR}/${SO_NAME}"
  mkdir -p "$JNILIBS_DIR"
  cp -f "$WORK_SO" "${STAGED_SO}.tmp"
  chmod u+w "${STAGED_SO}.tmp"
  mv -f "${STAGED_SO}.tmp" "$STAGED_SO"
  echo "[build_jni_arm64] STAGED -> $STAGED_SO"
  ls -la "$STAGED_SO"
else
  if [[ "$BUILD_MODE" == "release" && -n "$LLVM_STRIP" ]]; then
    echo "[build_jni_arm64] --no-stage set; llvm-strip copy discarded (Bazel output remains at $BIN_PATH; pass --output-dir to keep the stripped .so)"
  else
    echo "[build_jni_arm64] --no-stage set; artifact remains at $BIN_PATH"
  fi
fi

echo "[build_jni_arm64] done."
