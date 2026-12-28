<!--
SPDX-License-Identifier: GPL-3.0-or-later
Copyright (C) 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

This file is part of the Orchestrator Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# Orchestrator Translator — Project and roadmap

`orchestrator-translator` is the **coordination layer** of the GNU AI
stack for GNU/Hurd. It performs no neural computation itself: it
starts, drives, supervises, compares and merges several instances of
[neuron-translator](https://github.com/gnu-ai/neuron-translator), feeds
them data fetched from the Web via
[httpfs-translator](https://github.com/gnu-ai/httpfs-translator) and
[inference-translator](https://github.com/gnu-ai/inference-translator),
and archives training data, results and history in PostgreSQL via
[data-base-translator](https://github.com/gnu-ai/data-base-translator).
The user dialogues with the stack through the `inference-translator`
interface, locally (POSIX files) or over an SSH session when GNU AI runs
in a datacenter or a local cluster — the orchestrator never sees the
difference.

License: GPLv3 or later. Language: C23, POSIX.1-2008, Hurd interfaces
(`trivfs`/`netfs`).

---

## 1. Role and positioning

The Hurd spirit is respected: each responsibility stays in a dedicated
translator, the orchestrator only **coordinates**.

| Component | Responsibility | Link |
|---|---|---|
| `orchestrator-translator` | coordination: scheduler, supervisor, evaluator, aggregator | this repo |
| `neuron-translator` | compute unit: sigmoid feedforward network, driven over POSIX | gnu-ai/neuron-translator |
| `inference-translator` | dialogue interface: prompts, trio JSON `request`/`status`/`result`, remote SSH mode | gnu-ai/inference-translator |
| `httpfs-translator` | pure HTTP transport → filesystem (`content`, `headers`, `status`) | gnu-ai/httpfs-translator |
| `data-base-translator` | PostgreSQL persistence: training data, results, history | gnu-ai/data-base-translator |

### Definitions of the orchestrator's four roles

- **Scheduler**: decides *when* and *how many* `neuron-translator`
  instances run a task, and *with which parameters* (topology,
  configuration). It starts and stops the instances (mounting
  `settrans` nodes, allocating mount points) and spreads the load
  across them.
- **Supervisor**: monitors running instances — crash, no-response and
  timeout detection — and restarts or replaces them. It keeps the
  worker state (free, busy, failed).
- **Evaluator**: compares the outputs of the different instances with
  each other (divergence, agreement, confidence) and, when a reference
  exists, against an expected result. It produces a per-instance score.
- **Aggregator**: from the outputs and the scores, produces the final
  result: majority vote, weighted mean, best pick, or fusion. It is the
  only "official" output of the system.

---

## 2. Main features

1. **Multi-instantiation**: launch N `neuron-translator` on distinct
   mount points (`/llm1`, `/llm2`, …) with different topologies and
   parameters, from a simple task descriptor.
2. **Input distribution**: send the same input vector (or different
   batches) to each instance via POSIX write operations.
3. **Collection and comparison**: read each instance's output,
   timestamped, and compare them (evaluator).
4. **Aggregation**: produce a final weighted or voted result.
5. **Network data acquisition**: a URL given *in the prompt* is
   extracted by `inference-translator` (the `request` query read from
   `/inference/request`), the content is read via `httpfs-translator`
   (`/web/<path>/content`), without the orchestrator itself parsing HTML
   or handling sockets.
6. **PostgreSQL persistence**: the training data fetched from the net,
   the parameters of each execution, the raw outputs, the scores and
   the aggregation decisions are written via `data-base-translator`.
7. **Translator interface**: the orchestrator is itself a mounted
   translator (e.g. `/orchestrate`), drivable with POSIX commands and
   queryable (`cat`): `/orchestrate/status` (execution tracking) and
   `/orchestrate/result` (final result) — types 2 and 3 of the trio
   JSON consumed by the `inference` interface.

---

## 3. Architecture and data flow

### 3.1 Overview

```
                    prompt (text + URL)
                            │
                            ▼
                ┌───────────────────────┐
                │  inference-translator │  prompt/URL extraction
                └──────────┬────────────┘
                           │  /inference/request
                           ▼
                ┌───────────────────────┐
                │   httpfs-translator   │  HTTP transport → files
                └──────────┬────────────┘
                           │  /web/.../content
                           ▼
        ┌──────────────────────────────────────┐
        │       orchestrator-translator        │
        │  scheduler / supervisor /            │
        │  evaluator / aggregator             │
        └───┬───────────────┬──────────────┬───┘
            │ settrans      │ write/read   │ write/read
            ▼               ▼              ▼
      /llm1 … /llmN   data-base-      /orchestrate/status
      neuron-         translator      /orchestrate/result
      translator      PostgreSQL      (inference interface)
```

### 3.2 Nominal request flow

1. A prompt containing one or more URLs is submitted to
   `inference-translator` (e.g. `echo "summarize https://…" |
   tee /inference/prompt`).
2. `inference-translator` exposes the structured query (type 1,
   `request`: prompt, task, URL, parameters) in
   `/inference/request`; the orchestrator reads it.
3. The orchestrator mounts (or reuses) an `httpfs` instance with the
   base URL and reads `/web/.../content` and `/web/.../status`. A
   status other than `200` is not a POSIX error: it is up to the
   orchestrator to decide the policy (retry, other URL, give up).
4. The fetched content is normalized into input vectors and archived as
   training data via `data-base-translator`.
5. The scheduler starts or selects N `neuron-translator` instances
   with different parameters, sends them the inputs; the supervisor
   monitors their execution.
6. The evaluator compares the outputs, the aggregator produces the
   final result.
7. Execution, outputs and decision are archived in PostgreSQL; the
   final result is readable in `/orchestrate/result` (type 3), and the
   `inference` interface streams the execution via
   `/orchestrate/status` (type 2).

### 3.3 Interface contracts (key principle)

Every interaction goes through the filesystem, never through sockets or
proprietary APIs. The following contracts are frozen from phase 0 so that
later phases do not invalidate existing code:

| Contract | Exchange |
|---|---|
| `orchestrator → neuron` | topology `write`, then input-vector `write`; output `read`. Conformant to `neuron-translator`'s current interface. |
| `orchestrator → httpfs` | `settrans` of a node with the base URL; `read` of `…/content`, `…/headers`, `…/status`. |
| `orchestrator → inference` | `read` of the structured query `/inference/request` (type 1: URL, task, parameters); the user submits the prompt, never the orchestrator. |
| `inference → orchestrator` | `read` of `/orchestrate/status` (type 2) and `/orchestrate/result` (type 3) by the `inference` interface; it never writes to the orchestrator. |
| `orchestrator → database` | `write` of records (training data, executions, results); `read` of queries (training sets, history). SQL schema defined in phase 0. |
| `user → orchestrator` | `write` of commands (`run`, `status`, `set …`); `read` of the state (`status`) and the result (`result`). |

The **trio JSON** `request`/`status`/`result` is frozen in phase 0 with
`inference-translator`: locally they are files
(`/inference/request`, `/orchestrate/status`, `/orchestrate/result`); in
remote mode (datacenter/cluster) the UI carries them over an SSH session.
The orchestrator never sees the difference: it only knows files.

---

## 4. Design decisions (answers to open points)

### Should `neuron-translator` be modified?

Not for the MVP. Its POSIX interface (write the topology, write the
input, read the output) is enough for the orchestrator, which does not
need to be "called" by the neuron: it is the one that queries. Two
additions may be requested *later*, without breaking the contract:

- a readable `stats` file (pass counters, errors) to help the evaluator;
- the ability to set/read the seed of the initial weights, for the
  reproducibility of archived experiments.

The principle remains: `neuron-translator` is a compute unit with no
knowledge of the orchestrator.

### Is it risky not to plan the database from the start?

Yes — so the opposite decision is taken: **PostgreSQL is integrated from
the MVP** (phase 1). Every execution is persisted from the first line of
working code: no "without DB" path can ever grow. So that the integration
does not freeze the architecture, persistence goes through a single
interface (`storage_write` / `storage_read`):

- the **default** implementation relies on `data-base-translator` (phase 0
  contract, schema of section 6);
- an **in-memory** implementation exists only for unit tests without a
  PostgreSQL server — never in production.

If `data-base-translator` is not ready yet, phase 1 starts with its minimal
scope (schema creation + writing `runs` and `run_instances`); the
orchestrator, for its part, is written directly against the contract,
with no temporary stub to replace later.

### What must be known about remote mode (datacenter/cluster)?

Nothing. The stack can run in a datacenter or a local cluster; the user's
UI connects there over SSH with a nominative key (registry served by
`data-base-translator`). The orchestrator is not involved: it only sees
local files (`/inference`, `/llm<N>`, `/db`, `/orchestrate`), listens on
no port, manages no key or encryption. Its only obligation is to honor
the frozen trio JSON — serve `status` and `result` as a clean, complete
`read` — so the interface can stream an execution and read the result,
locally and remotely alike.

### Initial aggregation policy

The MVP implements majority voting (discrete outputs) and uniform
weighted mean (real outputs). The weights learned by the evaluator
(instance scores) arrive in phase 5.

### Cluster mode from phase 3 — but not from phase 1

The MVP (phase 1) deliberately stays single-machine to validate the
contracts without extra noise. But from phase 3 — the first complete
"prompt → URL → content → N networks → result" pipeline — the
`neuron-translator` instances can run on **remote** Hurd nodes (a cluster
of 2 to 5 machines), over SSH. Placement is not arbitrary: phase 3 is
the first moment when the orchestrator handles N instances simultaneously,
and that is precisely where single-machine assumptions could creep into the
scheduler and the supervisor. Doing the cluster at that point avoids
building topology assumptions that would later have to be undone.

The contracts do not change: `/llm<N>` and the trio JSON stay identical,
only the location of the instances varies — failover from one node to
another is a supervisor operation, persisted as an incident. This choice
also matches Hurd's state: with SMP in GNU Mach still experimental, N
modest nodes are the right distribution today. Authentication stays
minimal in phase 3 (system SSH keys); the full remote mode (revocable
nominative registry, per-session server) remains phase 5 on the
`inference-translator` side.

---

## 5. Phases

Each phase has a deliverable, acceptance criteria and an explicit
dependency on the previous one. Phase 3 additionally depends on phases
0–1 of `inference-translator` (the `/inference` translator and the
structured query).

### Phase 0 — Specification and contracts (before any code)

- Freeze of the interface contracts of section 3.3.
- Task descriptor format (single-line JSON):
  `{ "instances": 3, "topologies": ["10,20,5", "10,30,5", "10,20,10"],
     "input": [0.5, 0.3, …], "aggregate": "majority" }`.
- PostgreSQL schema (see section 6): frozen here, **used from phase 1**.
- Storage layer: single `storage_write`/`storage_read` interface,
  `data-base-translator` backend by default, memory backend reserved
  for tests.
- Mount-point convention: `/llm<N>`, `/web`, `/inference`, `/db`,
  `/orchestrate`.
- Freeze of the trio JSON `request`/`status`/`result` with
  `inference-translator` and of the `/orchestrate/status` and
  `/orchestrate/result` nodes that the interface reads in streaming.
- **Deliverable**: `SPEC.md` + compilable code skeleton.

### Phase 1 — MVP: basic orchestration with PostgreSQL persistence

- Scheduler: start/stop N `neuron-translator` on `/llm1…
  /llmN` with different topologies.
- Distribution of an input vector to all instances, output collection.
- Aggregator: majority vote and uniform mean.
- Minimal `/orchestrate` translator: `run` (launch a task descriptor),
  `status`, `result` — the last two nodes serve the trio JSON (types 2
  and 3) consumed by the `inference` interface.
- **Persistence from the first execution**: every `run` (descriptor,
  date, strategy) and every `run_instances` (topology, input, output,
  status, score) is written to PostgreSQL via `data-base-translator`.
- **Deliverable**: `orchestrator-translator` compilable under Hurd,
  tested with 2 and 8 instances, data visible in PostgreSQL.
- **Acceptance**: a full execution on Debian GNU/Hurd (QEMU VM),
  `make check` green, and the execution trace found in the
  `runs`/`run_instances` tables.

### Phase 2 — Supervisor and parallelism

- Instance monitoring: no-response detection (timeout), restart, failure
  log — each incident is persisted in the `incidents` table as soon as it
  is detected.
- Parallel execution of several tasks; descriptor queue.
- Resource limits: max number of simultaneous instances.
- **Deliverable**: operational supervisor + failure tests (instance
  killed mid-task, slow instance), incidents visible in PostgreSQL.
- **Acceptance**: a task survives the loss of one instance and still
  returns an aggregated result; the incident and the result coexist in
  the database.

### Phase 3 — Network acquisition: inference + httpfs

- Read the structured query `/inference/request` (type 1) via
  `inference-translator`; extract the URLs.
- Dynamic mounting of `httpfs` on the URL, read `content` and `status`,
  handle non-200 cases (policy: retry, skip, documented give-up).
- Transform the fetched content into input vectors (minimal
  tokenization, normalization).
- Each fetched content is archived as training data in `training_data`
  (URL, HTTP status, content, SHA-256 anti-duplicate fingerprint)
  **before** being used.
- **Cluster mode from this phase**: the orchestrator can launch
  `neuron-translator` instances on **remote** Hurd nodes (a cluster of
  2 to 5 machines) over SSH — `/llm1`…`/llmN` are spread across the
  nodes, and the supervisor fails a dropped instance over to another
  node, the incident being persisted. Minimal authentication by system
  SSH keys in phase 3; the full remote mode (per-session server,
  nominative key registry) is further developed in phase 5 on the
  `inference-translator` side.
- **Deliverable**: a complete "prompt → URL → content →
  N networks → aggregated result" task, training data persisted.
- **Acceptance**: end-to-end demonstration with a real URL and a
  deliberately failing URL (404); both traces (content and 404) are
  in `training_data`. The same demonstration runs on a cluster of
  **two Hurd nodes** at minimum: at least one `neuron-translator`
  instance on a remote node, and a restart after instance loss on the
  other node.

### Phase 4 — Replayability: reads and queries in the database

- Re-read archived training sets to replay a task without re-downloading.
- Replay of an execution: same descriptors, same inputs, comparison of
  the new outputs with the historized outputs.
- Queryable history: performance per topology from the `run_instances`
  persisted since phase 1.
- **Deliverable**: `replay` and `history` commands of the
  `/orchestrate` translator.
- **Acceptance**: replay a phase 3 task from the archived data only
  (network off).

### Phase 5 — Advanced evaluator and improvement loop

- Per-instance scores (inter-instance agreement, comparison to the
  reference), aggregation weighting by score.
- Automatic topology selection: keep the configurations that perform,
  retry others.
- Statistics requested from `neuron-translator` (`stats` file, seed) if
  the additions planned in section 4 are made.
- **Deliverable**: learned weighted aggregation.
- **Acceptance**: on a labeled test set, the weighted aggregated output
  beats the uniform mean.

### Phase 6 — Hardening, tests, CI

- Deterministic test suite (HTTP server embedded on the loopback, like
  `httpfs-translator`), load tests (100+ instances).
- CI under QEMU GNU/Hurd, driven by the
  [gnu-ai/mistral-vm-debian-hurd](https://github.com/gnu-ai/mistral-vm-debian-hurd)
  sandbox.
- User and architecture documentation (`docs/architecture.md`).
- **Deliverable**: version 1.0.

### Phase 7 — Distributed learning loop and production cluster (post-v1.0)

- Aggregation weights learned by the evaluator from the `run_instances`
  history (phase 4), persisted and versioned in PostgreSQL: the
  weighted aggregation of phase 5 becomes a state of the system, not a
  throwaway computation.
- Automatic topology selection: the configurations that perform are
  kept and favored, the others retried.
- Production cluster: `neuron-translator` instances on remote Hurd nodes
  (2 to 5 machines) over SSH; the supervisor detects the loss of a
  node, persists the `incident` and fails over to the remaining
  instances.
- Real-time supervision: `watch` command on `/orchestrate` (instance
  state, counters, latest executions, recent incidents), readable in
  pure POSIX, one cursor per reader.
- **Deliverable**: production orchestrator, version 1.1.
- **Acceptance**: on a labeled set, the learned weighted aggregation
  beats the uniform mean; 2–5 node cluster with automatic node
  failover; `watch` answers read-only without shared global state.

### Phase 8 — GNU AI behaves like an LLM (end to end)

- Any write to `/inference/prompt` produces a **response computed by the
  neurons**: the `request` query (type 1) is read, the prompt (plus
  `params.context` when `grounded` is true) is vectorized and
  distributed to `/llm1…N`, the `Output:` sections are aggregated
  (majority vote / mean, phase 1) and served in `/orchestrate/result`
  (type 3) with the `sources` citations required when `grounded`.
- The `inference` client displays this response like an LLM's: `/submit` →
  spinner → `result` with `source_url` + checksum verifiable in
  `/db/training_data/<id>`; `grounded: "empty"` when no `/db` excerpt
  matches — never a silent hallucination.
- End-to-end demo in the Hurd VM: `python3 /root/launch_inference.py`
  mounts `/db`, `/orchestrate` (+ `/llm1…N`), `/inference`, `/web`, then
  opens the client.
- **Deliverable**: full stack started in the QEMU VM
  (mistral-vm-debian-hurd), `make check` green everywhere.
- **Acceptance**: in the VM, `echo "…" | tee /inference/prompt` then
  `cat /orchestrate/result` returns a grounded neuron response, readable
  in pure POSIX.
- **Depends on**: phases 3–5 + inference phases 9–10,12 + data-base
  phase 3,7.

---

## 6. PostgreSQL schema (frozen in phase 0, used from phase 1)

```sql
-- Training data fetched from the net
CREATE TABLE training_data (
    id          BIGSERIAL PRIMARY KEY,
    source_url  TEXT NOT NULL,
    fetched_at  TIMESTAMPTZ NOT NULL DEFAULT now(),
    http_status INT,
    content     TEXT NOT NULL,
    checksum    CHAR(64) NOT NULL UNIQUE      -- SHA-256, anti-duplicate
);

-- Each orchestrated execution
CREATE TABLE runs (
    id          BIGSERIAL PRIMARY KEY,
    started_at  TIMESTAMPTZ NOT NULL DEFAULT now(),
    descriptor  JSONB NOT NULL,               -- task descriptor
    final_output JSONB,
    aggregate_strategy TEXT NOT NULL
);

-- One row per neuron-translator instance in an execution
CREATE TABLE run_instances (
    id          BIGSERIAL PRIMARY KEY,
    run_id      BIGINT NOT NULL REFERENCES runs(id),
    topology    TEXT NOT NULL,                -- e.g. "10,20,5"
    seed        BIGINT,
    input       JSONB NOT NULL,
    output      JSONB,
    score       REAL,
    status      TEXT NOT NULL                 -- ok | failed | timeout
);

-- Failure history (supervisor)
CREATE TABLE incidents (
    id          BIGSERIAL PRIMARY KEY,
    run_id      BIGINT REFERENCES runs(id),
    instance_id BIGINT REFERENCES run_instances(id),
    kind        TEXT NOT NULL,                -- crash | timeout | restart
    detected_at TIMESTAMPTZ NOT NULL DEFAULT now()
);
```

The tables of the remote-mode SSH key registry (`users`, `access_keys`,
`auth_failures`) are frozen in `data-base-translator`'s `PLAN.md` (its
section 6), which is the source of truth; the orchestrator neither reads
nor writes them — remote mode is carried by `inference-translator`.

---

## 7. Technical constraints and conventions

- **Language of code and comments**: English, Claude Delannoy style
  (abundant comments), consistent with `neuron-translator`.
- **C23 / POSIX.1-2008**, Hurd libraries (`trivfs` for the MVP, `netfs` if
  the command tree grows).
- **Zero allocation on hot paths**, contiguous memory, consistent with
  `neuron-translator`'s performance choices.
- **Multitasking and multi-user**: the orchestrator must drive several
  runs **simultaneously** for several users — concurrent executions on
  distinct topologies, state isolated by `run_id` (descriptors,
  `/llm<N>`, aggregates), no unprotected global state must serialize
  users against each other; the scheduler and the supervisor become
  the mandatory checkpoint of this requirement, tested with concurrent
  runs.
- **Network errors ≠ POSIX errors**: a non-200 HTTP status is usable
  data (`httpfs` philosophy), only the transport layer can fail.
- **Remote mode without impact**: no SSH, no keys, no listening port —
  these responsibilities belong to `inference-translator` and to the
  `data-base-translator` registry.
- Each translator stays replaceable: the orchestrator only knows the mount
  points and the contracts, never the binaries.

### Unit test strategy

- **Minimal in-house harness**: `CHECK` macros and counters in
  C23/POSIX, zero external framework — same convention as
  `tests/test_neuron.c` (`neuron-translator`) and the `httpfs-translator`
  suite; `make check` is the standard target, required by the acceptance
  criteria.
- **One role, one suite**: scheduler, supervisor, evaluator and
  aggregator are tested in isolation, with `neuron-translator` instances
  simulated by test files — since the orchestrator only knows the
  contracts, a file that behaves like `/llm<N>` is enough.
- **In-memory storage for tests**: the in-memory `storage_write` /
  `storage_read` backend (section 4) serves all unit tests without a
  PostgreSQL server; real persistence is verified in integration on a
  disposable instance.
- **Simulated network, never real**: HTTP server embedded on the
  loopback, in the manner of `httpfs-translator`; non-200 contents and
  statuses are test files.
- **Determinism**: frozen descriptors and inputs; no clock or unseeded
  randomness enters the suite.

---

## 8. Synthetic milestones

| Phase | Content | Depends on |
|---|---|---|
| 0 | Specification, contracts, SQL schema | — |
| 1 | MVP: N neuron-translator, simple aggregation, PostgreSQL persistence | 0 |
| 2 | Supervisor, parallelism, resilience (persisted incidents) | 1 |
| 3 | Prompt → URL → httpfs → network inputs (training_data persisted) | 1, inference 0–1 |
| 4 | Replayability: replay, history, database queries | 1, 3 |
| 5 | Weighted evaluation, topology selection | 2, 4 |
| 6 | Hardening, Hurd CI, v1.0 | 1–5 |
| 7 | Distributed learning (persisted weights), SSH cluster, `watch` supervision, v1.1 | 4, 5, 6 | inference phase 8 |

Two work streams (1→2 and 1→3) can progress in parallel after the MVP.
The database is integrated from phase 1: it is no longer a work site of
its own but a permanent property of the system — each following phase
only writes or reads more in the already-created tables.

Remote mode (datacenter/cluster) is carried by `inference-translator`
(SSH, nominative SSH keys) and the `data-base-translator` registry: the
orchestrator does not take part in it, it only honors the trio JSON
`request`/`status`/`result`.
