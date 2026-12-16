# Release & Ship Pipeline (`pipeline/ship`)

## Workflow Spec

```json wf-spec
{
  "name": "pipeline/ship",
  "aliases": ["ship"],
  "level": "pipeline",
  "domain": "pipeline",
  "gate": "human-approval",
  "steps": ["cd/release", "cd/deploy", "ops/verify-live", "ops/cleanup"],
  "rollback": "cd/rollback",
  "summary": "Controlled release verification, approved rollout, post-release health check, and worktree cleanup",
  "args": [],
  "slots": {}
}
```

## Pipeline Flow

1. `cd/release`: Verify target `master` SHA Forgejo CI artifacts and prepare the release checklist / CI image if applicable.
2. `cd/deploy`: Execute the approved rollout (tag, CI image update, or downstream pin handoff).
3. `ops/verify-live` → `ops/cleanup`: Confirm `master` CI and runner health, then clean up merged branches/worktrees once authorized.
