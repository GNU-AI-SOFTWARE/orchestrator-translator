<!--
SPDX-License-Identifier: GPL-3.0-or-later
SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

This file is part of the Orchestrator Translator and is free software:
you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation,
either version 3 of the License, or (at your option) any later version.
-->

# Prompt — "world agent" mode (to implement IN orchestrator-translator)

> Prompt to hand to a coding agent as-is. Objective: give
> `/orchestrate` an `agent` command that turns the GNU AI stack into a
> **"world agent"**: a loop that makes the LLM act on the system through
> tools. The LLM is **scriptable by a plain `.sh` file that calls the
> translators directly** — no daemon, no special API, no direct model access.

## 0. License and intellectual-property rules (to be followed to the letter)

- The produced code must be **100% original**. Inspiration comes from
  Mistral's agent patterns (tool-calling / ReAct loop, *function calling*
  JSON schema): general ideas are not protectable, **but no line of code
  from Mistral (or any other project) may be copied**, even "rewritten".
- Every new file carries in its header:
  `SPDX-License-Identifier: GPL-3.0-or-later` (+ a
  `SPDX-FileCopyrightText` line), like the rest of the tree.
- No secret (key, token, `.env`) in code, tests or logs.
- No network traffic outside the loopback / VM (no tunnel, no public
  listener, no external egress).

## 1. Where the code goes (frozen architecture decision)

The world agent is coded **in orchestrator-translator only**:

| File | Role |
|---|---|
| `src/contract.h` | add `ORC_CMD_AGENT` to `enum orc_command` |
| `src/parse.c` | parse the `agent` command (same style and bounds as `watch`/`autolearn`, lines ~131-139 and ~270) |
| `src/orchestrate.c` | dispatch the command (dispatch area near `status`, ~line 1169) to the agent engine |
| `src/agent.c`, `src/agent.h` | **new**: the agent loop, the tools, the trace |
| `src/instio.c/.h` | transport **unchanged**: the agent talks to the instances ONLY via `orc_instio` (`node:/llm` on Hurd, `dir:<path>` in tests) |
| `src/neuron.c/.h` | existing wire formats (`orc_neuron_input_line`, `orc_neuron_parse_outputs`) |
| `src/storage.h`, `src/storage_db.c` | persistence of the agent session in `/db` |
| `src/scheduler.c/.h` | existing FIFO queue: an `agent` submitted during an active run is queued, never rejected `busy` |
| `scripts/gnuai.sh` | **new**: drive GNU AI directly from the translator commands (see §5) |
| `scripts/llm-say.sh` | **new**: the `/llm<N>` special case of `gnuai.sh` (see §4) |
| `tests/llm-stub.sh` | **new**: scripted LLM for the tests, in ONE file that touches the translator node files directly (see §6) |
| `tests/test_agent.sh`, `tests/test_agent_e2e.sh`, `tests/test_scriptable.sh` | acceptance tests (see §6) |
| `SPEC.md`, `README.md`, `PLAN.md` | document the command and the contract |

**Forbidden**: modifying the model weights, reading the `.nn` file
directly, linking a neuron-translator library, opening a socket, or
introducing a daemon/spy file in the orchestrator.

## 2. Command contract (frozen, to be implemented as-is)

One JSON line per `write` on `/orchestrate`, one response line per `read`
(same protocol as the other commands):

```json
{"command": "agent", "goal": "<text 1..4096 chars>",
 "tools": ["db_insert", "status"], "max_turns": 8, "instance": 1}
```

- `goal`: **required**, string of 1..4096 chars.
- `tools`: optional, array of tool names (subset of the allowlist §3),
  default = read-only tools + `db_insert`.
- `max_turns`: optional, integer 1..64, default 16.
- `instance`: optional, integer ≥ 1, default 1 → which `/llm<N>` drives.
- Any violation → the usual `{"invalid": "<reason>"}` response.

Response (one JSON line):

```json
{"run_id": 7, "state": "done",
 "agent": {"goal": "...", "instance": 1, "turns": 3,
   "trace": [{"turn": 1, "sent": "<text sent to the node>",
              "received": "<line read>",
              "action": {"tool": "db_insert", "args": {...}},
              "result": {...}}],
   "answer": "final text"}}
```

- `state`: `"done"` (an `answer` was received), `"max_turns"` (cap
  reached without an answer), `"error"` (tool failure, `"error"` field).
- Each turn is persisted in `/db` before the tool runs (crash recovery via
  the existing `{"command": "replay", "run_id": N}`); the transcript is
  archived in `training_data` with `source_url = "agent://run-<N>"` (same
  pattern as `conversation://`).
- E5 metrics: add `gnuai_agent_runs_total` and
  `gnuai_agent_turns_total` to `{"command": "metrics"}`.

