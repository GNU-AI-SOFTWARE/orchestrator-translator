<!--
SPDX-License-Identifier: GPL-3.0-or-later
SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

This file is part of the Orchestrator Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# CHANGELOG — Orchestrator Translator

"Keep a Changelog" format, semantic versioning. The contracts frozen
in `SPEC.md` never change silently: any evolution goes through a
`version` bump.

## [0.2.2] — 2026-12-21

## [0.2.0] — 2026-12-08

### Fixed
- `netfs_get_dirents` rejects a negative entry index (OOB read); `io_readable` capped at 0 (underflow)
- JSON parser: saturating accumulation, numeric fields validated (target/min/max/idle_timeout/shards/run_id...)
- `do_replay`: double unlock fixed; `do_canary` and the worker run under the right locks (eng.lock -> io_lock order respected, cancel_check in atomic read); the worker receives a heap copy of the descriptor
- `--no-autoscale` option accepted at end of line; numeric options validated (strtoll + bounds)

## [0.1.1] — 2026-11-22

## [Unreleased]

### Fixed
- `instio.c`: 30 s timeout (poll + O_NONBLOCK) on reads AND writes of the /llm<N> nodes — a dead neuron no longer blocks the command thread forever (/orchestrate wedge under QEMU)
- +x bits restored on the shebang scripts (hurd_vm.py, e2e-local.sh)

### Added
- `tests/e2e-env.sh`: the 8 e2e tests also run on the Linux host
  (emulation of the /orchestrate, /db, /llm1..32 nodes via .in/.out
  pairs pumped to persistent stdio engines + disposable PostgreSQL) —
  no more SKIP outside the VM; `gnuai.sh`/`llm-say.sh` host modes


### Added (post-0.1.2)

- **Phase 7.1 — continuous collection (e2e)**: `test_autolearn_e2e.sh`
  checks on the Hurd VM that `autolearn://run-N` is archived in
  `training_data` (real PostgreSQL /db), that SHA-256 dedup holds on
  the second identical run, and that `conversation://run-N` is archived.

