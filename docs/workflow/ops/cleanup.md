# Post-Release Cleanup (`ops/cleanup`)

## Workflow Spec

```json wf-spec
{
  "name": "ops/cleanup",
  "aliases": ["cleanup"],
  "level": "stage",
  "domain": "ops",
  "gate": "human-approval",
  "summary": "Clean up merged feature branches, git worktrees, and task-owned temporary container resources",
  "args": [],
  "slots": {}
}
```

## Steps

1. Verify the target feature branch is merged into `master` on `origin` and no uncommitted work remains in its `.worktree/<name>` directory.
2. Remove the merged `.worktree/<name>` and local feature branch, and prune only task-owned temporary containers/artifacts (never delete shared host volumes, active CI runners, or the `localhost/zen-ci:ubuntu24.04-bazel8.4.2` image; see `docs/ci/platform.md#排障`).