## 3. Tools exposed to the LLM (executed orchestrator-side, one per turn)

The agent runs **no shell** and accesses **no arbitrary file**.
Allowlist (strict JSON schema, args bounded by `ORC_MAX_LINE`):

- `node_read {"node": "/llm2"}` → node state (POSIX read on the mounted translator).
- `node_write {"node": "/llm2", "line": "..."}` → append a command line on another node.
- `db_select {"table": "...", "filter": {...}}` → via `storage_read`.
- `db_insert {"table": "...", "row": {...}}` → via `storage_write_*`.
- `web_get {"url": "http://..."}` → GET only, via the existing `fetch`
  mechanism, loopback/VM only.
- `run {"descriptor": {...}}` → sub-run via the FIFO queue (never rejected `busy`).
- `replay {"run_id": N}`, `history {}`, `watch {}`, `status {}`, `metrics {}` → read-only introspection (existing handlers reused).

Unknown tool or outside the allowlist → `{"invalid": "..."}` or
`state: "error"`; never executed.

## 4. Script the LLM: a plain `.sh` file calls the translator directly

This is the official scripting interface of the LLM. **No daemon, no
special API**: a plain script makes two POSIX calls on the mounted node —
`write` of the command/input line, `read` of the state — exactly like
`scripts/llm-say.sh`:

```sh
#!/bin/sh
# llm-say.sh — script the LLM through its translator node ONLY.
# usage: llm-say.sh /llm1 "texte du prompt"
node=$1; shift
if [ -e "$node/input" ]; then
    printf '%s\n' "$*" > "$node/input"   # entrée texte (phase 4) du nœud
else
    printf '%s\n' "$*" > "$node"         # ligne de commande sur le nœud
fi
cat "$node"                               # read de l'état
```

- On GNU/Hurd with the neuron mounted: `scripts/llm-say.sh /llm1 "question"`.
- In tests (`dir:` transport) the "node" is the file pair `llm<N>.in`
  (appended commands) / `llm<N>.out` (read state): a plain script does
  `printf '%s\n' "$line" >> llm1.in` then `cat llm1.out`. That is exactly
  what `tests/llm-stub.sh` does, ONE self-contained `.sh` file that plays
  the LLM for the tests — `test_agent.sh` only launches it in the
  background.
- The **detailed system prompt sent to the LLM each turn** (role, world
  of the translators, output contract `{"tool": ...}` / `{"answer": ...}`,
  tool schemas, security rules, session example) is frozen in
  **`prompts/world-agent.md`** — injected verbatim, followed by
  `Objectif : <goal>` and the JSON trace.
- Consequence for the agent: per turn, the orchestrator (a) builds the
  text prompt (preamble `prompts/world-agent.md` + `goal` + trace, capped
  at `ORC_MAX_LINE`), (b) writes it as ONE line on `/llm<instance>` via
  `orc_instio`, (c) **polls** the node state until it changes (5 s
  timeout) — this poll is what lets any plain `.sh` replace the LLM,
  (d) extracts the `Agent:` section of the state and reads ONE JSON line:
  `{"tool": "<name>", "args": {...}}` → run tool §3, bounded result
  (≤ 64 KiB) in the trace, next turn; or `{"answer": "<text>"}` →
  `state: "done"`. Cap `max_turns` → `state: "max_turns"`.
- The text codec (input 256 bytes/position; output = argmax over 256
  logits) is the neuron's public phase 4 codec (`SPEC.md` neuron §2);
  rewrite it in `src/agent.c` without copying external code.

## 5. GNU AI drivable directly from the translator commands

This is the central property: **the whole project is driven by writing a
command line on a translator node and reading the response line** — from
any plain `.sh` file, without a special API:

| Node | Command (one line written on the node) | Response (read) |
|---|---|---|
| `/orchestrate` | run descriptor, `{"command": "agent", "goal": ...}`, `status`, `result`, `history`, `metrics`, `replay`, … | trio JSON / JSON line |
| `/db` | `{"table": ..., "row": ...}` or `{"select": ...}` | `{"ok": true, "id": N}`, JSON lines |
| `/llm<N>` (+ `/input`) | command line / text | neuron state (`Output:`, `Agent:`) |
| `/web/<url>` | none (implicit GET) | content; `…/status` for the HTTP code |
| `/entrainement` | `inference` client commands | training reports |

A plain `.sh` is enough — `scripts/gnuai.sh` is the generic driver:

```sh
scripts/gnuai.sh /orchestrate '{"command": "status"}'
scripts/gnuai.sh /orchestrate '{"command": "agent", "goal": "...", "max_turns": 8}'
scripts/gnuai.sh /db '{"table": "training_data", "row": {"source_url": "...", "content": "...", "checksum": "..."}}'
scripts/llm-say.sh /llm1 "question"        # cas particulier /llm<N>
```

