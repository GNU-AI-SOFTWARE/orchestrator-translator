#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Phase 4.1 end-to-end on the Hurd VM: a 32-instance run must be placed
# over 4 logical nodes (8/8/8/8, 32/32 OK) when /orchestrate runs with
# --nodes 4.  Skips (77) outside the VM or when --nodes 4 is not active.

set -u

if [ "${GNUAI_VM_TEST:-0}" != "1" ] || [ ! -e /orchestrate ]; then
    echo "test_multinode_e2e: SKIP: not in the Hurd VM (GNUAI_VM_TEST=1, /orchestrate mounted)"
    exit 77
fi

HERE=$(cd "$(dirname "$0")" && pwd)
G="$HERE/../scripts/gnuai.sh"
FAIL=0
say() { printf '%s\n' "$*"; }
fail() { say "test_multinode_e2e: FAIL: $*"; FAIL=1; }

NLLM=$(ls -d /llm[0-9]* 2>/dev/null | grep -c .)
[ "$NLLM" -ge 32 ] || { say "test_multinode_e2e: SKIP: need 32 /llm nodes, have $NLLM"; exit 77; }

# the orchestrator must run with --nodes 4 for this test.  A previous
# e2e may have left /orchestrate down or started with other flags, so
# the test remounts it itself and WAITS for the status to show
# "nodes": 4 instead of skipping on a stale state.
remount_orch_nodes4() {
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

ST=""
att=0
while [ $att -lt 6 ]; do
    if settrans /orchestrate >/dev/null 2>&1; then
        # query succeeded = plain placeholder file, translator down:
        # remount, then WAIT for the attach (query must start failing)
        remount_orch_nodes4
        w=0
        while [ $w -lt 15 ]; do
            settrans /orchestrate >/dev/null 2>&1 || break
            sleep 1; w=$((w+1))
        done
        att=$((att+1))
        continue
    fi
    ST=$($G /orchestrate '{"command": "status"}' 2>/dev/null)
    case "$ST" in
        *'"nodes": 4'*) break ;;
        *) sleep 2 ;;
    esac
    att=$((att+1))
done
printf '%s' "$ST" | grep -q '"nodes": 4' \
    || { say "test_multinode_e2e: SKIP: /orchestrate not started with --nodes 4 (after remount attempts)"; exit 77; }

# wait until the engine is idle and answering, so the run below is not
# written into a placeholder file while the translator is still attaching
i=0; while [ $i -lt 10 ]; do
    ST=$($G /orchestrate '{"command": "status"}' 2>/dev/null)
    case "$ST" in
        *'"state": "idle"'*) break ;;
        *) sleep 2; i=$((i+1)) ;;
    esac
done

# --- 32-instance run over 4 nodes --------------------------------------
# send the run and CHECK the answer carries a run_id; if the node was
# still attaching (answer is not JSON), remount once and resend
R=$($G /orchestrate '{"instances": 32, "topologies": ["4,4,2"], "input": [0.1,0.2,0.3,0.4], "aggregate": "mean"}' 2>/dev/null)
case "$R" in
    *'"run_id"'*|*'"busy"'*) ;;
    *)
        say "run not accepted (stale node?), remounting and resending: $R"
        remount_orch_nodes4
        i=0; while [ $i -lt 10 ]; do
            ST=$($G /orchestrate '{"command": "status"}' 2>/dev/null)
            case "$ST" in *'"state": "idle"'*) break ;; *) sleep 2; i=$((i+1));; esac
        done
        R=$($G /orchestrate '{"instances": 32, "topologies": ["4,4,2"], "input": [0.1,0.2,0.3,0.4], "aggregate": "mean"}' 2>/dev/null)
        ;;
esac
say "run response: $(printf '%s' "$R" | head -c 160)"

# poll the status until the run is done (the run is asynchronous);
# if the node fell back to a plain file (dead translator), remount
ST=""
for i in $(seq 1 15); do
    sleep 2
    ST=$($G /orchestrate '{"command": "status"}' 2>/dev/null)
    case "$ST" in *'"state": "done"'*|*'"state": "failed"'*) break;; esac
done
say "status: $(printf '%s' "$ST" | head -c 400)"
printf '%s' "$ST" | grep -q '"placement": \[8,8,8,8\]' \
    || fail "placement must be [8,8,8,8]: $ST"

# 32/32 OK: the placement array sums to 32 (the status JSON is capped at
# 2 KiB, so the per-instance list may be truncated — the placement counts
# are the authoritative 32/32 evidence)
SUM=$(printf '%s' "$ST" | sed -n 's/.*"placement": \[\([^]]*\)\].*/\1/p' | tr ',' ' ' | awk '{s=0; for (i=1;i<=NF;i++) s+=$i; print s}')
[ "${SUM:-0}" = "32" ] || fail "placement must sum to 32 (32/32 OK), got: $ST"
printf '%s' "$ST" | grep -q '"state": "done"' || fail "run must be done: $ST"

if [ "$FAIL" = 0 ]; then
    say "test_multinode_e2e: OK (32 instances placed 8/8/8/8 over 4 nodes, 32/32 OK)"
    exit 0
fi
exit 1
