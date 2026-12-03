#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Ivanenka <claire@gnu-ai.org>
#
# Phase 7.1 acceptance (E2E, Hurd VM): continuous collection — with
# autolearn enabled, a confident run is archived in /db training_data
# as autolearn://run-N, re-running the same task dedups (SHA-256), and
# a conversation is archived as conversation://run-N.
# Skips (77) outside the VM (needs GNUAI_VM_TEST=1, /orchestrate, /db).

set -u

if [ "${GNUAI_VM_TEST:-0}" != "1" ] || [ ! -e /orchestrate ] || [ ! -e /db ]; then
    echo "test_autolearn_e2e: SKIP: not in the Hurd VM (GNUAI_VM_TEST=1, /orchestrate + /db mounted)"
    exit 77
fi

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
G="$HERE/../scripts/gnuai.sh"
FAIL=0
say() { printf '%s\n' "$*"; }
fail() { say "test_autolearn_e2e: FAIL: $*"; FAIL=1; }

db_count() {  # db_count <needle> — occurrences of needle in a /db select
    printf '%s\n' "{\"select\": \"$1\", \"limit\": 4096}" >> /db 2>/dev/null
    sleep 0.7
    grep -o "$2" /db 2>/dev/null | wc -l
}

# --- enable autolearn with a low threshold -------------------------------
R=$("$G" /orchestrate '{"command": "autolearn", "enabled": true, "threshold": 0.0}')
printf '%s' "$R" | grep -q '"enabled": true' || fail "autolearn must enable: $R"

# --- one run -> archived as autolearn://run-N ------------------------------
BEFORE=$(db_count training_data 'autolearn://')
R=$("$G" /orchestrate '{"instances": 2, "topologies": ["4,4,2"], "input": [0.5,0.6,0.7,0.8], "aggregate": "mean"}')
sleep 2
AFTER=$(db_count training_data 'autolearn://')
[ "$AFTER" -gt "$BEFORE" ] || fail "a confident run must be archived as autolearn://run-N ($BEFORE -> $AFTER)"

# --- same task again -> dedup (SHA-256), no new row -------------------------
R=$("$G" /orchestrate '{"instances": 2, "topologies": ["4,4,2"], "input": [0.5,0.6,0.7,0.8], "aggregate": "mean"}')
sleep 2
AFTER2=$(db_count training_data 'autolearn://')
[ "$AFTER2" = "$AFTER" ] || fail "dedup SHA-256: re-running the same task must not add a row ($AFTER -> $AFTER2)"

# --- a conversation is archived as conversation://run-N --------------------
CB=$(db_count training_data 'conversation://')
R=$("$G" /orchestrate '{"command": "conversation", "rounds": 1, "run": {"instances": 2, "topologies": ["4,4,2"], "input": [0.5,0.6,0.7,0.8], "aggregate": "mean"}}')
sleep 2
CA=$(db_count training_data 'conversation://')
[ "$CA" -gt "$CB" ] || fail "conversation must be archived as conversation://run-N ($CB -> $CA)"

# --- autolearn reports the archived count ----------------------------------
R=$("$G" /orchestrate '{"command": "watch"}')
printf '%s' "$R" | grep -q '"autolearn"' || fail "watch must report the autolearn section: $R"
printf '%s' "$R" | grep -q '"archived": [1-9]' || fail "watch must report archived >= 1: $R"

if [ "$FAIL" = 0 ]; then
    say "test_autolearn_e2e: OK (autolearn:// archived + dedup SHA-256, conversation:// archived)"
    exit 0
fi
exit 1
