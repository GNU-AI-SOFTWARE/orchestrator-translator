<!--
SPDX-License-Identifier: GPL-3.0-or-later
SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

This file is part of the Orchestrator Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# orchestrator-translator — SPEC (frozen contracts, phases 0–1)

This document restates, as implemented, the contracts frozen by
`PLAN.md` (sections 3.3, 4 and 5, phases 0–1). It serves as a
cross-reference with `neuron-translator` (instance contract),
`data-base-translator` (`orchestrator → database` contract) and
`inference-translator` (trio JSON).

## 1. Mount points (frozen)

| Node | Role | Phase |
|---|---|---|
| `/orchestrate` | this translator: commands in `write`, `status`/`result` in `read` | 1 |
| `/llm<N>` | `neuron-translator` instances mounted by the scheduler | 1 |
| `/db` | PostgreSQL persistence via `data-base-translator` | 1 |
| `/web` | HTTP transport via `httpfs-translator` | 3 |
| `/inference` | structured interface request | 3 |

## 2. `orchestrator → neuron` contract (frozen, as implemented)

The scheduler mounts each instance (`settrans -a /llm<N>
<hurd/sigmoid-neuron-translator>`, configurable binary), then for
each instance:

1. topology `write`: one line `10,20,5` (integers ≥ 1 separated
   by commas, ≥ 2 layers — `parse_config_string` format).
2. input vector `write`: one line `0.5,0.3` (floats separated by
   commas — `parse_input_string` format; the forward pass only
   runs when the vector is complete).
3. status text `read`: the output is extracted from the
   `[<i>]: <value>` lines (`Output:` section of the text served by
   the instance).

An input vector is limited to **64 values** in phase 1: the
`neuron-translator` command interface processes one write per line
and caps a command at 1023 bytes (limiting the vector is the MVP
choice; raising this limit belongs to the `stats`/seed review of
phase 5).

## 3. `orchestrator → database` contract (frozen on the data-base side)

Only via `/db` and its line protocol (see `data-base-translator`'s
SPEC.md):

- `{"table": "runs", "row": {"descriptor": <raw descriptor>,
  "aggregate_strategy": "<strategy>"}}` → `{"ok": true, "id": N}` ;
- `{"table": "run_instances", "row": {"run_id": N, "topology":
  "<t>", "input": [<vector>], "output": [<vector>] or null,
  "status": "ok" | "failed"}}` → `{"ok": true, "id": M}`.

The `run` is inserted **before** the first instance (durability
from the first execution), each `run_instances` **as soon as it is
collected**. `final_output` stays NULL in phase 1: the `/db` contract
does not yet offer an update operation (joint review with phase 2
of data-base-translator); the aggregated result remains served by
`/orchestrate/result`.

## 4. Storage layer: `storage_write` / `storage_read`

Single interface (PLAN section 4), two implementations:

| Backend | Usage | Transport |
|---|---|---|
| `db` (default) | production | POSIX node `/db` (translator mounted) — or, for off-Hurd integration, the `db-translator` verification binary spawned as a child process (`dbexec`), same line protocol |
| `mem` | **unit tests only, never in production** | memory |

## 5. The `/orchestrate` node in phase 1 (trivfs)

MVP `trivfs`: a single node, protocol "one JSON line in, one JSON
line served on `read`", one cursor per reader (the same mechanism as
`/db`). The `/orchestrate/status` and `/orchestrate/result` tree
(netfs) will serve the same JSON in phase 2+; in phase 1, each role
is obtained through the protocol:

```
echo '{"run": {"instances": 2, "topologies": ["2,4,1"], "input": [0.5, 0.3], "aggregate": "majority"}}' | tee /orchestrate
cat /orchestrate          # → the result (type 3)
echo '{"command": "status"}' | tee /orchestrate && cat /orchestrate    # → the state (type 2)
echo '{"command": "result"}' | tee /orchestrate && cat /orchestrate   # → the last result
```

A bare descriptor (`{"instances": …}` without `run`) is accepted
as a `run` command. Execution is synchronous in phase 1: the
`write` returns when the run is finished (parallelism and
in-progress tracking: phase 2).

## 6. Task descriptor (frozen)

One JSON line, a single object:

```json
{"instances": 3, "topologies": ["10,20,5", "10,30,5"], "input": [0.5, 0.3], "aggregate": "majority"}
```

- `instances`: required integer, 1..64 ;
- `topologies`: required array of strings (≥ 1), each topology
  ≤ 63 bytes, cycled if fewer than `instances` ;
- `input`: required array of numbers, 1..64 values ;
- `aggregate`: `"majority"` | `"mean"`, required ;
- unknown key, unexpected type, out-of-range value → response
  `{"invalid": "<reason>"}` (`line`, `json`, `field`, `type`,
  `value`, `key`, `toolong`), never a POSIX error.

The descriptor is persisted **verbatim** in
`runs.descriptor`.

## 7. Trio JSON `request`/`status`/result (frozen with inference-translator)

**Type 2 — `status`** (served by `{"command": "status"}`):

```json
{"run_id": 12, "state": "done", "instances": [
  {"id": 1, "topology": "2,4,1", "state": "done"},
  {"id": 2, "topology": "2,4,1", "state": "failed"}]}
```

Run `state`: `idle` (before any run), `done`, `failed` (no instance
produced output). Instance `state`: `done`, `failed`.
(`running`/`busy` will appear with the phase 2 supervisor.)

**Type 3 — `result`** (served after a run, or by
`{"command": "result"}`):

```json
{"run_id": 12, "state": "done", "aggregate_strategy": "majority",
 "output": "[0.0, 1.0]", "confidence": 0.667}
```

- `output`: the aggregated vector, serialized as a string.
- `confidence`: share of instances **in full agreement** with the
  aggregated output — for `majority`, same bits (threshold 0.5) on
  every component; for `mean`, deviation < 0.25 on every component.
- no result: `{"empty": true}`.
- transport failure (instance or `/db` unreachable): `EIO` on
  `write`, the read slot is unchanged.

## 8. Aggregation (phase 1)

- **`majority`**: per component, bit = `value ≥ 0.5`; the majority
  bit wins (tie → 1); the aggregated component is `1.0` or `0.0`.
- **`mean`**: uniform arithmetic mean per component.
- Missing components of a shorter instance: counted as `0.0`.
  Learned weights arrive in phase 5.

## 9. Assumed limits in phase 1

- Sequential instance execution (parallelism: phase 2);
  single-threaded trivfs server: no shared mutable state without a
  lock, one read cursor per open file.
- One command line per `write` (64 KiB limit); contract errors are
  responses, only transport fails with `EIO`.
- `final_output` not persisted (see section 3); instance `seed` and
  `score` NULL (seed and evaluation: phase 5).
