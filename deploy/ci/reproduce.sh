#!/usr/bin/env bash
# Reproduce the Forgejo CI check inside a disposable Podman container without
# compiling on the host. All orchestration lives in deploy/ci/reproduce.py.
#
# Usage: deploy/ci/reproduce.sh [build|test|all] [worktree-path]
set -euo pipefail
control=$(cd "$(dirname "$0")" && pwd)
exec python3 "$control/reproduce.py" "$@"
