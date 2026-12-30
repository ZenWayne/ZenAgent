# Framework boundaries

- `agentflow` / `zen_chat` is a general, domain-agnostic agent framework. Across
  all framework layers (`core/`, `inference/`, `accelerator/`, `runtime/`,
  `tools/`, `workflow/`, `observability/`), code must remain free of downstream
  product or business literals:
  - MCP callback handling must use a generic authenticated event envelope and
    must not branch on application tool names, resource types, or
    product-specific payload fields. Application adapters own any
    domain-specific rendering or state projection.
  - Context compaction, tool argument pointer extraction, pre-turn warmup/triage,
    and telemetry helpers must never hardcode product-specific field names
    (e.g. `shot_id`, `scene_id`, `asset_id`, `storyboard`). Use explicit
    configuration injection combined with domain-neutral patterns (such as
    `id`/`path`/`uri` and generic `*_id`/`*_path` suffixes). See
    [cpp-modularity.md](cpp-modularity.md).
- MCP notifications, including asynchronous tool completion events, are
  appended to their originating conversation and resume its LLM. Use the
  existing MCP inbound notification handler and conversation queue; do not
  introduce a separate HTTP completion callback or LLM scheduler.
- Continuation may use tools only under the agent's explicit continuation
  policy and the user's existing authorized goal. It must preserve tool
  confirmation, event deduplication, caller/session isolation and cancellation;
  late notifications must not restart work after the user stops it.
