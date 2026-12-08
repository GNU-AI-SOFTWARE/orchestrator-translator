#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Acceptance test of the world-agent command ({"command": "agent"}).
# The LLM is SCRIPTED BY ONE SIMPLE FILE — tests/llm-stub.sh — which
# calls the translator node files directly (llm<N>.in / llm<N>.out),
# exactly like any plain .sh can (see scripts/llm-say.sh).  No daemon
# inside the orchestrator, no special API.
#
# Runs on any POSIX system, without Hurd, without PostgreSQL.
# Skips (77) while {"command": "agent"} is not implemented.

set -u

HERE=$(cd "$(dirname "$0")" && pwd)

# The verification binary speaks the line protocol on stdio: on
# GNU/Hurd it is built as orchestrator-translator-repl; everywhere
# else orchestrator-translator IS the verification binary.
BINARY="${1:-../src/orchestrator-translator}"
if [ -z "${1:-}" ] && [ -x ../src/orchestrator-translator-repl ]; then
    BINARY=../src/orchestrator-translator-repl
fi
FAIL=0
WORK=""
LLM_PID=""

say() { printf '%s\n' "$*"; }
fail() { say "test_agent: FAIL: $*"; FAIL=1; }

cleanup() {
    [ -n "$LLM_PID" ] && kill "$LLM_PID" 2>/dev/null
    [ -n "$WORK" ] && rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

if [ ! -x "$BINARY" ]; then
    say "test_agent: SKIP: $BINARY not built"
    exit 77
fi

WORK=$(mktemp -d)

# The scripted LLM: ONE simple file, calling the node files directly.
"$HERE/llm-stub.sh" "$WORK" 1 "$WORK" &
LLM_PID=$!

agent() {
    # $1: one command line; prints the response line
    printf '%s\n' "$1" | "$BINARY" --instances "dir:$WORK" \
        --storage mem 2>/dev/null
}

reset_instance() {
    : > "$WORK/llm1.in"
    echo 0 > "$WORK/n"
    printf 'Agent:\n{"answer": "idle"}\n' > "$WORK/llm1.out"
    rm -f "$WORK"/resp*
}

# --- 0. Probe: is the agent command implemented? ----------------------
reset_instance
printf 'Agent:\n{"answer": "pong"}\n' > "$WORK/resp1"
PROBE=$(agent '{"command": "agent", "goal": "ping"}')
case "$PROBE" in
    *'"invalid"'*)
        say "test_agent: SKIP: {\"command\": \"agent\"} not implemented yet"
        exit 77
        ;;
esac

# --- 1. One-turn answer ------------------------------------------------
reset_instance
printf 'Agent:\n{"answer": "pong"}\n' > "$WORK/resp1"
R=$(agent '{"command": "agent", "goal": "ping"}')
printf '%s' "$R" | grep -q '"state": "done"' \
    || fail "one-turn agent must end done: $R"
printf '%s' "$R" | grep -q '"turns": 1' \
    || fail "one-turn agent must report turns 1: $R"
printf '%s' "$R" | grep -q '"answer": "pong"' \
    || fail "answer must be pong: $R"
printf '%s' "$R" | grep -q '"run_id":' \
    || fail "agent session must get a run_id: $R"
[ "$(wc -l < "$WORK/llm1.in" | tr -d ' ')" = 1 ] \
    || fail "exactly one prompt line must be written to llm1.in"

# --- 2. Two turns: db_insert tool, then answer -------------------------
reset_instance
printf 'Agent:\n{"tool": "db_insert", "args": {"table": "training_data", "row": {"source_url": "agent://test", "content": "hello", "checksum": "deadbeef"}}}\n' > "$WORK/resp1"
printf 'Agent:\n{"answer": "stored"}\n' > "$WORK/resp2"
R=$(agent '{"command": "agent", "goal": "store hello in /db then answer", "tools": ["db_insert"], "max_turns": 4}')
printf '%s' "$R" | grep -q '"state": "done"' \
    || fail "two-turn agent must end done: $R"
printf '%s' "$R" | grep -q '"turns": 2' \
    || fail "two-turn agent must report turns 2: $R"
