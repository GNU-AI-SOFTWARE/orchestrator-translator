<!--
SPDX-License-Identifier: GPL-3.0-or-later
Copyright (C) 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

Consolidated roadmap of the GNU AI stack, derived from the PLAN.md
of each repository. The order in which the translators are written is
dictated by the cross-dependencies (section "Milestones" of each PLAN.md).
-->

# GNU AI — consolidated ToDo (full stack)

## 1. Repository status (October 2026)

| Repository | Status | Current phase |
|---|---|---|
| `neuron-translator` | Done (v1.0, src + tests) | — |
| `mistral-vm-debian-hurd` | Done (QEMU CI sandbox) | — |
| `httpfs-translator` | In progress: phases 2–3 done (transport + htmlfs/jsonfs/csvfs) | 1 (CI) + end of 3 (cluster) + 4 |
| `data-base-translator` | No code (PLAN.md only) | **0 to code first** |
| `orchestrator-translator` | No code (PLAN.md only) | **0, right after data-base** |
| `inference-translator` | No code (PLAN.md only) | 0–1, parallel track |

## 2. Priority order — translators to code first

Justification from the PLAN.md dependencies:

1. **`data-base-translator` phases 0–1** — the orchestrator integrates PostgreSQL
   *from its phase 1* and writes directly against the frozen contract: nothing
   can move forward without the minimal scope (schema creation + writing `runs`
   and `run_instances`).
2. **`orchestrator-translator` phases 0–1** — core of the stack; its phase 0
   (contracts + SQL schema) is co-frozen with data-base phase 0 (cross-review).
3. **`inference-translator` phases 0–1** — direct prerequisite of phase 3 of the
   orchestrator (network acquisition); can progress in parallel with the
   orchestrator's phase 1.
4. **`httpfs-translator`** (end of phase 1 CI + phase 3 cluster item) —
   the essential part is already served; finishing touches to interleave.
5. The rest follows the phase order below.

## 3. P0 — Critical (blocks the whole stack)

### data-base-translator
- [ ] Phase 0: restatement of the `orchestrator → database` contract + SSH key
      registry (`inference → database`); freeze of the `/db` tree;
      `schema.sql` (source of truth, section 6 of the PLAN); mounting
      conventions (`conninfo`, options `create`/`verify`/`readonly`).
- [ ] Phase 0: deliverable `SPEC.md` + compilable skeleton; **cross-review**
      with orchestrator-translator and inference-translator.

### orchestrator-translator
- [ ] Phase 0: freeze of the contracts (section 3.3), JSON task descriptor
      format, `storage_write`/`storage_read` layer (data-base-translator
      backend by default, memory for tests only), mount points `/llm<N>`,
      `/web`, `/inference`, `/db`, `/orchestrate`, trio JSON
      `request`/`status`/`result`.
- [ ] Phase 0: deliverable `SPEC.md` + compilable skeleton.

## 4. P1 — Stack MVP (data-base + orchestrator, synchronized)

### data-base-translator
- [ ] Phase 1: libpq connection to the mount, idempotent schema creation,
      `/db/status` readable.
- [ ] Phase 1: prepared writes of `runs`, `run_instances`, `training_data`
      with id return; `checksum` duplicate returned as status `duplicate`.
- [ ] Phase 1: compiles under Hurd, `make check` green.
- [ ] Acceptance: the orchestrator's phase 1 persists its
      `runs`/`run_instances` via `/db`, rows visible on the SQL side.

### orchestrator-translator
- [ ] Phase 1: scheduler (N `neuron-translator` instances on `/llm1…N`,
      different topologies), input distribution, output collection.
- [ ] Phase 1: aggregator (majority vote + uniform mean);
      minimal `/orchestrate` translator: `run`, `status`, `result` (trio
      JSON types 2–3).
- [ ] Phase 1: persistence from the first execution via `/db`.
- [ ] Acceptance: full execution under Debian GNU/Hurd (QEMU), 2 then 8
      instances, `make check` green, trace in `runs`/`run_instances`.

### httpfs-translator (to interleave, no dependency)
- [ ] Phase 1: Debian GNU/Hurd GitHub Actions workflow under QEMU
      (via mistral-vm-debian-hurd).
- [ ] Phase 1: embedded C test suite `libmicrohttpd` v1 (Range, truncated
      responses, error codes, post-read SHA256) if not fully covered by
      the existing tests.

## 5. P2 — Parallel work streams (after the MVP)

Two streams progress in parallel: **1→2** (supervisor) and **1→3**
(network acquisition).

### Stream A: supervisor (orchestrator 2 + data-base 2)
- [ ] inference-translator phase 0: freeze of the trio JSON, `/inference`
      tree, remote mode (SSH, frames, keys), editor protocol;
      `SPEC.md` + compilable skeleton.
- [ ] inference-translator phase 1: `/inference` translator mounted, `write`
      of the prompt, URL extraction, `read` of `request`/`urls`/`task`/
      `status`, heuristic task detection; `make check` green.
- [ ] orchestrator-translator phase 2: supervisor (timeout, restart,
      failure log), parallelism, queue, resource limits; every incident
      persisted in `incidents`.
- [ ] data-base-translator phase 2: `incidents` writes, read queries
      (`where`, `order`), navigation `/db/runs/<id>` and
      `/db/runs/<id>/instances`.
- [ ] Stream A acceptance: a task survives the loss of one instance; the
      run, its instances and the incident are read back in full from `/db`.

### Stream B: network acquisition (orchestrator 3 + data-base 3)
- [ ] orchestrator-translator phase 3: read `/inference/request`,
      dynamic `httpfs` mounting, documented non-200 policy,
      content → vectors transformation, archiving in `training_data`
      before use.
