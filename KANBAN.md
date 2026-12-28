<!--
SPDX-License-Identifier: GPL-3.0-or-later
Copyright (C) 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

Kanban of the Orchestrator Translator, derived from PLAN.md: one card
per task. Moving a card = moving it between the sections below. The
detail of deliverables and acceptance criteria stays in PLAN.md.
-->

# Orchestrator Translator — Kanban

Derived from [`PLAN.md`](PLAN.md). Each card is prefixed by its
phase; the acceptance criteria of each phase are in the plan.

## To do
### Phase 7 — Distributed learning loop and production cluster (post-v1.0)
- [ ] Learned aggregation weights (evaluator) persisted in PostgreSQL from the `run_instances` history
- [ ] Automatic topology selection (keep the ones that perform)
- [ ] Cluster: neuron instances on remote Hurd nodes (2–5) over SSH, supervisor failover → `incidents`
- [ ] `watch` command on `/orchestrate`: real-time supervision, one cursor per reader


### Phase 2 — Supervisor and parallelism
- [ ] Instance monitoring: no-response detection (timeout), restart, incidents persisted as soon as detected
- [ ] Parallel execution of several tasks; descriptor queue
- [ ] Resource limits: max number of simultaneous instances

### Phase 3 — Network acquisition: inference + httpfs
- [ ] Read the structured `/inference/request` query (type 1); extract the URLs
- [ ] Dynamic mounting of `httpfs` on the URL, read `content` and `status`, handle non-200 cases (documented policy)
- [ ] Transform the fetched content into input vectors (minimal tokenization, normalization)
- [ ] Archive each content in `training_data` (URL, HTTP status, content, SHA-256 fingerprint) before use
- [ ] Cluster mode: `neuron-translator` instances on remote Hurd nodes (2 to 5 machines) over SSH, supervisor failover persisted as an incident

### Phase 4 — Replayability: reads and queries in the database
- [ ] Re-read archived training sets to replay a task without re-downloading
- [ ] Replay of an execution: same descriptors, same inputs, comparison with the historized outputs
- [ ] Queryable history: performance per topology from the `run_instances`

### Phase 5 — Advanced evaluator and improvement loop
- [ ] Per-instance scores (inter-instance agreement, comparison to the reference), aggregation weighting by score
- [ ] Automatic topology selection: keep the ones that perform, retry others
- [ ] Statistics requested from `neuron-translator` (`stats` file, seed) if the additions planned in section 4 are made

### Phase 6 — Hardening, tests, CI
- [ ] Deterministic test suite (HTTP server embedded on the loopback), load tests (100+ instances)
- [ ] User and architecture documentation (`docs/architecture.md`)

## In progress

_(nothing)_

## Done

### Phase 6 — Hardening, tests, CI (started)
- [x] CI under QEMU GNU/Hurd, driven by [gnu-ai/mistral-vm-debian-hurd](https://github.com/gnu-ai/mistral-vm-debian-hurd) (`.github/workflows/hurd.yml`, the full stack actually mounted)

### Phase 1 — MVP: basic orchestration with PostgreSQL persistence
- [x] Scheduler: start/stop N `neuron-translator` on `/llm1…/llmN` with different topologies
- [x] Distribution of an input vector to all instances, output collection
- [x] Aggregator: majority vote and uniform mean
- [x] Minimal `/orchestrate` translator: `run`, `status`, `result` (trio JSON types 2 and 3)
- [x] Persistence from the first execution: every `run` and `run_instances` written via `data-base-translator`

### Phase 0 — Specification and contracts
- [x] Freeze of the interface contracts (section 3.3 of the PLAN)
- [x] Task descriptor format (single-line JSON)
- [x] Freeze of the PostgreSQL schema (used from phase 1)
- [x] Storage layer `storage_write`/`storage_read` (`data-base-translator` backend by default, memory for tests)
- [x] Mount-point convention: `/llm<N>`, `/web`, `/inference`, `/db`, `/orchestrate`
- [x] Freeze of the trio JSON `request`/`status`/`result` and of the `/orchestrate/{status,result}` nodes with inference-translator
- [x] Deliverable: `SPEC.md` + compilable code skeleton
