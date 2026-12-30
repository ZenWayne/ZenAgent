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

1. Read [`docs/dev-rules/README.md`](../../dev-rules/README.md) and all mandatory common rules — especially [`docs/dev-rules/cpp-modularity.md`](../../dev-rules/cpp-modularity.md) and [`docs/dev-rules/architecture.md`](../../dev-rules/architecture.md) — before inspecting the diff.
2. Inspect the branch diff (`git diff master...HEAD`) and touched files for:
   - **C++20 correctness**: coroutine/cancellation safety, memory/lifetime bugs, and edge cases.
   - **Modularity & anti-bloat (`cpp-modularity.md` §1)**: reject stacking new phases, protocols, or operators onto `.cc` files `> 700` lines, `.h` files `> 350` lines, or functions/coroutines `> 120` lines without splitting by responsibility first.
   - **Cross-file reuse & Abseil primitives (`cpp-modularity.md` §2–§3)**: `rg` the codebase for every new `namespace { ... }` helper or sibling operator; flag duplicate helpers (`ElapsedMs`, `IsValidUnitThreshold`, etc.), parallel copy-pasted operators, or hand-rolled Abseil wheels (`AsciiLower`, `ToLowerAscii`, `TrimAscii*`, `.rfind(prefix, 0) == 0`).
   - **JSON & copy discipline (`cpp-modularity.md` §4)**: flag repeated `obj.contains(k) && obj[k]` double lookups, copy-pasted multi-branch JSON envelope unwrapping, and unconditional full-tree `std::vector<json>` deep copies ahead of fast-path returns.
   - **Framework generality (`architecture.md`, `cpp-modularity.md` §5)**: generic MCP event envelope, continuation policy, deduplication, session isolation, thin JNI/Kotlin, and zero product-specific literals (e.g. `shot_id`, `scene_id`, `asset_id`) anywhere under `agentflow/`.
   - **Build, tests & hygiene**: Protobuf compatibility, Bazel `BUILD.bazel` dependency hygiene, `tests/unit/` coverage, zero secrets/tokens/host absolute paths, and zero weakened CI gates.
3. Fix confirmed findings (including modularity, duplicate-helper, and boilerplate findings) with minimal, well-factored diffs and re-verify via `ci/verify` (or pure-doc checks when only docs changed) until converged with 0 findings or `max_rounds` is reached.
