#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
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

# the previous test may have remounted /orchestrate asynchronously:
# wait until a translator is REALLY attached (query fails = mounted);
# if it is still down, remount it ourselves instead of skipping
remount_orc() {
    settrans -fg /orchestrate 2>/dev/null
    sleep 1
    rm -f /orchestrate 2>/dev/null
    touch /orchestrate 2>/dev/null
    setsid nohup settrans -a /orchestrate \
        /root/src/orchestrator-translator/src/orchestrator-translator \
        --storage db:/db --instances node:/llm \
        --neuron /root/src/neuron-translator/src/sigmoid-neuron-translator \
        --no-mount --nodes 4 --fleet 32 --min-instances 4 --idle-timeout 60 \
        >/dev/null 2>&1 &
}
i=0; while [ $i -lt 10 ]; do
    settrans /orchestrate >/dev/null 2>&1 || break
    sleep 1; i=$((i+1))
done
if [ $i -ge 10 ]; then
    say "remounting /orchestrate (was down after previous test)"
    remount_orc
    i=0; while [ $i -lt 10 ]; do
        settrans /orchestrate >/dev/null 2>&1 || break
        sleep 1; i=$((i+1))
    done
fi
if [ $i -ge 10 ]; then
    say "SKIP: /orchestrate not mounted even after remount"
    exit 77
fi


wait_done() {  # poll /orchestrate status until the live run is done
    i=0
    while [ $i -lt 20 ]; do
        R=$("$G" /orchestrate '{"command": "status"}')
        printf '%s' "$R" | grep -q '"state": "done"' && return 0
        printf '%s' "$R" | grep -q '"state": "failed"' && return 0
        sleep 1; i=$((i+1))
    done
    return 1
}

db_count() {  # db_count <needle> — occurrences of needle in a /db select
    printf '%s\n' "{\"select\": \"$1\", \"limit\": 4096}" >> /db 2>/dev/null
    sleep 0.7
    grep -o "$2" /db 2>/dev/null | wc -l
}

# --- pin the fleet to the /llm nodes REALLY mounted ------------------------
# with nodes=4 the instance ids are node*per_node + i/nodes + 1; an id
# beyond the mounted count fails the run and nothing gets archived
# (this is what made the test flaky after a scale-down).
MNT=0
for i in $(seq 1 32); do
    settrans "/llm$i" >/dev/null 2>&1 || MNT=$i
done
[ "$MNT" -ge 2 ] || { say "test_autolearn_e2e: SKIP: need /llm nodes, have $MNT"; exit 77; }
$G /orchestrate '{"command": "autoscale", "enabled": false}' >/dev/null 2>&1
$G /orchestrate "{"command": "scale", "target": $MNT}" >/dev/null 2>&1

# --- enable autolearn with a low threshold -------------------------------
R=$("$G" /orchestrate '{"command": "autolearn", "enabled": true, "threshold": 0.0}')
printf '%s' "$R" | grep -q '"enabled": true' || fail "autolearn must enable: $R"

# --- one run -> archived as autolearn://run-N ------------------------------
# unique input per test invocation: /db persists across runs, and the
# SHA-256 dedup (input+output only) must not collide with a previous
# execution of this very test
# unique input per invocation: the engine formats inputs with %.6g, so
# the value must differ at 6 significant digits or the SHA-256 dedup
# collides with a previous execution of this test (archived stays flat)
U=$(od -An -N4 -tu4 /dev/urandom 2>/dev/null | tr -d ' ')
[ -n "$U" ] || U=$(( $(date +%s) * 1000 + $$ % 1000 ))
U=$((U % 1000000))
RUN_IN="[0.$U, 0.$U, 0.$U, 0.$U]"
CONV_IN="[0.$(( (U + 500000) % 1000000 )), 0.$(( (U + 500000) % 1000000 )), 0.$(( (U + 500000) % 1000000 )), 0.$(( (U + 500000) % 1000000 ))]"
BEFORE=$(db_count training_data 'autolearn://')
R=$("$G" /orchestrate "{\"instances\": 2, \"topologies\": [\"4,4,2\"], \"input\": $RUN_IN, \"aggregate\": \"mean\"}")
wait_done
sleep 1
AFTER=$(db_count training_data 'autolearn://')
[ "$AFTER" -gt "$BEFORE" ] || fail "a confident run must be archived as autolearn://run-N ($BEFORE -> $AFTER)"

# --- same task again -> dedup (SHA-256), no new row -------------------------
R=$("$G" /orchestrate "{\"instances\": 2, \"topologies\": [\"4,4,2\"], \"input\": $RUN_IN, \"aggregate\": \"mean\"}")
wait_done
sleep 1
AFTER2=$(db_count training_data 'autolearn://')
[ "$AFTER2" = "$AFTER" ] || fail "dedup SHA-256: re-running the same task must not add a row ($AFTER -> $AFTER2)"

# --- a conversation is archived as conversation://run-N --------------------
CB=$(db_count training_data 'conversation://')
R=$("$G" /orchestrate "{\"command\": \"conversation\", \"rounds\": 1, \"run\": {\"instances\": 2, \"topologies\": [\"4,4,2\"], \"input\": $CONV_IN, \"aggregate\": \"mean\"}}")
sleep 3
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
