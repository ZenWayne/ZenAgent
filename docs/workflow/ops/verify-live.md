# Post-Release Verification (`ops/verify-live`)

## Workflow Spec

```json wf-spec
{
  "name": "ops/verify-live",
  "aliases": ["verify-live"],
  "level": "stage",
  "domain": "ops",
  "gate": "auto",
  "summary": "Verify post-merge/post-release master CI health, Forgejo runner readiness, and artifact integrity",
  "args": [],
  "slots": {}
}
```

## Steps

1. Confirm `origin/master` and `forgejo/master` match the released target SHA and that Forgejo CI on `master` passed with valid `ci-source-identity`, `ci-bazel-evidence`, and `ci-log` artifacts.
2. When CI toolchain or runner configuration changed, verify `fj run list --host 127.0.0.1:3001 --repo wayne/zenagent -L 5` and confirm `localhost/zen-ci:ubuntu24.04-bazel8.4.2` (or current version tag) is present and healthy on the runner host.
3. Report pass/fail with concrete run numbers and SHAs; if degraded, escalate immediately to `cd/rollback`.
