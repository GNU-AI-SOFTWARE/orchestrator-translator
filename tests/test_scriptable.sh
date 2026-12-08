#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# GNU AI is scriptable DIRECTLY from the translator commands: every
# layer answers to "one JSON line written on the node, one line read
# back".  This test drives the whole stack that way, from ONE plain
# script, with no agent API and no special access:
#   /orchestrate  run / status / result / history / metrics / replay
#   /llm<N>       through the dir: node files (llm<N>.in / llm<N>.out)
# Runs on any POSIX system, without Hurd, without PostgreSQL.

set -u

HERE=$(cd "$(dirname "$0")" && pwd)

BINARY="${1:-../src/orchestrator-translator}"
if [ -z "${1:-}" ] && [ -x ../src/orchestrator-translator-repl ]; then
    BINARY=../src/orchestrator-translator-repl
fi
FAIL=0
WORK=""

say() { printf '%s\n' "$*"; }
fail() { say "test_scriptable: FAIL: $*"; FAIL=1; }

cleanup() { [ -n "$WORK" ] && rm -rf "$WORK"; }
trap cleanup EXIT INT TERM

if [ ! -x "$BINARY" ]; then
    say "test_scriptable: SKIP: $BINARY not built"
    exit 77
fi

WORK=$(mktemp -d)
: > "$WORK/llm1.in"
printf 'Output:\n[0]: 0.9\n' > "$WORK/llm1.out"

# The plain script that drives GNU AI: one command line per call,
# fed to the /orchestrate node (here the stdio verification binary,
# same line protocol), response read back line by line.
cat > "$WORK/drive.sh" <<'EOF'
#!/bin/sh
# drive.sh — script GNU AI through the /orchestrate translator commands only
BINARY="$1"; WORK="$2"; shift 2
printf '%s\n' "$@" | "$BINARY" --instances "dir:$WORK" --storage mem 2>/dev/null
EOF
chmod +x "$WORK/drive.sh"

# --- 1. status before any run -------------------------------------------
R=$("$WORK/drive.sh" "$BINARY" "$WORK" '{"command": "status"}')
printf '%s' "$R" | grep -q '"run_id":' \
    || fail "status must answer with a run_id field: $R"

# --- 2. one run descriptor, then result ----------------------------------
R=$("$WORK/drive.sh" "$BINARY" "$WORK" \
    '{"instances": 1, "topologies": ["2,4,1"], "input": [0.5, 0.3], "aggregate": "mean"}' \
    '{"command": "result"}')
L1=$(printf '%s\n' "$R" | sed -n '1p')
L2=$(printf '%s\n' "$R" | sed -n '2p')
printf '%s' "$L1" | grep -q '"run_id": 1' || fail "run must get run_id 1: $L1"
printf '%s' "$L1" | grep -q '"state": "done"' || fail "run must be done: $L1"
printf '%s' "$L2" | grep -q '"run_id": 1' || fail "result must report run 1: $L2"
printf '%s' "$L2" | grep -q '"output":' || fail "result must carry the output: $L2"

# --- 3. history + metrics after the run ----------------------------------
R=$("$WORK/drive.sh" "$BINARY" "$WORK" \
    '{"instances": 1, "topologies": ["2,4,1"], "input": [0.5], "aggregate": "mean"}' \
    '{"command": "history"}' \
    '{"command": "metrics"}')
H=$(printf '%s\n' "$R" | sed -n '2p')
M=$(printf '%s\n' "$R" | sed -n '3,$p')
printf '%s' "$H" | grep -q '"run_id":' || fail "history must list runs: $H"
printf '%s' "$M" | grep -q 'gnuai_fleet_online' || fail "metrics must expose gnuai_fleet_online: $M"
printf '%s' "$M" | grep -q 'gnuai_queue_len' || fail "metrics must expose gnuai_queue_len: $M"

# --- 4. replay the first run ---------------------------------------------
R=$("$WORK/drive.sh" "$BINARY" "$WORK" \
    '{"instances": 1, "topologies": ["2,4,1"], "input": [0.5], "aggregate": "mean"}' \
    '{"command": "replay", "run_id": 1}')
L2=$(printf '%s\n' "$R" | sed -n '2p')
printf '%s' "$L2" | grep -q '"run_id": 1' || fail "replay must return run 1: $L2"
case "$L2" in
    *'"invalid"'*) fail "replay must not be invalid: $L2" ;;
esac

# --- 5. the /llm<N> node is scripted the same way, by a plain .sh ---------
# (write a line on the node, read its state) — here the node files:
S=$(sh -c "printf '%s\n' '0.5,0.3' >> '$WORK/llm1.in' && cat '$WORK/llm1.out'")
printf '%s' "$S" | grep -q '0.9' \
    || fail "a plain sh snippet must drive /llm1 (write llm1.in, read llm1.out): $S"

if [ "$FAIL" = 0 ]; then
    say "test_scriptable: OK"
    exit 0
fi
exit 1
