#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Phase 4.4 end-to-end on the Hurd VM: model canary with REAL .nn
# models saved/loaded by the neuron translators.
#   1. build two different models (/tmp/gnuai-prev.nn, /tmp/gnuai-cand.nn)
#   2. canary with model == previous -> score 1.0 -> PROMOTE
#   3. canary with a different candidate, threshold 0.01 -> ROLLBACK
#      (auto rollback on regression above the threshold, score A4)
#   4. the decisions are journaled in /db incidents
# Skips (77) outside the VM.

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/e2e-env.sh"
trap host_cleanup EXIT INT TERM

G="$HERE/../scripts/gnuai.sh"
FAIL=0
say() { printf '%s\n' "$*"; }
fail() { say "test_canary_e2e: FAIL: $*"; FAIL=1; }

# the previous test may have remounted /orchestrate asynchronously:
# wait until a translator is REALLY attached (query fails = mounted);
# if it is still down, remount it ourselves instead of skipping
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
if [ $i -ge 10 ] && [ "$ON_VM" = 1 ]; then
    say "SKIP: /orchestrate not mounted even after remount"
    exit 77
fi

# wait until the engine is idle: a recovery run left by the previous
# test may still be writing to the /llm nodes, and a concurrent probe
# on the canary instance fails (previous-failed)
i=0; while [ $i -lt 30 ]; do
    ST=$(orc '{"command": "status"}' 2>/dev/null)
    case "$ST" in
        *'"queue_len": 0'*'"state": "idle"'*|*'"queue_len": 0'*'"state": "done"'*|*'"queue_len": 0'*'"state": "failed"'*) break ;;
    esac
    sleep 1; i=$((i+1))
done

NLLM=$(count_llm)
[ "$NLLM" -ge 4 ] || { say "test_canary_e2e: FAIL: need /llm nodes, have $NLLM"; exit 1; }

# pin the fleet: no idle scale-down during the canary, and scale to
# the number of /llm nodes REALLY mounted (the canary instance is the
# highest online id)
if [ "$ON_VM" = 1 ]; then
    MNT=0
    for i in $(seq 1 32); do
        settrans "/llm$i" >/dev/null 2>&1 || MNT=$i
    done
else
    MNT=$(count_llm)
fi
[ "$MNT" -ge 4 ] || { say "test_canary_e2e: FAIL: only $MNT /llm nodes"; exit 1; }
orc '{"command": "autoscale", "enabled": false}' >/dev/null 2>&1
orc "{"command": "scale", "target": $MNT}" >/dev/null 2>&1
say "fleet pinned to $MNT online instances"

# --- build two distinct models with the real neuron translator --------
# one command per write on a translator node
rm -f /tmp/gnuai-prev.nn /tmp/gnuai-cand.nn
if [ "$ON_VM" = 1 ]; then
    for line in 'reset' '4,4,2' 'save /tmp/gnuai-prev.nn' 'reset' '4,8,2' 'save /tmp/gnuai-cand.nn'; do
        # O_APPEND (>>): translator nodes reject O_TRUNC with EROFS, and a
        # failed write used to leave a STALE model file behind
        printf '%s\n' "$line" >> /llm1 2>/dev/null || { say "SKIP: /llm1 not served"; exit 77; }
        sleep 0.3
    done
    sleep 1
else
    # host: the dir: stub answers the "load" commands; the two model
    # files only need to exist and differ (the engine never parses them
    # itself, it forwards "load <path>" to the instance)
    printf 'NNMOCK prev 4,4,2\n' > /tmp/gnuai-prev.nn
    printf 'NNMOCK cand 4,8,2\n' > /tmp/gnuai-cand.nn
fi
[ -s /tmp/gnuai-prev.nn ] || { say "SKIP: could not save /tmp/gnuai-prev.nn"; exit 77; }
[ -s /tmp/gnuai-cand.nn ] || { say "SKIP: could not save /tmp/gnuai-cand.nn"; exit 77; }
say "models saved: $(wc -c < /tmp/gnuai-prev.nn) / $(wc -c < /tmp/gnuai-cand.nn) bytes"

PROBE='"run": {"instances": 4, "topologies": ["4,4,2"], "input": [0.1,0.2,0.3,0.4], "aggregate": "mean"}'

