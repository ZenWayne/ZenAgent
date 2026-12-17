# Security, Boundary & Contract Audit (`ci/audit`)

## Workflow Spec

```json wf-spec
{
  "name": "ci/audit",
  "aliases": ["audit"],
  "level": "stage",
  "domain": "ci",
  "gate": "auto",
  "summary": "Check secrets exposure, framework boundaries, protobuf/JNI contracts, and CI contract compliance",
  "args": [],
  "slots": {}
}
```

## Checklist

1. **Secrets & portability**: Verify zero API keys, Forgejo/GitHub tokens, credentials, or host-specific absolute paths are committed in source, workflow JSON, docs, or PR descriptions.
2. **Framework boundaries (`AGENTS.md`)**:
   - `zen_chat` MCP callback handling uses a generic authenticated event envelope with no product-specific branching.
   - Continuation preserves tool confirmation, event deduplication, caller/session isolation, and cancellation.
   - `agentflow/core/` remains independent of LiteRT-LM and MCP; `jni/` and `kotlin/` stay thin over `proto/`.
3. **Protobuf & JNI ABI contracts**: Check changes under `proto/`, `jni/`, and `kotlin/` for backward-compatible wire evolution and clean error/lifecycle handling.
4. **CI contract & host-build boundary**: Verify `.forgejo/workflows/quality.yml`, `deploy/ci/bazel-ci-config.json`, `deploy/ci/Containerfile`, `deploy/ci/Containerfile.lite`, and `.bazelversion` stay aligned (validated by `deploy/ci/contract-check.sh`), and no host `bazel-*` / `bazel-out/` artifacts are tracked or cited as evidence.
