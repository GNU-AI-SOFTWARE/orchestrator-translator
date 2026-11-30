#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Ivanenka <claire@gnu-ai.org>
#
# Acceptance test of the world-agent command ({"command": "agent"}).
# The LLM is SCRIPTED THROUGH THE TRANSLATOR INTERFACE ONLY: a
# background process watches llm1.in (the prompt lines the orchestrator
# writes to the /llm node) and rewrites llm1.out (the state text the
# orchestrator reads back) from resp<N> files — exactly what any script
# can do in dir: mode to replace the neuron.  No special API, no model
# file access.
#
# Runs on any POSIX system, without Hurd, without PostgreSQL.
# Skips (77) while {"command": "agent"} is not implemented.

set -u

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

# The scripted LLM: when the orchestrator appends prompt line number N
# to llm1.in, copy resp<N> over llm1.out (the node state text).  The
# turn counter lives in $WORK/n so each scenario can reset it.
scripted_llm() {
    while :; do
        n=0
        [ -f "$WORK/n" ] && n=$(cat "$WORK/n" 2>/dev/null)
        if [ -f "$WORK/llm1.in" ]; then
            lines=$(wc -l < "$WORK/llm1.in" | tr -d ' ')
            if [ "$lines" -gt "$n" ]; then
                n=$lines
                echo "$n" > "$WORK/n"
                if [ -f "$WORK/resp$n" ]; then
                    cp "$WORK/resp$n" "$WORK/llm1.out"
                fi
            fi
        fi
        sleep 0.1 2>/dev/null || sleep 1
    done
}
scripted_llm &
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

if [ "$FAIL" = 0 ]; then
    say "test_agent: OK"
    exit 0
fi
exit 1
