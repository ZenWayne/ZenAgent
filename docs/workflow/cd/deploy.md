# Controlled Rollout (`cd/deploy`)

## Workflow Spec

```json wf-spec
{
  "name": "cd/deploy",
  "aliases": ["deploy"],
  "level": "stage",
  "domain": "cd",
  "gate": "human-approval",
  "requires": ["cd/release"],
  "rollback": "cd/rollback",
  "summary": "Roll out verified library pins, JNI artifacts, or CI runner image updates with explicit human approval",
  "args": [],
  "slots": {}
}
```

## Steps

1. Confirm explicit human approval for the exact target SHA, release artifact/tag, and rollout target (downstream app/service pin or Forgejo CI runner image — `zen` itself is a C++/JNI library with no standalone server deployment).
2. Execute the controlled update (e.g. publish tag / update CI image on the runner host / hand off verified commit SHA to downstream host integrations) and immediately run `ops/verify-live`.
3. Trigger `cd/rollback` immediately on any CI contract failure, runner regression, or downstream integration regression.
