# Rollback Runbook (`cd/rollback`)

## Workflow Spec

```json wf-spec
{
  "name": "cd/rollback",
  "aliases": ["rollback"],
  "level": "stage",
  "domain": "cd",
  "gate": "human-approval",
  "summary": "Revert a faulty commit, downstream library pin, or CI toolchain image to the last known good SHA",
  "args": [],
  "slots": {}
}
```

## Steps

1. Confirm the last known good `master` commit SHA (and CI image tag/ID if `deploy/ci/Containerfile` was updated) with explicit human approval.
2. Execute the appropriate rollback path:
   - **Code/contract regression**: open a revert PR against `master` (never force-push `master`) and verify via `ci/verify`.
   - **CI image regression**: rebuild/retag `localhost/zen-ci:<version>` from the last known good `deploy/ci/Containerfile` and verify via a Forgejo CI run (which executes the `quality` / `deploy/ci/contract-check.sh` job and `verify` job inside the container).
   - **Downstream consumer regression**: revert the pinned `zen` commit SHA / JNI artifact in the downstream host.
3. Confirm recovery via `ops/verify-live`.
