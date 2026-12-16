# Code Review Loop (`dev/review`)

## Workflow Spec

```json wf-spec
{
  "name": "dev/review",
  "aliases": ["review", "rev"],
  "level": "stage",
  "domain": "dev",
  "gate": "auto",
  "summary": "Independent code review and fix convergence loop",
  "args": [
    {
      "name": "max_rounds",
      "type": "positive_int",
      "required": false,
      "description": "Maximum review-fix rounds (>= 1)"
    }
  ],
  "slots": {}
}
```

## Checklist

1. Inspect the branch diff (`git diff master...HEAD`) for:
   - C++20 correctness, coroutine/cancellation safety, memory/lifetime bugs, and edge cases.
   - Architecture and framework boundaries from `AGENTS.md` (generic MCP event envelope, continuation policy, deduplication, session isolation, thin JNI/Kotlin).
   - Protobuf compatibility, Bazel `BUILD.bazel` dependency hygiene, and `tests/unit/` coverage.
   - Zero secrets, tokens, or host absolute paths in code, docs, or configs; zero weakened CI gates.
2. Fix confirmed findings with minimal diffs and re-verify via `ci/verify` (or pure-doc checks when only docs changed) until converged with 0 findings or `max_rounds` is reached.