(`gnuai.sh <node> '<command>'` = `printf '%s\n' "$cmd" | tee "$node"` then
`cat "$node"`; in host verification mode: `echo '<command>' | gnuai.sh
--stdin src/orchestrator-translator --instances dir:inst --storage mem`.)

The **world agent is only one of these commands**: `{"command": "agent"}`
on `/orchestrate`, scriptable like `status` or a run. Over HTTP,
`POST /agent` on `gnuai-api` (same pattern as `POST /run`). Demo:
`scripts/agent-demo.sh`. The test `tests/test_scriptable.sh` drives the
whole stack (run, status, result, history, metrics, replay, /llm) only
through node commands, from a single `.sh` script.

## 6. Tests to deliver / to make pass (provided in this PR)

- `tests/llm-stub.sh` — **the LLM scripted as a plain `.sh` file**: for
  each new line N added to `llm<N>.in`, copy `replies/resp<N>` over
  `llm<N>.out`. No link to the orchestrator, only direct calls to the
  translator node files.
- `tests/test_agent.sh` — host, all POSIX, no Hurd nor PostgreSQL:
  launches `tests/llm-stub.sh` in the background, `dir:` + `mem`
  transport. Scenarios: 1-turn answer; 2 turns `db_insert` then `answer`
  (assertions on `state`, `turns`, trace order, lines written on
  `llm1.in`); `max_turns` cap; missing `goal` / unknown tool /
  `max_turns` > 64 → `{"invalid": ...}`; `replay` of the agent run;
  **direct scriptability**: a plain `sh -c 'printf ... >> llm1.in; cat
  llm1.out'` drives the node without the stub. **Skip (77)** as long as
  `{"command": "agent"}` is not implemented.
- `tests/test_agent_e2e.sh` — QEMU Hurd VM (`GNUAI_VM_TEST=1` and
  `/orchestrate` mounted, otherwise skip 77): command via the
  `/orchestrate` node (with `scripts/gnuai.sh`), `history`, `POST /agent`
  (loopback), and `scripts/llm-say.sh /llm1 "ping"` against the real
  mounted neuron.
- `tests/test_scriptable.sh` — **GNU AI drivable directly from the
  translator commands**: a single `.sh` script drives run, status,
  result, history, metrics, replay on `/orchestrate` and the `/llm<N>`
  node, only through "one line written, one line read".
- `tests/Makefile.am`: register the scripts (`TESTS`, `EXTRA_DIST`:
  `test_agent.sh`, `test_agent_e2e.sh`, `test_scriptable.sh`, `llm-stub.sh`).
- `tests/fuzz.sh`: `agent` seeds (parser mutation, 0 crash).
- `make check` must stay green (existing + new tests).

## 7. Acceptance criteria

- [ ] `make check` green on the host; `tests/test_agent.sh` passes (no
  more skip 77) and `tests/test_scriptable.sh` passes (GNU AI driven only
  through translator commands, from a plain `.sh`).
- [ ] E2E VM: `tests/test_agent_e2e.sh` passes with `GNUAI_VM_TEST=1`,
  including `llm-say.sh /llm1 "ping"`.
- [ ] The LLM is scriptable by a plain `.sh` calling the translator
  directly (`scripts/llm-say.sh`, `tests/llm-stub.sh`) — demonstrated by
  the tests, with no daemon on the orchestrator side.
- [ ] Fuzz: 2000 mutations of `agent` commands, 0 crash, clean `invalid`
  rejections.
- [ ] No perf regression (dense forward < 200 µs, 32-run < 10 s,
  `docs/BENCHMARKS.md` thresholds).
- [ ] Crash recovery: `replay` replays the agent session.
- [ ] FIFO queue: an `agent` submitted during an active run →
  `{"state": "queued", "position": N}`.
- [ ] GPL-3.0-or-later headers on every new file; **no code copied from
  Mistral or elsewhere**.
- [ ] No secret, no external URL, no personal data in code, tests or logs.
- [ ] `SPEC.md` / `README.md` / `PLAN.md` up to date; `docs/WORLD-AGENT.md` added.

## 8. Prohibitions

- Do not code the agent loop anywhere but in orchestrator-translator.
- Do not address the LLM other than by POSIX I/O on the mounted translator
  node (write/read) — scriptable by a plain `.sh`, not by an internal
  daemon.
- Do not copy code from Mistral (or others): conceptual inspiration only.
- Do not expose the sandbox (no tunnel, no public listener, no egress).
- Do not break the frozen contracts: trio JSON, `/db` and `/orchestrate`
  protocols, loadable `.nn` v2/v3/v4, no weight mutation during inference.
- Do not commit binaries, keys, or `.env`.
