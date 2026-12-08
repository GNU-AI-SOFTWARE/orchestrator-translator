#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Security/robustness test of the /orchestrate command parser: hostile
# command lines must produce exactly ONE readable response line and a
# clean exit — never a crash, never a multi-line or empty answer.
# Runs on any POSIX host (dir: transport, mem storage).

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
BINARY="${1:-$HERE/../src/orchestrator-translator}"
if [ -z "${1:-}" ] && [ -x "$HERE/../src/orchestrator-translator-repl" ]; then
    BINARY="$HERE/../src/orchestrator-translator-repl"
fi
FAIL=0
WORK=""

say() { printf '%s\n' "$*"; }
fail() { say "test_security: FAIL: $*"; FAIL=1; }
cleanup() { [ -n "$WORK" ] && rm -rf "$WORK"; }
trap cleanup EXIT INT TERM

if [ ! -x "$BINARY" ]; then
    say "test_security: SKIP: $BINARY not built"
    exit 77
fi

WORK=$(mktemp -d)
: > "$WORK/llm1.in"
printf 'Output:\n[0]: 0.9\n' > "$WORK/llm1.out"

# feed <label> <line...> — the line may contain any bytes except NUL
# handled separately; expects: exit 0, exactly one response line
feed() {
    label=$1; line=$2
    out=$(printf '%s\n' "$line" | "$BINARY" --instances "dir:$WORK" \
          --storage mem 2>/dev/null)
    rc=$?
    if [ "$rc" -ge 128 ]; then
        fail "$label: crashed (rc=$rc)"
        return
    fi
    n=$(printf '%s\n' "$out" | grep -c .)
    if [ "$n" -ne 1 ]; then
        fail "$label: expected 1 response line, got $n: $out"
        return
    fi
    case "$out" in
        '{'*) : ;;
        *) fail "$label: response is not one JSON line: $out" ;;
    esac
}

# --- injection attempts in every string field --------------------------
feed "agent goal with quotes+shell" \
  '{"command": "agent", "goal": "x\"; touch /tmp/gnuai-pwned; \"y"}'
feed "agent goal with backslash" \
  '{"command": "agent", "goal": "a\\\\b\"}'
feed "agent tool name too long" \
  '{"command": "agent", "goal": "x", "tools": ["db_insertAAAAAAAAAAAAAAAAAAAAAAAA"]}'
feed "agent tools overflow" \
  '{"command": "agent", "goal": "x", "tools": ["status","status","status","status","status","status","status","status","status","status","status","status","status","status","status","status","status"]}'
feed "agent max_turns 0" '{"command": "agent", "goal": "x", "max_turns": 0}'
feed "agent max_turns negative" '{"command": "agent", "goal": "x", "max_turns": -5}'
feed "agent max_turns 1e30" '{"command": "agent", "goal": "x", "max_turns": 1e30}'
feed "agent instance 0" '{"command": "agent", "goal": "x", "instance": 0}'
feed "agent instance 999" '{"command": "agent", "goal": "x", "instance": 999}'
feed "replay run_id injection" '{"command": "replay", "run_id": 1} OR 1=1 --}'
feed "fetch url with quote" '{"command": "fetch", "url": "http://x/\"}"}'
feed "shard model injection" \
  '{"command": "shard", "model": "/tmp/x; touch /tmp/gnuai-pwned", "shards": 2}'

# --- malformed / hostile JSON ------------------------------------------
feed "unterminated string" '{"command": "status'
feed "deep nesting" "$(python3 -c 'print("{\"command\": " + "["*5000 + "]"*5000 + "}")')"
feed "huge number" '{"command": "replay", "run_id": 1e999}'
# duplicate keys: last wins (metrics answers a Prometheus multi-line
# body — legitimate), so only the no-crash / non-empty contract applies
out=$(printf '%s\n' '{"command": "status", "command": "metrics"}' \
      | "$BINARY" --instances "dir:$WORK" --storage mem 2>/dev/null)
rc=$?
[ "$rc" -ge 128 ] && fail "duplicate keys: crashed (rc=$rc)"
[ -z "$out" ] && fail "duplicate keys: empty response"
feed "null bytes as spaces" '{"command": "status"'
feed "binary garbage" "$(printf '\x01\x02\x03\xff\xfe{}')"
feed "just a string" '"hello"'
feed "empty object" '{}'

# --- oversize line (> 64 KiB) -------------------------------------------
big=$(python3 -c 'print("{\"command\": \"status\", \"pad\": \"" + "A"*70000 + "\"}")')
out=$(printf '%s\n' "$big" | "$BINARY" --instances "dir:$WORK" --storage mem 2>/dev/null)
rc=$?
[ "$rc" -ge 128 ] && fail "oversize line: crashed (rc=$rc)"
printf '%s' "$out" | grep -q '"invalid"' \
    || fail "oversize line must answer invalid: $out"

# --- NUL byte inside the line -------------------------------------------
out=$(printf '{"command": "sta\000tus"}\n' | "$BINARY" --instances "dir:$WORK" \
      --storage mem 2>/dev/null)
rc=$?
[ "$rc" -ge 128 ] && fail "NUL byte: crashed (rc=$rc)"

# --- injection marker must NOT exist ------------------------------------
[ -e /tmp/gnuai-pwned ] && fail "INJECTION SUCCEEDED: /tmp/gnuai-pwned exists"

if [ "$FAIL" = 0 ]; then
    say "test_security: OK"
    exit 0
fi
exit 1
