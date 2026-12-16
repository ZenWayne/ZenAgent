# Architecture & Interface Design (`plan/design`)

## Workflow Spec

```json wf-spec
{
  "name": "plan/design",
  "aliases": ["design", "des"],
  "level": "stage",
  "domain": "plan",
  "gate": "human-approval",
  "requires": ["plan/req"],
  "summary": "Author architecture, API, or interface design spec with optional review loop",
  "args": [],
  "slots": {
    "review": {
      "workflow": "plan/review",
      "load": "on-demand"
    }
  }
}
```

## Steps

1. Produce a concrete design spec covering:
   - Module boundaries (`agentflow/core/`, `agentflow/nodes/`, `agentflow/inference/`, `agentflow/net/`, `agentflow/tools/`, `jni/`, `kotlin/`) and `AGENTS.md` framework boundaries.
   - Protobuf schema evolution (`proto/`), C++20 coroutine/cancellation semantics, and thread/memory safety.
   - Failure modes, security/credential isolation (no credentials in workflow JSON or logs), and Bazel target / unit test verification plan (`//agentflow/...` and `//tests/unit/...`).
2. Run `plan/review` if bound, then stop at the human approval gate before coding.
