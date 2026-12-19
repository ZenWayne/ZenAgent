# AgentFlow

**An on-device / embedded C++ agent framework — from inference to agents, full-stack.**

AgentFlow is a C++20 framework for building LLM agents that run **on-device**: Android phones and embedded Linux ARM64 boards (Raspberry Pi, Jetson, …). It wraps Google's [LiteRT-LM](https://github.com/google-ai-edge/LiteRT-LM) inference engine and an MCP tool layer behind a DAG-based workflow engine, and ships a declarative **Kotlin DSL** for Android on top of the same C++ core.

On-device is the default and the design centre — the framework is built for the constrained case. But inference sits behind an interface, so an agent can run against an **OpenAI-compatible cloud endpoint** instead, chosen per agent inside the same workflow: a small local model for triage, a large remote one where it earns its cost. Both satisfy the same contract, so nothing above the seam changes. See [Remote inference backends](#remote-inference-backends).

> Status: active development. The C++ core, Asio 1.30 actor runtime (`ActorScheduler` + `SessionMailbox`), pre-turn & event-triage accelerator (`PreTurnAccelerator` + `EventTriageRule`), agent/tool/workflow/skills layers, MCP client, multi-agent nodes, dynamic protobuf state, tracing, checkpointing, constrained decoding, remote OpenAI-compatible & System 1 decision backends (`IDecisionBackend` + `ModelCatalog`), and a JNI + Kotlin DSL MVP are implemented. iOS / desktop / server are explicitly out of scope for v1.

---

## Why

Most agent frameworks assume a cloud LLM and a server runtime. AgentFlow targets the opposite end: **local inference that needs no network**, with token-level streaming and cooperative cancellation suitable for a chat UX on constrained hardware. A cloud model is something you opt into per agent, not the assumption the whole framework is built on.

- **Inference & decision backends** — an `IChatBackend` seam with two implementations: LiteRT-LM (C ABI) for on-device prefill/decode, conversation management and abort hook; and an OpenAI-compatible HTTPS client for remote models (with lossless mid-conversation text model switching via `IConversation::SetModel`, single-turn `SendOptions`, synthetic tool exchange injection, and multi-family tool-history adaptation). Paired with a vendor-agnostic System 1 `IDecisionBackend` + `ModelCatalog` for low-latency Fail-Open routing and warmups. `core/` and `nodes/` depend on no concrete provider.
- **Runtime & acceleration** — a simplified GMP-style `ActorScheduler` + bounded `SessionMailbox` / `SessionPipeline` on standalone Asio 1.30 (per-session `ActorStrand`, structured concurrency via `FanOutGather`/`GatherTuple`), plus a declarative `PreTurnAccelerator` (`ModelRouteRule` + `ToolWarmupRule`) and `EventTriageRule`.
- **Tools & skills** — MCP client (stdio/SSE/WS/TCP) for ecosystem tools, in-process native tools (register a C++ or Kotlin lambda directly), and Agent Skills (`SKILL.md` discovery + read-only `find_skill` / `load_skill` / `read_skill_file` tools).
- **Workflow & multi-agent** — explicit DAG with `activation_group`s so cyclic edges don't deadlock (autogen #6711-style grouping), JSON workflow loader/registry/runner with sub-agent delegation and task graphs (`workflow/`), and dynamic multi-agent scheduling in `TeamNode`.

## Architecture

```
┌───────────────────────────────────────────────────────────┐
│  Kotlin DSL (Android)  —  workflow{} / agent{} / tool{}   │
│  Flow<TraceEvent> for streaming; zero business logic      │
└─────────────────────────┬─────────────────────────────────┘
                          │  JNI (jni/ & agentflow/jni/: thin protobuf marshal)
                          ▼
┌───────────────────────────────────────────────────────────┐
│  C++ Public API (libagentflow) — source of truth          │
│  core/          Graph, Node, Edge, Runner, State,         │
│                 Token/Stream/Cancellation                 │
│  runtime/       Asio 1.30 GMP ActorScheduler,             │
│                 SessionMailbox, SessionPipeline,          │
│                 FanOutGather / GatherTuple                │
│  accelerator/   PreTurnAccelerator (ModelRouteRule +      │
│                 ToolWarmupRule), EventTriageRule          │
│  nodes/         LlmNode, AgentNode, TeamNode,             │
│                 RouterNode, AggregatorNode                │
│  workflow/      WorkflowLoader, WorkflowRegistry,         │
│                 BuildAgentNode, SubAgentRuntime, TaskGraph│
│  inference/     IChatBackend, IDecisionBackend,           │
│                 ModelCatalog, LiteRtLmChatBackend         │
│                 openai/  OpenAiChatBackend, SSE,          │
│                          tool_history (DeepSeek/Gemini)   │
│  net/           HTTPS client (asio+BoringSSL), HTTP/SSE   │
│  tools/         ToolRegistry, McpToolAdapter, NativeFn    │
│  skills/        SkillLibrary (SKILL.md) + read-only tools │
│  dynamic/       SchemaRegistry & dynamic_state (protobuf) │
│  observability/ TraceEvent emitters (JSONL / callback)    │
│  persist/       Checkpoint reader/writer (explicit resume)│
└──────┬──────────────────┬──────────────────┬──────────────┘
       ▼                  ▼                  ▼
┌──────────────┐  ┌────────────────┐  ┌──────────────────┐
│  LiteRT-LM   │  │ OpenAI-compat  │  │  MCP (gopher-mcp)│
│  (on-device) │  │ & Decision API │  │                  │
└──────────────┘  └────────────────┘  └──────────────────┘
```

`AgentNode` talks only to `IChatBackend`. Which of the two it got — a model in
the process or one across a TLS connection — is a host wiring decision, not
something the node, the workflow or the Kotlin DSL can observe.

### Boundary rules

1. `core/` knows nothing about LiteRT-LM or MCP — it depends only on the `Node` interface. Swapping the inference engine or MCP implementation does not break the core API. This is no longer just an intent: `LiteRtLmEngine` is referenced only inside `agentflow/inference/`, and the remote backend was added as a second implementation of the same seam without touching the ReAct loop, tool dispatch, delegation, cancellation or streaming.
2. **The C++ library is the source of truth.** Kotlin is a thin DSL over JNI; it holds no business logic.
3. **Everything crossing a boundary is protobuf** — `State`, tool schema, trace events, graph spec, errors share `.proto` definitions (see [`proto/`](proto/)) for zero-copy JNI and version evolution.
4. Submodules (LiteRT-LM, MCP) are pinned and never modified; all adaptation lives in `inference/` and `tools/`.

### Remote inference backends

An agent — top-level or a delegated sub-agent — runs on whichever backend the
host registers under the logical name in its own `model.backend`. A
sub-agent's backend is resolved independently of its parent's: a child that
names its own backend gets that backend, never the parent's, even when the
parent is itself running on a named one. On-device and cloud agents coexist
in one workflow:

```json
{"agents": {
  "triage":   {"system_prompt": "...", "model": {"backend": ""}},
  "research": {"system_prompt": "...", "model": {"backend": "cloud"}}
}}
```

`triage` uses the default (on-device) backend; `research` uses the named one.
The host supplies both:

```cpp
spec.backend           = LiteRtLmChatBackend::Create(engine, io);   // default
spec.backends["cloud"] = openai::OpenAiChatBackend::Create(opts, http);
```

**Credentials never go in a workflow.** `base_url`, `api_key` and the provider
model id live only in host code — an environment variable on desktop,
`EncryptedSharedPreferences` on Android. A workflow JSON carries a logical name
and nothing else, so it stays safe to serialize, checkpoint, log and hot-push.
A name the host did not register is rejected rather than silently resolved to
the default backend — for a top-level agent, when the host builds it; for a
delegated sub-agent, when the delegation runs (both paths share one
resolution rule).

Any OpenAI-compatible endpoint works: OpenAI, DeepSeek, Volcengine ARK, Kimi,
GLM, MiniMax, OpenRouter, and local Ollama / vLLM / LiteLLM gateways.

### Inference, runtime & acceleration capabilities

- **System 1 decisions & model arbitration (`IDecisionBackend` + `ModelCatalog`)** — `IDecisionBackend` provides a vendor-agnostic Fail-Open structured decision seam (`kNoul` / `kChoice` / `kScore`, including `GeminiDecisionBackend` with a hard latency budget). `ModelCatalog` + `ResolveEffectiveModel` enforces deterministic model priority (`user_locked_model > turn_model_override > default_model`) with same-family multimodal vision fallback when images are present.
- **Lossless model switching & synthetic tool exchanges** — `IConversation::SetModel(...)` switches the active text model between turns without losing conversation history; `SendOptions` supports single-turn `model_override` and `allow_tools` suppression without mutating sticky defaults. `InjectSyntheticToolExchange(...)` and `AppendToolExchange(...)` / `AppendToolResults(...)` record preloaded or externally executed tool exchanges directly into history while keeping `system_prompt` byte-identical for cloud Prefix KV Cache hits.
- **Multi-family tool-history adaptation** — `agentflow/inference/openai/tool_history.*` and `message_map.*` handle provider-specific quirks across model families in shared sessions, including DeepSeek `strict_tools` schema handling (scoped to DeepSeek models and cross-family tool-result continuation) and Gemini `thought_signature` round-tripping / cross-family fallback.
- **Asio 1.30 actor runtime & declarative acceleration** — `agentflow/runtime/` provides a simplified GMP `ActorScheduler` (shared IO worker pool + dedicated `BlockingPool` for synchronous/CPU offload + per-session `ActorStrand`), bounded `SessionMailbox` / `SessionPipeline` with batch draining and backpressure, and `FanOutGather` / `GatherTuple` structured concurrency. Built on top, `agentflow/accelerator/` runs `PreTurnAccelerator` (`ModelRouteRule` + `ToolWarmupRule`, strict Fail-Open) and `EventTriageRule` (`kRunWithTools` / `kRunTextOnly` / `kDefer` with continuation-policy enforcement).

Known limitations: one connection per request (no pooling); no HTTP/2; a remote
backend cannot honour `constrained_tool_calls` and reports that through
`last_warning()`. An agent running with `constrained_tool_calls` emits no token
or trace events even when `stream_tokens` is set — constrained decoding has no
real increments, so there is nothing to stream.

See [`examples/remote-llm`](examples/remote-llm) for a runnable host wiring
an agent to a remote endpoint end to end.

## Skills

`//agentflow/skills` loads [Agent Skills](https://agentskills.io): directories with a
`SKILL.md` containing YAML frontmatter and a Markdown body. `SkillLibrary::Load`
loads prioritized roots. A host chooses the skills visible to each agent, registers
the read-only `find_skill`, `load_skill`, and `read_skill_file` tools from `MakeSkillTools`
(checking its `StatusOr` before registering), and
appends `RenderSkillCatalog(...)` after its rendered system prompt. `allowed-tools`
is parsed but not enforced. Bundled `scripts/` files can be read, but are never
executed. The target is separate from `//agentflow/core`, so builds that do not
use skills do not link yaml-cpp.

## Repository layout

| Path | Contents |
|---|---|
| `agentflow/core/` | Graph, Node, Edge, Runner, State, cancellation, token channel |
| `agentflow/runtime/` | Asio 1.30 simplified GMP `ActorScheduler`, bounded `SessionMailbox` / `SessionPipeline`, `FanOutGather` / `GatherTuple` |
| `agentflow/accelerator/` | `PreTurnAccelerator` (`ModelRouteRule`, `ToolWarmupRule`) and `EventTriageRule` |
| `agentflow/nodes/` | Agent / LLM / Team / Router / Aggregator nodes |
| `agentflow/workflow/` | JSON workflow loader, registry, `BuildAgentNode` runner, template engine, `SubAgentRuntime`, `MakeDelegateTool`, `TaskGraph` |
| `agentflow/inference/` | `IChatBackend`, `IDecisionBackend`, `ModelCatalog`, canonical message helpers, LiteRT-LM engine + session + conversation wrappers |
| `agentflow/inference/openai/` | OpenAI-compatible backend: message mapping, SSE accumulation, retry, multi-family `tool_history` adaptation |
| `agentflow/net/` | HTTPS client (asio + BoringSSL) and pure HTTP/1.1 + SSE parsers |
| `agentflow/tools/` | Tool registry, native-fn tools, MCP client + adapter |
| `agentflow/skills/` | Agent Skills (`SKILL.md`) parser, `SkillLibrary`, read-only `find_skill` / `load_skill` / `read_skill_file` tools |
| `agentflow/dynamic/` | `SchemaRegistry` and dynamic protobuf state helpers (`MakeResumeTarget`, `ParseStateBytes`) |
| `agentflow/observability/` | Trace-event emitters (JSONL, callback, multi) |
| `agentflow/persist/` | Checkpoint reader/writer hooks (explicit resume only) |
| `agentflow/jni/` | `SchemaRegistryJni` bridge (C++ + Kotlin) for dynamic protobuf schemas |
| `proto/` | Shared protobuf schemas (state, workflow spec, MCP spec, trace, checkpoint) |
| `jni/` | `agentflow_jni.cc` — thin JNI bridge to the C++ runtime |
| `kotlin/` | Gradle project: `agentflow.dsl` DSL + `agentflow.jni.NativeBridge` |
| `examples/` | Runnable demos (agent, team, streaming, checkpoint, core graph, remote LLM, deep-search) |
| `tests/` | Unit / integration / smoke tests |
| `docs/ci/` | Forgejo CI entry point, operations runbook, and platform/gate design |
| `docs/dev-rules/` | Project development rules (build/CI redlines, framework architecture boundaries) |
| `docs/workflow/` | Baton 3-layer DevOps & CI/CD lifecycle workflow specifications |
| `docs/superpowers/` | Design specs and phase-by-phase implementation plans |
| `.baton/` | Baton workflow configuration (`workflow.yaml`, `manifest.json`) and upstream submodule |
| `LiteRT-LM/` | Inference engine (vendored) |

## Building & CI

The primary build system is **Bazel** (C++20, pinned via `.bazelversion`). LiteRT-LM-aligned CMake files are also present.

> **Builds and tests run exclusively in Forgejo CI containers — never on the host.** Do not run `bazel`, `cmake`, `make`, `g++`, `gradle`, or `.ultra_sandbox/bin/*` in a host checkout (see [`docs/dev-rules/build.md`](docs/dev-rules/build.md)). Verification runs in [`.forgejo/workflows/quality.yml`](.forgejo/workflows/quality.yml) (aggregate gate job `quality` → `deploy/ci/checks.sh <build|test|all>`, with fast-path `deploy/ci/doc_checks.py` short-circuiting for pure-doc changes), and daily full Bazel LCOV coverage runs in [`.forgejo/workflows/nightly-coverage.yml`](.forgejo/workflows/nightly-coverage.yml).

### Container reproduction & CI scope

- **Local container reproduction:** run `bash deploy/ci/reproduce.sh all` (delegates to `deploy/ci/reproduce.py`). It executes inside a throwaway container, automatically mounts `~/.config/zen-cache/{ca.pem,readonly.header}` (if present) for read-only access to the K3s shared `zen-bazel-cache` (`https://127.0.0.1:30843`, where `PUT` returns `403`), and writes no build artifacts to the host checkout.
- **Standard CI scope (`deploy/ci/checks.sh`):** runs `bazel build //agentflow/...` and `bazel test //tests/unit/...` inside the CI container, backed by the K3s shared `zen-bazel-cache` (OIDC `PUT` on `master`/`main` push and Merge Queue pre-merge runs; read-only on PRs and local reproduction). Verification conclusions must cite the `ci-source-identity`, `ci-bazel-evidence`, and `ci-log` artifacts (see [`docs/ci/README.md`](docs/ci/README.md)).
- **Sanitizers (in-container):** `--config=asan` and `--config=ubsan` are defined in `.bazelrc`.
- **Optional LiteRT-LM trim & Android arm64 JNI release builds:** Android arm64 cross-compilation (`--config=android_arm64`, requiring `ANDROID_NDK_HOME`) is outside ordinary CI. `.bazelrc` provides `--config=release` (`-c opt`, `--strip=always`, section GC), `--config=android_arm64_release`, and `--config=no_litert` (`--define=with_litert=false`) for lightweight cloud-only JNI builds. `./build_jni_arm64.sh` wraps the Android arm64 JNI build with `--release` (default) / `--debug` and `--with-litert` (default) / `--no-litert` (`--cloud`) flags, ELF verification, and staging.
- **Proxy:** host downloads use `http://127.0.0.1:10808`; CI containers derive Bazel JVM proxy flags from runner-injected environment variables via `deploy/ci/proxy-bazelrc.sh` rather than hardcoding addresses in the repository.

## Examples

| Demo | What it shows |
|---|---|
| [`examples/agent-demo`](examples/agent-demo) | `AgentNode` + `ToolRegistry` in a graph, driven by a real model |
| [`examples/team-demo`](examples/team-demo) | Multi-agent scheduling via `TeamNode` |
| [`examples/streaming-demo`](examples/streaming-demo) | Token-level streaming + cooperative cancellation |
| [`examples/checkpoint-demo`](examples/checkpoint-demo) | Checkpoint hook (explicit resume) |
| [`examples/core-stub-graph`](examples/core-stub-graph) | Bare graph/runner with stub nodes (no model) |
| [`examples/remote-llm`](examples/remote-llm) | Workflow-driven agent against a remote OpenAI-compatible endpoint |
| [`examples/deep-search`](examples/deep-search) | Planner + concurrent `delegate` fan-out with Tavily search/extract (cloud & local modes) |

### C++ sketch

```cpp
auto engine = af::LiteRtLmEngine::Create({.model_path = model_path});

auto registry = std::make_shared<af::ToolRegistry>();
registry->Register(std::make_shared<af::NativeFnTool>(
    af::ToolSchema{.name = "get_time", .description = "Get the current time",
                   .params_json_schema = "{}"},
    [](std::string_view, const af::CancelToken&) -> asio::awaitable<std::string> {
      auto tt = std::chrono::system_clock::to_time_t(
          std::chrono::system_clock::now());
      co_return std::ctime(&tt);
    }));

// build graph: entry --> agent --> sink, then drive it through the Runner
```

Nodes are coroutines (`asio::awaitable<State> Run(State, const CancelToken&, EventEmitter&)`), which makes streaming and cancellation first-class rather than bolted on.

### Kotlin DSL (Android / JVM)

```kotlin
val wf = workflow {
    agent("chat") {
        modelPath = "/path/to/model.litertlm"
        systemPrompt = "Reply briefly."
    }
}
val reply = wf.run("Say hello.")
```

Native build helper: `kotlin/scripts/build_native.sh` runs Bazel and copies `libagentflow_jni.so` into `kotlin/build/libs/native/` (for containerized/isolated JNI builds only — do not run directly on a host checkout; see [`docs/dev-rules/build.md`](docs/dev-rules/build.md)).

## Design decisions

A few load-bearing choices (full rationale in [`docs/superpowers/specs/`](docs/superpowers/specs/)):

- **C++20 with coroutines, exceptions, RTTI** — coroutines make token streaming and cooperative cancel tractable.
- **State is protobuf** — cross-JNI zero-copy and forward-compatible.
- **LLM session is node-private** — the KV cache is an inference detail and never leaks into workflow state.
- **DAG + activation groups** — topology is statically analyzable; cycles are handled by SCC grouping instead of round-robin.
- **Cooperative cancellation** — every node is cancel-aware; LLM nodes auto-wire `cancel` to LiteRT-LM's engine-level abort.
- **Checkpoint, no auto-resume** — resume is always explicit so stale state is never silently reused.

## Documentation

- Development rules: [`docs/dev-rules/README.md`](docs/dev-rules/README.md) — build/CI redlines ([`docs/dev-rules/build.md`](docs/dev-rules/build.md)) and architecture boundaries, paired with the root `AGENTS.md` symlink (pointing to `.baton/upstream/templates/scaffold/agents_block.md`; initialize via `git submodule update --init .baton/upstream`).
- CI & verification: [`docs/ci/README.md`](docs/ci/README.md) — Forgejo CI workflows ([`quality.yml`](.forgejo/workflows/quality.yml), [`nightly-coverage.yml`](.forgejo/workflows/nightly-coverage.yml)), K3s `zen-bazel-cache`, local container reproduction, and artifact-backed evidence.
- Baton 3-layer DevOps workflow: [`docs/workflow/README.md`](docs/workflow/README.md) — L1 domains, L2 composite pipelines (`baton wf del review 3`), and L3 governance specs.
- Design specs: [`docs/superpowers/specs/`](docs/superpowers/specs/) — agent framework design, edge-agent service, dynamic orchestration.
- Implementation plans (phased P1–P9): [`docs/superpowers/plans/`](docs/superpowers/plans/) — core, agent layer, MCP, multi-agent, trace sink, conversation API, checkpoint, constrained decoding, JNI/Kotlin MVP.

## License

Licensed under the [Apache License, Version 2.0](LICENSE) (`Apache-2.0`). See [NOTICE](NOTICE) for copyright and third-party attribution details (including vendored components such as LiteRT-LM).