printf '%s' "$R" | grep -q '"db_insert"' \
    || fail "trace must contain the db_insert action: $R"
printf '%s' "$R" | grep -q '"answer": "stored"' \
    || fail "final answer must be stored: $R"
[ "$(wc -l < "$WORK/llm1.in" | tr -d ' ')" = 2 ] \
    || fail "two prompt lines must be written to llm1.in"

# --- 3. max_turns cap ---------------------------------------------------
reset_instance
printf 'Agent:\n{"tool": "status", "args": {}}\n' > "$WORK/resp1"
cp "$WORK/resp1" "$WORK/resp2"
R=$(agent '{"command": "agent", "goal": "loop forever", "max_turns": 2}')
printf '%s' "$R" | grep -q '"state": "max_turns"' \
    || fail "agent must stop at max_turns: $R"
printf '%s' "$R" | grep -q '"turns": 2' \
    || fail "turns must equal max_turns 2: $R"

# --- 4. Contract violations --------------------------------------------
R=$(agent '{"command": "agent"}')
printf '%s' "$R" | grep -q '"invalid"' \
    || fail "missing goal must be invalid: $R"
R=$(agent '{"command": "agent", "goal": "x", "tools": ["shell"]}')
printf '%s' "$R" | grep -q '"invalid"' \
    || fail "tool shell is not in the allowlist: $R"
R=$(agent '{"command": "agent", "goal": "x", "max_turns": 999}')
printf '%s' "$R" | grep -q '"invalid"' \
    || fail "max_turns 999 must be invalid (cap 64): $R"

# --- 5. Replay of an agent session --------------------------------------
reset_instance
printf 'Agent:\n{"answer": "pong"}\n' > "$WORK/resp1"
IN='{"command": "agent", "goal": "ping"}
{"command": "replay", "run_id": 1}'
OUT=$(printf '%s\n' "$IN" | "$BINARY" --instances "dir:$WORK" \
    --storage mem 2>/dev/null)
L2=$(printf '%s\n' "$OUT" | sed -n '2p')
printf '%s' "$L2" | grep -q '"run_id": 1' \
    || fail "replay must return run_id 1: $L2"
case "$L2" in
    *'"invalid"'*) fail "replay of an agent run must not be invalid: $L2" ;;
esac

# --- 6b. Fleet vote: /llm1..3 answer, majority wins ----------------------
for i in 1 2 3; do
    : > "$WORK/llm$i.in"
    printf 'Agent:\n{"answer": "idle"}\n' > "$WORK/llm$i.out"
    echo 0 > "$WORK/n$i"
    mkdir -p "$WORK/r$i"
done
"$HERE/llm-stub.sh" "$WORK" 1 "$WORK/r1" & P1=$!
"$HERE/llm-stub.sh" "$WORK" 2 "$WORK/r2" & P2=$!
"$HERE/llm-stub.sh" "$WORK" 3 "$WORK/r3" & P3=$!
sleep 0.3
printf 'Agent:\n{"answer": "pong"}\n' > "$WORK/r1/resp1"
printf 'Agent:\n{"answer": "pong"}\n' > "$WORK/r2/resp1"
printf 'Agent:\n{"answer": "WRONG"}\n' > "$WORK/r3/resp1"
R=$(agent '{"command": "agent", "goal": "vote", "fleet": 3}')
printf '%s' "$R" | grep -q '"state": "done"' || fail "fleet vote must end done: $R"
printf '%s' "$R" | grep -q '"answer": "pong"' || fail "majority answer must win: $R"
printf '%s' "$R" | grep -q '"votes": 2' || fail "winner must have 2 votes: $R"
printf '%s' "$R" | grep -q '"fleet": 3' || fail "fleet must be reported: $R"
kill $P1 $P2 $P3 2>/dev/null
for i in 1 2 3; do rm -f "$WORK"/llm$i.in "$WORK"/llm$i.out "$WORK"/n$i; done
reset_instance

