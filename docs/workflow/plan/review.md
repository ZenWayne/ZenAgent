# Design Review (`plan/review`)

## Workflow Spec

```json wf-spec
{
  "name": "plan/review",
  "aliases": ["design/review", "des/rev"],
  "level": "stage",
  "domain": "plan",
  "gate": "auto",
  "summary": "Audit design specs for gaps, edge cases, and implementation readiness",
  "args": [
    {
      "name": "max_rounds",
      "type": "positive_int",
      "required": false,
      "description": "Maximum design review rounds (>= 1)"
    }
  ],
  "slots": {}
}
```

## Checklist

1. Audit module boundaries (`core/` decoupled from LiteRT-LM/MCP, C++ as source of truth, thin JNI/Kotlin layer, generic `zen_chat` MCP envelope without product-specific branching).
2. Audit protobuf wire compatibility, cancellation/lifecycle edge cases, credential isolation, and CI verification feasibility within the 3 GiB Forgejo task container (`docs/ci/platform.md`).
3. Report concrete gaps and iterate until converged or `max_rounds` is reached.
