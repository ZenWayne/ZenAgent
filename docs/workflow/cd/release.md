# Release Packaging (`cd/release`)

## Workflow Spec

```json wf-spec
{
  "name": "cd/release",
  "aliases": ["release"],
  "level": "stage",
  "domain": "cd",
  "gate": "human-approval",
  "requires": ["ci/verify", "ci/audit"],
  "rollback": "cd/rollback",
  "summary": "Verify master CI on target SHA, prepare library/JNI or CI-image release artifacts, and wait for human approval",
  "args": [],
  "slots": {}
}
```

## Steps

1. Verify the target `master` SHA has green Forgejo CI with complete artifact evidence (`ci-source-identity`, `ci-bazel-evidence`, `ci-log`) and zero SHA drift between `origin/master` and `forgejo/master`.
2. Prepare the immutable release deliverable applicable to the change:
   - **Framework release**: tag/record the verified `master` commit SHA and summarize C++/proto/JNI/Kotlin contract changes for downstream consumers.
   - **CI toolchain image release** (only when `deploy/ci/Containerfile` or `.bazelversion` changed): rebuild `localhost/zen-ci:ubuntu24.04-bazel8.4.2` (or updated version tag) via `podman build --network host -f deploy/ci/Containerfile -t <tag> .` and record its image ID.
3. Present the release checklist (target SHA, verified CI run, out-of-band Android arm64 / JNI packaging notes if applicable) and wait for explicit human confirmation before `cd/deploy`.
