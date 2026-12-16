# CI Failure Triage (`ci/triage`)

## Workflow Spec

```json wf-spec
{
  "name": "ci/triage",
  "aliases": ["triage"],
  "level": "stage",
  "domain": "ci",
  "gate": "auto",
  "summary": "Diagnose failing Forgejo CI runs, isolate infra vs. code regressions, and apply targeted fixes",
  "args": [],
  "slots": {}
}
```

## Steps

1. Inspect the failing Forgejo run metadata and artifacts (`ci-source-identity`, `ci-bazel-evidence`, `ci-log`):
   ```bash
   fj run view <run_number> --host 127.0.0.1:3001 --repo wayne/zenagent
   fj run download <run_number> --host 127.0.0.1:3001 --repo wayne/zenagent
   ```
   (If `fj run logs` reports missing Loki backend, consult `docs/ci/platform.md#排障` for the read-only raw log path.)
2. Classify the failure using `docs/ci/platform.md#排障`:
   - **CI contract failure** (`quality` job / `deploy/ci/contract-check.sh`): check `.bazelversion`, `Containerfile` `ARG BAZEL_VERSION`, and workflow image tag alignment.
   - **Infra / resource failure**: cgroup OOM (`Server terminated abruptly`), disk floor (`min_disk_gib`), missing local image `localhost/zen-ci:ubuntu24.04-bazel8.4.2`, proxy/BCR download reset, or `podman.service` restart.
   - **Code / test regression**: reproduce in an ephemeral container via `bash deploy/ci/reproduce.sh <build|test|all>`.
3. Fix the root cause without weakening CI gates (never raise `--jobs` blindly, remove test targets, or enable `--cache_test_results`), then re-verify affected scope via `ci/verify`.
