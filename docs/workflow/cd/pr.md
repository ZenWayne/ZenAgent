# Pull Request Packaging (`cd/pr`)

## Workflow Spec

```json wf-spec
{
  "name": "cd/pr",
  "aliases": ["pr"],
  "level": "stage",
  "domain": "cd",
  "gate": "human-approval",
  "requires": ["ci/verify"],
  "summary": "Sync feature branch to GitHub origin and Forgejo, open/update PR with same-SHA evidence, and await human merge",
  "args": [],
  "slots": {}
}
```

## Steps

1. Push the feature branch to both GitHub `origin` and Forgejo `forgejo` (never force-push or push to `master`) and verify both remote HEAD SHAs match local `HEAD`:
   ```bash
   git push origin HEAD
   git push forgejo HEAD
   git rev-parse HEAD
   git ls-remote origin "$(git rev-parse --abbrev-ref HEAD)"
   git ls-remote forgejo "$(git rev-parse --abbrev-ref HEAD)"
   ```
2. Create or update the GitHub Pull Request targeting `master` with:
   - Scope, design decisions, and boundary impact.
   - Same-SHA verification table citing Forgejo CI run number and verified artifacts (`ci-source-identity`, `ci-bazel-evidence`, `ci-log`), or pure-doc static verification evidence when no build inputs changed.
   - Honest disclosure of unverified/out-of-scope checks (e.g. Android arm64, ASan/UBSan, integration/smoke tests).
   - Zero tokens, secrets, or host absolute paths.
3. Stop for human review and manual merge; never auto-merge or push directly to `master`.
