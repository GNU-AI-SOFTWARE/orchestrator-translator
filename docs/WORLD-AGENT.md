<!--
SPDX-License-Identifier: GPL-3.0-or-later
SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

This file is part of the Orchestrator Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# World agent — `{"command": "agent"}` on `/orchestrate`

Implemented in `src/agent.c` (spec: `docs/PROMPT-world-agent.md`).

## Contract

One JSON line on `/orchestrate`:

```json
{"command": "agent", "goal": "...", "tools": ["db_insert"], "max_turns": 4, "instance": 1}
```

- `goal` — required, 1..4096 chars.
- `tools` — optional subset of the allowlist `node_read node_write
  db_select db_insert web_get run replay history watch status metrics`.
  Default: read-only tools + `db_insert`.  Anything else (e.g.
  `"shell"`) → `{"invalid": "value"}`.
- `max_turns` — 1..64, default 16.  `max_turns > 64` → invalid.
- `instance` — 1..64, default 1 (the `/llm<N>` the agent talks to).
- `budget` — world-agent v3 (phase 4.5): compute budget in bytes,
  default 1 MiB, cap 64 MiB (out of range → `{"invalid": "value"}` on
  `budget`).  It covers all LLM I/O (prompts written + states read)
  plus tool results of the session; when exceeded the session stops
  with `"state": "budget_exceeded"` and the response reports
  `"budget"` and `"spent"`.  Metric
  `gnuai_agent_budget_exceeded_total`.
- `fleet` — world-agent v2: 1..64, default 1.  The prompt is written to
  `/llm1..N`, every state is read back, and the **majority Agent: line
  wins the turn** (exact match, tie → lowest instance id).  The
  response reports `"fleet": N` and `"votes": <winner count>`.

Response (one line):

```json
{"run_id": 1, "state": "done", "agent": {"goal": "...", "instance": 1,
 "turns": 1, "trace": [{"turn": 1, "tool": "db_insert"}], "answer": "pong"}}
```

`state` is `done` (the LLM answered), `max_turns` (turn budget
exhausted) or `error` (transport/parse/tool failure).

## Loop (one turn)

1. Build a bounded prompt (goal + turn + trace tail).
2. Write it as **one line** on `/llm<instance>` via the instance
   transport (`orc_instio`).
3. Read the state text back.  In `dir:` mode (scripted LLM) the read
   polls ~5 s until the state differs from the pre-write baseline.
4. Extract the `Agent:` section and parse ONE JSON line:
   `{"tool": ..., "args": ...}` or `{"answer": ...}`.
5. Execute the tool **in-process, bounded (≤ 64 KiB result)**:
   - `db_insert` → `training_data` row (source_url/content/checksum);
   - `db_select` → whitelisted read of one table;
   - `node_read` → bounded read of an absolute node path;
   - `status`/`watch`/`history`/`metrics`/`replay` → ok stubs;
   - `web_get` → reads `/web/<host>/<path>` through the httpfs
     translator (http:// URLs only, bounded 60 KiB) — no direct
     network egress from the orchestrator; clean error when `/web`
     is not mounted;
   - `node_write` → only under the `/tmp/gnuai-agent/` prefix
     (0600), everything else is a clean refusal;
   - `run`/`replay` → clean refusal (no re-entrant scheduling from
     inside an agent loop).

The session is persisted as a run row (replayable through
`{"command": "replay", "run_id": N}`) and the transcript is archived
in `training_data` as `agent://run-N` (SHA-256 deduped), exactly like
`conversation://`.

## Metrics

`{"command": "metrics"}` now also exposes `gnuai_agent_runs_total` and
`gnuai_agent_turns_total`.

## Scripting the LLM

The LLM is **scriptable by one plain `.sh`** calling the translator
node files directly — no daemon, no special API:

```sh
printf '%s\n' 'ping' >> /llm1.in   # one command
cat /llm1.out                       # the state text
```

`tests/llm-stub.sh` is the reference scripted LLM (copies
`resp<N>` over `llm<N>.out` for each new line N of `llm<N>.in`);
`scripts/llm-say.sh` is the one-liner for interactive use.

## Tests

- `tests/test_agent.sh` — acceptance on any POSIX host (`dir:` + `mem`).
- `tests/test_agent_e2e.sh` — end-to-end on the Hurd VM
  (`GNUAI_VM_TEST=1`, real `/orchestrate` + `/llm<N>` nodes).
- `tests/test_scriptable.sh` — the whole stack driven from one `.sh`.
- `tests/fuzz.sh` — seeds include `agent` mutations.