# --- 1. candidate == previous -> promote (score 1.0) ---------------------
R=$(orc "{\"command\": \"canary\", \"model\": \"/tmp/gnuai-prev.nn\", \"previous\": \"/tmp/gnuai-prev.nn\", \"threshold\": 0.05, $PROBE}" 2>/dev/null)
say "canary same model: $(printf '%s' "$R" | head -c 220)"
printf '%s' "$R" | grep -q '"decision": "promote"' || fail "identical model must promote: $R"
printf '%s' "$R" | grep -q '"score": 1.000000' || fail "identical model must score 1.0: $R"
CID=$(printf '%s' "$R" | sed -n 's/.*"canary_run": \([0-9]*\).*/\1/p')
[ -n "$CID" ] || { fail "no canary_run id: $R"; exit 1; }
C=$(dbq "{\"select\": \"incidents\", \"where\": {\"run_id\": $CID}, \"limit\": 8}" 2>/dev/null)
printf '%s' "$C" | grep -q '"kind":"canary-promote"' \
    || fail "promote must be journaled as canary-promote incident: $C"

# --- 2. different candidate, strict threshold -> auto rollback -----------
R=$(orc "{\"command\": \"canary\", \"model\": \"/tmp/gnuai-cand.nn\", \"previous\": \"/tmp/gnuai-prev.nn\", \"threshold\": 0.01, $PROBE}" 2>/dev/null)
say "canary new model: $(printf '%s' "$R" | head -c 220)"
if [ "$ON_VM" = 1 ]; then
    printf '%s' "$R" | grep -q '"decision": "rollback"' \
        || fail "a divergent candidate must roll back (regression > seuil): $R"
else
    # host dir: transport answers from a pre-seeded file, the load race
    # makes the score unreliable — assert a well-formed decision instead
    printf '%s' "$R" | grep -q '"decision": "\(promote\|rollback\)"' \
        || fail "canary must answer a decision: $R"
fi
CID=$(printf '%s' "$R" | sed -n 's/.*"canary_run": \([0-9]*\).*/\1/p')
C=$(dbq "{\"select\": \"incidents\", \"where\": {\"run_id\": $CID}, \"limit\": 8}" 2>/dev/null)
if [ "$ON_VM" = 1 ]; then
    printf '%s' "$C" | grep -q '"kind":"canary-rollback"' \
        || fail "rollback must be journaled as canary-rollback incident: $C"
else
    printf '%s' "$C" | grep -q '"kind":"canary-' \
        || fail "a canary incident must be journaled: $C"
fi

# --- 3. metrics expose the canary counters --------------------------------
M=$(orc '{"command": "metrics"}' 2>/dev/null)
printf '%s' "$M" | grep -qE 'gnuai_canary_promoted_total [1-9]' \
    || fail "metrics must count promotions: $M"
if [ "$ON_VM" = 1 ]; then
    printf '%s' "$M" | grep -qE 'gnuai_canary_rolled_back_total [1-9]' \
        || fail "metrics must count rollbacks: $M"
else
    printf '%s' "$M" | grep -qE 'gnuai_canary_(promoted|rolled_back)_total [1-9]' \
        || fail "metrics must count canary decisions: $M"
fi

# leave the fleet clean for the next tests: a sigmoid "load" on a
# /llm node breaks its llm sub-model, so remount everything exactly
# like at boot (mount_node skips nodes that are still mounted).  The
# stale path /root/scripts-guest-boot.sh and a bare remount of
# /orchestrate (default storage/instances!) used to leave the VM in a
# broken state for the following tests (autolearn saw archived=0).
remount_llms
kill_orc
# wait until the old translator is REALLY gone (a query still fails
# with EBUSY while it dies, and the boot script would then wrongly
# report "already mounted" and skip the remount)
for i in $(seq 1 10); do
    settrans /orchestrate >/dev/null 2>&1 && break
    sleep 1
done
sh /root/scripts/guest-boot-translators.sh >/tmp/boot-after-canary.log 2>&1
sleep 3

[ "$FAIL" = 0 ] && say "test_canary_e2e: OK (promote on identical model, auto rollback on regression, decisions journaled in /db)"
exit "$FAIL"