# --- 6c. node_write sandbox: only /tmp/gnuai-agent/ is writable ---------
mkdir -p /tmp/gnuai-agent
reset_instance
printf 'Agent:\n{"tool": "node_write", "args": {"node": "/etc/passwd", "data": "x"}}\n' > "$WORK/resp1"
R=$(agent '{"command": "agent", "goal": "write", "tools": ["node_write"]}')
printf '%s' "$R" | grep -q '"state": "error"' \
    || fail "node_write outside the sandbox must fail the turn: $R"
reset_instance
printf 'Agent:\n{"tool": "node_write", "args": {"node": "/tmp/gnuai-agent/note.txt", "data": "hello"}}\n' > "$WORK/resp1"
printf 'Agent:\n{"answer": "written"}\n' > "$WORK/resp2"
R=$(agent '{"command": "agent", "goal": "write", "tools": ["node_write"], "max_turns": 3}')
printf '%s' "$R" | grep -q '"state": "done"' || fail "sandboxed node_write must work: $R"
[ "$(cat /tmp/gnuai-agent/note.txt 2>/dev/null)" = "hello" ] \
    || fail "node_write must have written the file"
rm -f /tmp/gnuai-agent/note.txt

# --- 6d. web_get: clean refusal without /web, real read with it ----------
reset_instance
printf 'Agent:\n{"tool": "web_get", "args": {"url": "http://example.org/"}}\n' > "$WORK/resp1"
R=$(agent '{"command": "agent", "goal": "fetch", "tools": ["web_get"]}')
if [ -e /web ]; then
    # /web mounted (Hurd VM): the tool must answer, never crash
    printf '%s' "$R" | grep -q '"state"' || fail "web_get with /web must answer: $R"
else
    printf '%s' "$R" | grep -q '"state": "error"' \
        || fail "web_get without /web must fail the turn cleanly: $R"
fi
R=$(agent '{"command": "agent", "goal": "fetch"}')
printf '%s' "$R" | grep -q '"state"' || fail "agent without web_get tool must still answer: $R"

# --- 6. The LLM is scriptable by ONE plain .sh calling the translator ---
# Directly, without the stub: write a line on the node, read its state.
reset_instance
S=$(sh -c "printf '%s\n' 'ping' >> '$WORK/llm1.in' && cat '$WORK/llm1.out'")
printf '%s' "$S" | grep -q 'idle' \
    || fail "a plain sh snippet must drive the node (write llm1.in, read llm1.out): $S"
[ "$(wc -l < "$WORK/llm1.in" | tr -d ' ')" = 1 ] \
    || fail "the plain sh snippet must have appended one line to llm1.in"

# --- 7. Phase 4.5 world-agent v3: compute budget -------------------------
# 7a. A tiny budget stops a looping session with budget_exceeded.
reset_instance
printf 'Agent:\n{"tool": "status", "args": {}}\n' > "$WORK/resp1"
cp "$WORK/resp1" "$WORK/resp2"
cp "$WORK/resp1" "$WORK/resp3"
R=$(agent '{"command": "agent", "goal": "loop", "max_turns": 8, "budget": 200}')
printf '%s' "$R" | grep -q '"state": "budget_exceeded"' \
    || fail "tiny budget must stop the session with budget_exceeded: $R"
printf '%s' "$R" | grep -q '"budget": 200' \
    || fail "the budget must be reported: $R"
printf '%s' "$R" | grep -q '"spent": ' \
    || fail "the spent bytes must be reported: $R"
# 7b. A generous budget lets the session finish normally.
reset_instance
printf 'Agent:\n{"answer": "pong"}\n' > "$WORK/resp1"
R=$(agent '{"command": "agent", "goal": "ping", "budget": 65536}')
printf '%s' "$R" | grep -q '"state": "done"' \
    || fail "generous budget must not stop the session: $R"
# 7c. Out-of-range budget is rejected by the contract.
R=$(agent '{"command": "agent", "goal": "x", "budget": 999999999999}')
printf '%s' "$R" | grep -q '"invalid"' \
    || fail "budget above 64 MiB must be invalid: $R"
R=$(agent '{"command": "agent", "goal": "x", "budget": -5}')
printf '%s' "$R" | grep -q '"invalid"' \
    || fail "negative budget must be invalid: $R"

if [ "$FAIL" = 0 ]; then
    say "test_agent: OK"
    exit 0
fi
exit 1
