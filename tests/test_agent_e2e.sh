#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# World-agent end-to-end test in the Hurd VM (node: transport, real
# /llm<N> translators).  Skips (77) outside the VM: requires
# GNUAI_VM_TEST=1 and a mounted /orchestrate.  When GNUAI_API_PORT is
# set, also exercises POST /agent of gnuai-api on loopback only.

set -u

if [ "${GNUAI_VM_TEST:-0}" != "1" ] || [ ! -e /orchestrate ]; then
    echo "test_agent_e2e: SKIP: not in the Hurd VM (GNUAI_VM_TEST=1, /orchestrate mounted)"
    exit 77
fi

FAIL=0
say() { printf '%s\n' "$*"; }
fail() { say "test_agent_e2e: FAIL: $*"; FAIL=1; }

# --- 1. Agent command over the /orchestrate node, via scripts/gnuai.sh -
R=$("$(dirname "$0")/../scripts/gnuai.sh" /orchestrate \
        '{"command": "agent", "goal": "réponds pong", "max_turns": 4}')
printf '%s' "$R" | grep -q '"run_id":' \
    || fail "no run_id in the agent response: $R"
case "$R" in
    *'"invalid"'*) fail "the agent command was rejected: $R" ;;
esac
printf '%s' "$R" | grep -q '"state":' \
    || fail "no state in the agent response: $R"

# --- 2. The agent run shows up in the history ---------------------------
H=$("$(dirname "$0")/../scripts/gnuai.sh" /orchestrate '{"command": "history"}')
printf '%s' "$H" | grep -q '"run_id":' \
    || fail "history must list the agent run: $H"

# --- 2b. The LLM is scriptable by one plain .sh calling the translator --
if [ -e /llm1 ]; then
    S=$("$(dirname "$0")/../scripts/llm-say.sh" /llm1 "ping")
    [ -n "$S" ] || fail "llm-say.sh /llm1 ping returned an empty state: $S"
fi

# --- 2c. Phase 4.5 world-agent v3: compute budget reported, cap enforced -
R=$("$(dirname "$0")/../scripts/gnuai.sh" /orchestrate \
        '{"command": "agent", "goal": "budget check", "max_turns": 4, "budget": 1048576}')
printf '%s' "$R" | grep -q '"budget": 1048576' \
    || fail "the compute budget must be reported: $R"
printf '%s' "$R" | grep -q '"spent": ' \
    || fail "the spent bytes must be reported: $R"
case "$R" in
    *'"invalid"'*) fail "a 1 MiB budget must be accepted: $R" ;;
esac
R=$("$(dirname "$0")/../scripts/gnuai.sh" /orchestrate \
        '{"command": "agent", "goal": "x", "budget": 999999999999}')
printf '%s' "$R" | grep -q '"invalid"' \
    || fail "budget above 64 MiB must be invalid on the node: $R"
M=$("$(dirname "$0")/../scripts/gnuai.sh" /orchestrate '{"command": "metrics"}')
printf '%s' "$M" | grep -q 'gnuai_agent_budget_exceeded_total' \
    || fail "metrics must expose gnuai_agent_budget_exceeded_total: $M"

# --- 3. Same command over gnuai-api (loopback only) ---------------------
if [ -n "${GNUAI_API_PORT:-}" ]; then
    command -v curl >/dev/null 2>&1 || {
        say "test_agent_e2e: SKIP: no curl for the /agent endpoint"
    }
    if command -v curl >/dev/null 2>&1; then
        A=$(curl -sf -X POST -H 'Content-Type: application/json' \
            -d '{"command": "agent", "goal": "ping", "max_turns": 4}' \
            "http://127.0.0.1:${GNUAI_API_PORT}/agent") \
            || fail "POST /agent failed on 127.0.0.1:${GNUAI_API_PORT}"
        printf '%s' "$A" | grep -q '"run_id":' \
            || fail "no run_id in the POST /agent response: $A"
    fi
fi

if [ "$FAIL" = 0 ]; then
    say "test_agent_e2e: OK"
    exit 0
fi
exit 1
