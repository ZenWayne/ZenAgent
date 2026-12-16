# Emergency Hotfix Pipeline (`pipeline/hotfix`)

## Workflow Spec

```json wf-spec
{
  "name": "pipeline/hotfix",
  "aliases": ["hotfix"],
  "level": "pipeline",
  "domain": "pipeline",
  "gate": "human-approval",
  "steps": ["ops/incident", "dev/debug", "ci/verify", "cd/pr", "cd/deploy", "ops/verify-live"],
  "rollback": "cd/rollback",
  "summary": "Fast-track hotfix bypassing regular backlog queues while preserving Forgejo CI and human approval gates",
  "args": [],
  "slots": {}
}
```

## Pipeline Flow

1. `ops/incident` → `dev/debug`: Triage impact, reproduce in an ephemeral container (`bash deploy/ci/reproduce.sh`), and apply the smallest safe fix with a regression test.
2. `ci/verify` → `cd/pr`: Obtain artifact-backed Forgejo CI evidence on the exact `HEAD` SHA and open an expedited PR targeting `master` for human approval.
3. `cd/deploy` → `ops/verify-live`: Roll out after explicit approval and verify `master` CI / runner health (or execute `cd/rollback`).
