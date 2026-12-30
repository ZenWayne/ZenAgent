# Isolated Implementation (`dev/code`)

## Workflow Spec

```json wf-spec
{
  "name": "dev/code",
  "aliases": ["code"],
  "level": "stage",
  "domain": "dev",
  "gate": "auto",
  "summary": "Implement scoped changes on an isolated git worktree without host compilation",
  "args": [],
  "slots": {}
}
```

## Steps

1. Work inside an isolated git worktree (`.worktree/<name>`) branched from `master`; never commit directly to `master`.
2. Respect repository boundaries in [`docs/dev-rules/README.md`](../../dev-rules/README.md):
   - Keep `agentflow/core/` decoupled from inference/MCP backends and keep `jni/` + `kotlin/` thin over protobuf boundaries.
   - Keep all of `agentflow/` domain-agnostic (generic MCP event envelope; zero product-specific field/tool literals).
   - Follow [`docs/dev-rules/cpp-modularity.md`](../../dev-rules/cpp-modularity.md): split `.cc` files `> 700` lines / `.h` files `> 350` lines / functions `> 120` lines before adding new phases, reuse Abseil string primitives and shared helpers (`rg` before writing `namespace {}` helpers), and avoid double JSON lookups or unconditional full-history copies.
   - **Never run `bazel`, `cmake`, `make`, `g++`, `gradle`, or `.ultra_sandbox/bin/*` on the host.**
3. Implement the minimal scoped change and add or update unit tests under `tests/unit/` (automatically picked up by `//tests/unit/...`).
4. For local container reproduction when debugging build/test issues, use only `bash deploy/ci/reproduce.sh <build|test|all>` (ephemeral container; does not replace Forgejo CI on the target SHA).
5. Verify `git diff --check`, ensure no untracked build artifacts or secrets are staged, and commit locally.