- [ ] data-base-translator phase 3: paginated contents, POSIX cursor,
      verified fingerprint, queries by date/status/absence in base
      (anti-duplicate before download).
- [ ] httpfs-translator end of phase 3: validation of the multi-node
      cluster operation (one seek/Range cursor per open file and per
      reader, stacking without single-node topology).
- [ ] Stream B acceptance: full task "prompt → URL → content → N networks
      → result"; demonstration with a real URL and a 404, both
      traces in `training_data`, re-read without network.

## 6. P3 — Replayability and interface (after streams A and B)

- [ ] data-base-translator phase 4: export of replayable streams, per-topology
      statistics in SQL, bounded pagination.
- [ ] orchestrator-translator phase 4: `replay` and `history` commands,
      replay from archived data (network off), `run_instances` history.
- [ ] inference-translator phase 2: `inference` client (banner, multi-line
      termios input, `$VISUAL`/`$EDITOR` → nano → vi, `/editor`, `/task`,
      `/submit`, `/status`, `/quit` commands, narration).
- [ ] inference-translator phase 3: 256-color ANSI, coloring
      (URLs, JSON), animations (spinner, typewriter), streaming of
      `status`/`result`; `NO_COLOR` and non-TTY outputs respected.
- [ ] inference-translator phase 4: end to end with the orchestrator
      (depends on phases 1–3 of both sides).
- [ ] Acceptance: replay an orchestrator phase 3 task from `/db`
      only; same prompt via the UI and via pure `tee`/`cat`.

## 7. P4 — Remote mode and improvement loop

- [ ] data-base-translator phase 5: SSH key registry (`users`,
      `access_keys`, `auth_failures`), SHA-256 fingerprint, revocation by
      date, navigation `/db/users`, `/db/access_keys`.
- [ ] inference-translator phase 5: `inference-serveur` per SSH session,
      `hello`/`request`/`status`/`result`/`error` frames, `authorized_keys`
      generation from the registry, `inference --remote`.
- [ ] Acceptance: same result local and remote (only `--remote`
      changes); revoked key blocked without affecting the others; refusals
      logged; no private key in the database.
- [ ] orchestrator-translator phase 5: per-instance scores, learned
      weighted aggregation, automatic topology selection; possible
      additions to neuron-translator (`stats`, seed).
- [ ] inference-translator phase 6: session history, `history`/`replay`
      client-side commands, consistent with `/orchestrate`.

## 8. P5 — Hardening and v1.0 (all repositories)

- [ ] httpfs-translator phase 4: test migration to `libmicrohttpd` v2,
      multi-task/multi-user (one cursor per reader, locks, no serialized
      global state), Mach IPC optimization (zero copy).
- [ ] data-base-translator phase 6: automatic reconnection, documented
      read-only, bounded queries, disposable PostgreSQL tests + load,
      Hurd CI, docs; **v1.0**.
- [ ] orchestrator-translator phase 6: load tests (100+ instances),
      Hurd CI, docs; **v1.0**.
- [ ] inference-translator phase 7: pseudo-terminal tests, loopback test
      sshd, Hurd CI, docs (`interface.md`, `remote.md`,
      `architecture.md`); **v1.0**.

## 9. P6 — Production and learning loop (post-v1.0, all repositories)

The stack moves from v1.0 (P5) to a running service: local cluster
of Hurd nodes, measured improvement loop, observability. The
`neuron-translator` contract stays frozen at v1.0 (`.nn` format,
evolution by explicit versions only).

- [ ] **orchestrator-translator phase 7** — distributed learning and
      production cluster: aggregation weights learned by the evaluator
      and persisted in PostgreSQL (from the phase 4 `run_instances`
      history), automatic topology selection, `neuron-translator`
      instances on remote Hurd nodes (2 to 5 machines) over SSH with
      supervisor failover persisted in `incidents`, real-time
      `watch` supervision command on `/orchestrate`; **v1.1**.
- [ ] **inference-translator phase 8** — production remote session:
      reconnection and session resume (the `request` frame is replayed
      without duplicate in the base), several simultaneous users without
      interference, display of cluster progress and state; **v1.1**.
- [ ] **data-base-translator phase 7** — production: bounded paginated
      reads of `training_data`, metrics in the `/db` status (table
      sizes, volume, duplicates/incidents), documented and tested
      backup/restore procedure; **v1.1**.
- [ ] **httpfs-translator phase 5** — cluster and performance:
      multi-node (phase 3 cluster item), concurrent multi-user (one
      cursor per reader), Mach IPC optimization (zero copy), Range cache
      with coherence (ETag/Last-Modified); **v1.1**.
- [ ] **mistral-vm-debian-hurd** — CI at scale: image matrix, load tests
      in VM (100+ instances), performance reports as artifacts.
- [ ] **Global acceptance**: v1.1 stack on a local cluster of 2 to
      5 Hurd nodes; same prompt → same result local and remote; on a
      labeled set, the learned weighted aggregation beats the uniform
      mean; `watch` and statuses readable in pure POSIX; database
      metrics accessible without external tools.

## 10. Cross-cutting rules (reminders from the PLAN.md files)

- C23 / POSIX.1-2008, `trivfs` for the MVPs then `netfs`.
- In-house harness (`CHECK`, `make check`), zero external framework.
- Zero allocation on hot paths.
- SQL/HTTP errors ≠ POSIX errors: readable statuses (`duplicate`,
  `empty`, `invalid`, non-200 codes).
- Contracts frozen in phase 0, cross-reviewed between repositories; a
  translator never knows the binaries of its neighbors, only the mount
  points.
- CI under QEMU GNU/Hurd driven by `mistral-vm-debian-hurd`.
