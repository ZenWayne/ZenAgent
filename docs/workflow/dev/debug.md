# Root-Cause Debugging (`dev/debug`)

## Workflow Spec

```json wf-spec
{
  "name": "dev/debug",
  "aliases": ["debug"],
  "level": "stage",
  "domain": "dev",
  "gate": "auto",
  "summary": "Reproduce failure in ephemeral CI container, isolate root cause, apply minimal fix, and add regression test",
  "args": [],
  "slots": {}
}
```

## Steps

1. Reproduce the failure deterministically inside an ephemeral container before editing code — **never compile on the host**:
   ```bash
   export http_proxy=http://127.0.0.1:10808 https_proxy=http://127.0.0.1:10808
   bash deploy/ci/reproduce.sh test
   ```
   (Use `build`, `test`, or `all`; see `docs/ci/operations.md#5-本地复现`.)
2. Inspect GTest output, BEP logs, or Forgejo CI artifacts (`ci-log`, `ci-bazel-evidence`) to isolate the exact root cause.
3. Apply the smallest safe fix, add a targeted regression test under `tests/unit/`, and hand off to `ci/verify` for formal Forgejo CI evidence on the final commit SHA.
