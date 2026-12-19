#!/usr/bin/env bash
# Copyright 2026 ZenWayne
# SPDX-License-Identifier: Apache-2.0

# Baton `hooks.pre_merge` standard entry point for ZenAgent (`zen`).
#
# Per Baton Pipeline Standard (§2.1 / §7.3) and zen `forgejo-ci-only` policy:
#   - Never compiles C++/Bazel on the host.
#   - Delegates exact BATON_HEAD_SHA verification, change classification,
#     clean/detached-worktree doc checks, Forgejo CI dispatch, and Tree-SHA
#     `refs/ci-verified/quality/<tree_sha>` publishing to `deploy/ci/pre_merge_gate.py`.
set -euo pipefail

export GIT_TERMINAL_PROMPT=0

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(git -C "$SCRIPT_DIR/../.." rev-parse --show-toplevel)"

exec python3 "$REPO_ROOT/deploy/ci/pre_merge_gate.py" "$@"
