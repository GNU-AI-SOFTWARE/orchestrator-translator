#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Phase 4.2 end-to-end on the Hurd VM: FIFO queue persisted in /db,
# priorities, cancellation, crash recovery ("kill mid-run -> run
# repris/rejoué, aucun trou").
#
#  1. A run row is inserted directly into /db WITHOUT instance rows:
#     exactly the durable state of a translator killed mid-run.  After
#     a remount, the recovery must re-execute it under its own id.
#  2. A cancelled run (row + "cancelled" incident) must NOT be
#     re-executed.
#  3. A real kill mid-run: a run is submitted, the translator is
#     killed at once, remounted — the run must end up with its
#     instance rows in /db (finished before the kill OR re-executed
#     after: aucun trou).
# Skips (77) outside the VM.

set -u

if [ "${GNUAI_VM_TEST:-0}" != "1" ] || [ ! -e /orchestrate ]; then
    echo "test_queue_e2e: SKIP: not in the Hurd VM (GNUAI_VM_TEST=1, /orchestrate mounted)"
    exit 77
fi

HERE=$(cd "$(dirname "$0")" && pwd)
G="$HERE/../scripts/gnuai.sh"
FAIL=0
say() { printf '%s\n' "$*"; }
fail() { say "test_queue_e2e: FAIL: $*"; FAIL=1; }

NLLM=$(ls -d /llm[0-9]* 2>/dev/null | grep -c .)
[ "$NLLM" -ge 32 ] || { say "test_queue_e2e: SKIP: need 32 /llm nodes, have $NLLM"; exit 77; }

remount_orc() {
    settrans -fg /orchestrate 2>/dev/null
    sleep 1
    rm -f /orchestrate
    touch /orchestrate
    setsid nohup settrans -a /orchestrate \
        /root/src/orchestrator-translator/src/orchestrator-translator \
        --storage db:/db --instances node:/llm \
        --neuron /root/src/neuron-translator/src/sigmoid-neuron-translator \
        --no-mount --nodes 4 --fleet 32 --min-instances 4 --idle-timeout 60 \
        >/tmp/orc-queue.log 2>&1 &
    sleep 3
}

db_insert_run() {  # $1 = descriptor JSON text -> prints new run id
    $G /db "{\"table\": \"runs\", \"row\": {\"descriptor\": $1, \"aggregate_strategy\": \"mean\"}}" 2>/dev/null \
        | sed -n 's/.*"id": \([0-9]*\).*/\1/p'
}

# --- 1+2. Simulated crash state in /db, then remount --------------------
PEND=$(db_insert_run '{"instances": 2, "topologies": ["4,4,2"], "input": [0.5,0.6,0.7,0.8], "aggregate": "mean", "priority": 5}')
CANC=$(db_insert_run '{"instances": 1, "topologies": ["4,4,2"], "input": [0.9,0.9,0.9,0.9], "aggregate": "mean"}')
[ -n "$PEND" ] && [ -n "$CANC" ] || { fail "could not insert the simulated crash rows"; exit 1; }
$G /db "{\"table\": \"incidents\", \"row\": {\"run_id\": $CANC, \"instance_id\": null, \"kind\": \"cancelled\"}}" >/dev/null 2>&1
say "simulated crash rows: pending=$PEND cancelled=$CANC"

remount_orc

# the pending run must be re-executed (rejoué): it ends up with
# instance rows in /db (deterministic assertion on the durable state)
C=""
for i in $(seq 1 30); do
    sleep 2
    C=$($G /db "{\"select\": \"run_instances\", \"where\": {\"run_id\": $PEND}, \"limit\": 1}" 2>/dev/null)
    printf '%s' "$C" | grep -q '"count": [1-9]' && break
done
say "pending run $PEND instance rows: $(printf '%s' "$C" | head -c 100)"
printf '%s' "$C" | grep -q '"count": [1-9]' \
    || fail "the interrupted run $PEND must be re-executed after remount: $C"

# the cancelled run must NOT have been re-executed: no instance rows
sleep 2
C=$($G /db "{\"select\": \"run_instances\", \"where\": {\"run_id\": $CANC}, \"limit\": 1}" 2>/dev/null)
printf '%s' "$C" | grep -q '"count": 0' \
    || fail "the cancelled run $CANC must not be re-executed: $C"

# --- 3. Real kill mid-run: aucun trou ------------------------------------
R=$($G /orchestrate '{"instances": 32, "topologies": ["4,4,2"], "input": [0.1,0.2,0.3,0.4], "aggregate": "mean"}' 2>/dev/null)
AID=$(printf '%s' "$R" | sed -n 's/.*"run_id": \([0-9]*\).*/\1/p')
[ -n "$AID" ] || { fail "run A must have a run_id: $R"; exit 1; }
settrans -fg /orchestrate 2>/dev/null       # kill mid-run
sleep 1
remount_orc
# wait for the dust to settle (the run finishes or is re-executed)
for i in $(seq 1 30); do
    sleep 2
    C=$($G /db "{\"select\": \"run_instances\", \"where\": {\"run_id\": $AID}, \"limit\": 1}" 2>/dev/null)
    printf '%s' "$C" | grep -q '"count": [1-9]' && break
done
printf '%s' "$C" | grep -q '"count": [1-9]' \
    || fail "aucun trou: run $AID must have instance rows after the kill+remount: $C"
say "run $AID instance rows present after kill+remount: $C"

# a cancel of an unknown id is a readable error, not a crash
C=$($G /orchestrate '{"command": "cancel", "run_id": 999999}' 2>/dev/null)
printf '%s' "$C" | grep -q '"error"' || fail "cancel of unknown id must answer an error: $C"

[ "$FAIL" = 0 ] && say "test_queue_e2e: OK (interrupted run $PEND re-executed, cancelled run skipped, kill mid-run aucun trou)"
exit "$FAIL"