- **Phase 6.2 — heartbeat**: new gauge
  `gnuai_heartbeat_timestamp` (unix time of the engine's last activity)
  in `{"command": "metrics"}`.  Associated Prometheus alert:
  `time() - gnuai_heartbeat_timestamp > 10` = dead node.

- **Critical race fix (VM)**: `conversation` and `shard` now run under
  `eng.lock` (like the other commands); `eng.lock` becomes a
  **recursive** mutex (`PTHREAD_MUTEX_RECURSIVE`) because internal
  helpers (persist_scored_instances, autolearn_feedback,
  update_aggregator_state) take it again. Without this lock, the
  multi-turn loop of `conversation` raced the queue worker and killed
  the translator intermittently on the VM (ESTALE "Resource lost").

- **Phase 4.5 — world-agent v3: compute budget**: `{"command":
  "agent", ..., "budget": N}` (bytes, default 1 MiB, cap 64 MiB,
  out of range → `{"invalid": "budget"}`). The budget covers all LLM
  I/O (prompts written + states read) and the session's tool results;
  on overflow the session stops with `"state": "budget_exceeded"` and
  the response reports `"budget"`/`"spent"`. New metric
  `gnuai_agent_budget_exceeded_total`. Tests: `test_agent.sh`
  (budget 200 → budget_exceeded, budget 65536 → done, out of range →
  invalid), `test_agent_e2e.sh` (command on the node + metric),
  `test_engine` (select DESC).
- **Recovery robustness (4.2)**: `orc_engine_recover` now scans the
  most recent runs first (`"order": "id DESC"`) — an interrupted run is
  no longer drowned behind > 128 history runs.
- **Fix**: the agent metrics block was at the tail of `do_metrics` and
  truncated by the slot cap on the VM; it is now emitted first (like the
  canary metrics).

- **Phase 4.4 — model canary**: `{"command": "canary", "model":
  "/path/candidate.nn", "previous": "/path/current.nn", "threshold":
  0.05, "run": {...probe...}}`. Baseline run on the fleet, probe of the
  candidate model on 1 instance (1/N of the online fleet), score =
  1 - max|diff| on the outputs (A4 style); `promote` if score >= 1 -
  threshold (candidate loaded on the whole fleet), automatic `rollback`
  otherwise (restores `previous`). Decision journaled as a
  `canary-promote`/`canary-rollback` incident, both runs persisted.
  Metrics `gnuai_canary_promoted_total` / `gnuai_canary_rolled_back_total`.
  Incident fix: the 2048-o metrics slot was left at its old length when
  the output exceeded the cap. Tests: `test_engine` 127 checks, e2e VM
  `test_canary_e2e.sh` (real .nn, promote + rollback auto journaled).

- **Phase 4.3 — `/llmN` fleet autoscaling**: `orc_instio.online`
  + `orc_instio_scale_to()` (real settrans -a/-fg in node mode, counting
  in dir mode; mount tolerant to EBUSY). Scale-up on submit
  (`ensure_online`, capped at `max`); lazy scale-down on read commands
  after `idle_timeout` s idle (floor `min`). Commands `{"command":
  "scale", "target": N}` and `{"command": "autoscale", "enabled": b,
  "min": m, "max": M, "idle_timeout": s}`; options
  `--min-instances/--max-instances/--idle-timeout/--no-autoscale`.
  Status gains `"online"`, metrics `gnuai_fleet_online/min/max` and
  `gnuai_queue_len`. Placement 4.1 is now computed on the ONLINE fleet.
  Tests: `test_engine` 116 checks, e2e VM `test_autoscale_e2e.sh`
  (32→4, 4→32 < 30 s, 16-instance run → online 16, idle → back to 4).

- **Phase 4.2 — persisted FIFO queue, priorities, cancellation, crash
  recovery**: optional `"priority": N` in the descriptor
  (-99..99, default 0; highest priority first, FIFO within a priority).
  New commands `{"command": "queue"}` (list of pending runs) and
  `{"command": "cancel", "run_id": N}` (queue: removed + journaled
  `incidents.kind="cancelled"`; live run: cooperative cancellation polled
  between instances by the scheduler, final state `"cancelled"`). Status
  gains `"queue_len"`. At init, `orc_engine_recover()` rebuilds the queue
  from `/db`: any `runs` row without a `run_instances` row (submitted but
  never finished = mid-run crash) is re-enqueued under its persisted id
  and replayed; cancelled runs are ignored. Tests: `test_engine.c`
  (98 checks), `test_orchestrate.sh` (contract), e2e VM
  `test_queue_e2e.sh` (kill mid-run -> run replayed, no gap).

- **Phase 4.1 — multi-node placement**: options `--nodes N` / `--fleet M`
  (default 1 / 64), `orc_instio_set_nodes` / `orc_instio_set_fleet` /
  `orc_instio_per_node` / `orc_inst_node_of`. The scheduler places
  instance k in round-robin (`node = k % nodes`, `id` per node). The
  JSON status gains `"nodes": N`, `"node": k` per instance and a final
  `"placement": [c0,...,cN-1]` array. e2e VM test
  `test_multinode_e2e.sh`: 32 instances on 4 nodes → `[8,8,8,8]`,
  32/32 OK.

- **Phase 1.5 — `.llm` sharding pipeline**: `{"command": "shard"}` detects
  the `LLM1` magic and splits the transformer into a pipeline on /llm1..N
  (block ranges `llm slice`, hidden D=32 passed as %.9g, per-shard
  KV-cache, last shard samples). In argmax, sharded decoding is
  bit-identical to local decoding (e2e VM test `test_shard_llm_e2e.sh`).
  New wire helpers: `orc_neuron_input_line9`, `orc_llm_parse_hidden`,
  `orc_llm_parse_next`.

- **C3 — chained sharding (phase E3)**: `{"command": "shard", "model", "shards", "run"}`
  splits a `.nn` (v2/v3/v4/v5, sparse 64-bit v3) into contiguous slices
  played on /llm1..N (`load` + `slice A:B` + `input`); boundaries only
  fall after a layer ≤ ORC_MAX_INPUT (text chaining). Sharded forward ==
  local forward to 1e-6 (e2e VM test `tests/test_shard_big_e2e.sh`,
  model 64,10^6,64,10^6,64,10 ≈ 2.56×10^8 logical weights on 3 shards).

- **World-agent v1**: `{"command": "agent", "goal", "tools", "max_turns",
  "instance"}` — bounded loop on /llm<N>, in-process executed tool
  allowlist, replayable run, `agent://run-N` transcript, metrics
  `gnuai_agent_runs_total` / `gnuai_agent_turns_total`
- **World-agent v2**: `"fleet": N` (majority vote of the `Agent:` lines
  on /llm1..N), real `web_get` via the /web node (httpfs), `node_write`
  restricted to /tmp/gnuai-agent/
- **Security**: JSON escaping of `where_col`/`where_val` in /db selects;
  serialization of static buffers shared between the worker thread and
  the command thread (mutex `orc_db` + `eng.lock`)
- `history` now carries `run_id`; `scripts/gnuai.sh` writes in O_APPEND
  (nodes answer EROFS to O_TRUNC)
- `tests/test_security.sh`: command-parser injection/robustness

### Added

- **Iterative versioning**: `scripts/release.sh iterate` (auto patch bump
  at each iteration: 0.1.0 → 0.1.1 → 0.1.2 …, `--all` for the whole stack),
  helper `scripts/version.sh` (`--next`, `--check`), doc `docs/VERSIONING.md`
  (section "Iterative versioning").

### Fixed

- **`src/neuron.c` — out-of-bounds read in `orc_neuron_parse_outputs`**:
  `strtol`/`strchr`/`strtod` scanned past `text_len` (ASan
  `global-buffer-overflow` reproduced via `tests/test_contract.c`, whose
  82-byte state literal was passed a length of 90). All scans are now
  bounded by `text_len`; the test uses `sizeof state_text - 1` so the
  length can no longer drift.
- **`src/contract.c` — `atoi()` on an attacker-controlled digit run**:
  undefined behavior on overflow (confirmed under UBSan); replaced by
  a bounded saturating conversion, same acceptance semantics.
- **`src/storage_db.c` — one-byte out-of-bounds write in pipe mode**:
  the NUL was written at `resp[total + r]`; when the response exactly
  filled `ORC_DB_RESP_MAX`, one byte overflowed the buffer. The read now
  always keeps one byte for the NUL.
- **JSON injection via `topology`**: text fields were interpolated as-is
  (`%s`) into the `/db` instruction lines (`orc_db_write_run`/
  `orc_db_write_instance`) and into the status JSON (`build_status`,
  `src/orchestrate.c`); a topology containing `"` produced invalid JSON
  on both sides. Added `put_json_str` / `json_escape`, verified end to
  end with a fake `/db` `dbexec:` (JSON validated by `json.loads`).
- **`src/scheduler.c`**: the return value of `orc_storage_json_vector`
  was ignored — a failed render would have used an uninitialized stack
  buffer; fallback to `null` now.
