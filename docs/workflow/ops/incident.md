# Incident Response (`ops/incident`)

## Workflow Spec

```json wf-spec
{
  "name": "ops/incident",
  "aliases": ["incident"],
  "level": "stage",
  "domain": "ops",
  "gate": "auto",
  "rollback": "cd/rollback",
  "summary": "Triage master CI breakage, runner outages, or critical framework regressions and decide rollback vs. hotfix",
  "args": [],
  "slots": {}
}
```

## Steps

1. Gather impact scope: failing `master` SHA, recent merges, Forgejo CI run artifacts (`ci-log`, `ci-bazel-evidence`), or runner/Podman health (`docs/ci/platform.md#排障`).
2. Decide immediate containment: execute `cd/rollback` (revert PR / restore CI image) if `master` or downstream hosts are broken, or proceed to `pipeline/hotfix` for a minimal targeted fix.
