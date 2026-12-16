# DevOps & CI/CD Lifecycle Workflow (Baton Standard v2)

This repository (`zen` / AgentFlow — C++20, Bazel, JNI/Kotlin, Forgejo CI) organizes all AI-assisted engineering workflows into a **3-layer DevOps taxonomy** powered by [Baton](https://github.com/ZenWayne/baton):

- **L1 — Orthogonal DevOps Domains (`stage`)**: `plan` · `dev` · `ci` · `cd` · `ops`
- **L2 — Composite Pipelines (`pipeline`)**: `pipelines/` combining L1 stages for one-shot developer ergonomics (e.g., `baton wf del review 3`)
- **L3 — Cross-Cutting Governance (`wf-spec v2`)**: Explicit `level`, `domain`, `gate` (`auto` | `human-approval`), `requires`, and `rollback` declarations

## Repository Guardrails

- **No host compilation**: Never run `bazel`, `cmake`, `make`, `g++`, `gradle`, or `.ultra_sandbox/bin/*` on a host checkout. All project builds and unit tests run exclusively inside ephemeral Forgejo CI containers (`localhost/zen-ci:ubuntu24.04-bazel8.4.2`). See [`AGENTS.md`](../../AGENTS.md) and [`docs/ci/README.md`](../ci/README.md).
- **Dual remotes**: Code review and PR merge live on GitHub `origin` (default branch `master`); CI verification runs on private Forgejo `forgejo` (`wayne/zenagent`). Both remotes must carry the exact target SHA before CI dispatch or PR handoff.
- **Artifact-backed CI evidence**: Never treat `status=success` or a commit link alone as verification. Every CI conclusion requires `ci-source-identity`, `ci-bazel-evidence`, and `ci-log` artifacts matching the target SHA (see [`docs/ci/operations.md`](../ci/operations.md)).

## L1 Domains

| Domain | Workflows | Purpose |
| --- | --- | --- |
| `plan` | `plan/req`, `plan/design` (`design`, `des`), `plan/review` (`design/review`) | Requirements, C++/proto/JNI architecture design, design review |
| `dev` | `dev/code`, `dev/review` (`review`, `rev`), `dev/debug` | Isolated worktree coding, code review loop, container-reproduced debugging |
| `ci` | `ci/verify`, `ci/triage`, `ci/audit` | Forgejo CI Bazel gates, CI failure triage, security/boundary/contract audit |
| `cd` | `cd/pr`, `cd/release`, `cd/deploy`, `cd/rollback` | Dual-remote PR packaging, library/CI-image release, controlled rollout, rollback |
| `ops` | `ops/verify-live`, `ops/incident`, `ops/cleanup` | Post-release/CI-runner health check, incident triage, post-release cleanup |

## L2 Composite Pipelines

| Pipeline | Aliases | Stage Sequence |
| --- | --- | --- |
| `pipeline/feature` | `delivery`, `del` | `dev/code -> dev/review -> ci/verify -> cd/pr` |
| `pipeline/hotfix` | `hotfix` | `ops/incident -> dev/debug -> ci/verify -> cd/pr -> [Gate] -> cd/deploy -> ops/verify-live` |
| `pipeline/ship` | `ship` | `cd/release -> [Gate] -> cd/deploy -> ops/verify-live -> ops/cleanup` |

## Quick Usage

```bash
# List all registered workflows and validate wf-spec v2 blocks
baton wf --list
baton wf --list --json

# Assemble a workflow prompt (e.g. feature delivery with 3-round review)
baton wf del review 3 -- "<task description>"
```
