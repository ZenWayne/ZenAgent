# CI Verification Gate (`ci/verify`)

## Workflow Spec

```json wf-spec
{
  "name": "ci/verify",
  "aliases": ["verify"],
  "level": "stage",
  "domain": "ci",
  "gate": "auto",
  "summary": "Run Forgejo CI Bazel build and unit test gates against the exact HEAD SHA and verify artifacts",
  "args": [],
  "slots": {}
}
```

## Steps

1. **Determine verification scope** (see `docs/ci/operations.md#6-结果复用与重跑` and `docs/ci/platform.md#检查范围与目标选择`):
   - **Code or CI-input changes** (source, `BUILD.bazel`, `.bazelversion`, `deploy/ci/bazel-ci-config.json`, `Containerfile`, `checks.sh`): must run Forgejo CI `.forgejo/workflows/quality.yml` (`scope=all`, covering `bazel build //agentflow/...` and `bazel test //tests/unit/...`).
   - **Pure documentation / CI-comment changes** (no build input changes): full Bazel rebuild is not required; run applicable static checks (e.g. `baton wf --list --json`, `git diff --check`) and record why the prior green CI run remains equivalent.
2. **Sync target SHA to both remotes** before dispatching CI:
   ```bash
   git push origin HEAD
   git push forgejo HEAD
   git rev-parse HEAD
   ```
3. **Dispatch and watch Forgejo CI** via `fj` (host `127.0.0.1:3001`, repo `wayne/zenagent`, full 40-char `source_ref`):
   ```bash
   fj workflow run quality.yml \
     --host 127.0.0.1:3001 --repo wayne/zenagent \
     --ref <config-branch> \
     --field source_ref=<40-char-SHA> \
     --field scope=all
   ```
   Wait with `fj run watch <run_number> --host 127.0.0.1:3001 --repo wayne/zenagent --exit-status` and download artifacts with `fj run download <run_number> --host 127.0.0.1:3001 --repo wayne/zenagent`.
4. **Verify artifacts (never rely on `status=success` alone)**:
   - `ci-source-identity` (`identity.json`): `source_sha` equals target `HEAD` SHA.
   - `ci-bazel-evidence` (`build.bep.jsonl`, `test.bep.jsonl`, `test-report.json`, `testlogs/`): all targets passed, `test_cases > 0`, raw GTest XMLs present, zero cached test results.
   - `ci-log`: no unexpected skips or contract violations.
5. Record exact run number, tested SHA, target/test counts, and any out-of-scope checks (e.g. Android arm64, ASan/UBSan, integration/smoke tests).
