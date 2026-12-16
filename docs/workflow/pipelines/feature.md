# Feature Delivery Pipeline (`pipeline/feature`)

## Workflow Spec

```json wf-spec
{
  "name": "pipeline/feature",
  "aliases": ["delivery", "del"],
  "level": "pipeline",
  "domain": "pipeline",
  "gate": "auto",
  "steps": ["dev/code", "dev/review", "ci/verify", "cd/pr"],
  "summary": "End-to-end feature delivery: isolated coding -> review loop -> Forgejo CI verify -> PR handoff",
  "args": [],
  "slots": {
    "review": {
      "workflow": "dev/review",
      "load": "on-demand"
    }
  }
}
```

## Pipeline Flow

1. `dev/code`: Implement scoped changes on an isolated `.worktree/<name>` feature branch off `master` without host compilation, and commit locally.
2. `dev/review`: Run independent code review and fix convergence loop (respecting `review.max_rounds` if bound).
3. `ci/verify`: Run Forgejo CI (`//agentflow/...` + `//tests/unit/...`) against the exact `HEAD` SHA and verify `ci-source-identity`, `ci-bazel-evidence`, and `ci-log` artifacts (or apply the pure-doc short path when no build inputs changed).
4. `cd/pr`: Push to `origin` and `forgejo`, verify both remote SHAs match `HEAD`, and create/update the GitHub PR for human review and manual merge.
