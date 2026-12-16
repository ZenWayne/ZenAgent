# Requirements Clarification (`plan/req`)

## Workflow Spec

```json wf-spec
{
  "name": "plan/req",
  "aliases": ["req"],
  "level": "stage",
  "domain": "plan",
  "gate": "human-approval",
  "summary": "Clarify goals, scope, constraints, and acceptance criteria into a spec",
  "args": [],
  "slots": {}
}
```

## Steps

1. Clarify user goals, non-goals, architectural boundaries (C++ core `agentflow/core/`, inference seam `IChatBackend`, protobuf contracts in `proto/`, thin JNI/Kotlin layer, and `zen_chat` generic MCP event boundaries in `AGENTS.md`), and measurable acceptance criteria.
2. Specify the expected verification scope: Forgejo CI (`//agentflow/...` build + `//tests/unit/...` tests), pure-doc short path, or out-of-band checks (e.g. Android arm64 / ASan / integration demos).
3. Produce a concise requirements spec (under `docs/superpowers/specs/` when persisted in-repo) and stop at the human approval gate before implementation.
