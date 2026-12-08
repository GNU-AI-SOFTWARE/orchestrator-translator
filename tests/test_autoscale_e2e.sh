#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Phase 4.3 end-to-end on the Hurd VM: autoscaling of the /llm fleet
# with REAL settrans mounts/unmounts.  /orchestrate is remounted with
# mount enabled, then:
#   1. scale 32 -> 4        (28 /llm translators detached)
#   2. scale 4 -> 32 in < 30 s (acceptance) and /llm32 is served again
#   3. a 16-instance run forces a scale up to 16
#   4. after the idle timeout, a read command scales back down to 4
# Skips (77) outside the VM.

set -u

if [ "${GNUAI_VM_TEST:-0}" != "1" ] || [ ! -e /orchestrate ]; then
    echo "test_autoscale_e2e: SKIP: not in the Hurd VM (GNUAI_VM_TEST=1, /orchestrate mounted)"
    exit 77
fi

HERE=$(cd "$(dirname "$0")" && pwd)
G="$HERE/../scripts/gnuai.sh"
FAIL=0
say() { printf '%s\n' "$*"; }
fail() { say "test_autoscale_e2e: FAIL: $*"; FAIL=1; }

NLLM=$(ls -d /llm[0-9]* 2>/dev/null | grep -c .)
[ "$NLLM" -ge 32 ] || { say "test_autoscale_e2e: SKIP: need 32 /llm nodes, have $NLLM"; exit 77; }

ORC=/root/src/orchestrator-translator/src/orchestrator-translator
NEURON=/root/src/neuron-translator/src/sigmoid-neuron-translator

# remount /orchestrate WITH mount enabled (the autoscaler owns the
# /llm mounts in this test)
remount_orc() {
    settrans -fg /orchestrate 2>/dev/null
    sleep 1
    rm -f /orchestrate
    touch /orchestrate
    setsid nohup settrans -a /orchestrate "$ORC" \
        --storage db:/db --instances node:/llm --neuron "$NEURON" \
        --nodes 4 --fleet 32 --min-instances 4 --max-instances 32 \
        --idle-timeout 3 >/tmp/orc-as.log 2>&1 &
    sleep 3
}

is_mounted() {  # $1 = /llmN : 0 when a translator serves the node
    settrans "$1" >/dev/null 2>&1 && return 1 || return 0
}

remount_orc

# --- 1. scale down 32 -> 4 ----------------------------------------------
R=$($G /orchestrate '{"command": "scale", "target": 4}' 2>/dev/null)
say "scale to 4: $R"
printf '%s' "$R" | grep -q '"online": 4' || fail "scale 32->4 must report online 4: $R"
is_mounted /llm32 && fail "/llm32 must be detached after scale down to 4"
is_mounted /llm4 || fail "/llm4 must stay mounted"

# --- 2. scale up 4 -> 32 in < 30 s (acceptance) --------------------------
S=$(date +%s)
R=$($G /orchestrate '{"command": "scale", "target": 32}' 2>/dev/null)
E=$(date +%s)
say "scale to 32: $R ($((E - S))s)"
printf '%s' "$R" | grep -q '"online": 32' || fail "scale 4->32 must report online 32: $R"
[ $((E - S)) -lt 30 ] || fail "scale 4->32 must take < 30 s, took $((E - S))s"
is_mounted /llm32 || fail "/llm32 must be mounted again after scale up"

# --- 3. a 16-instance run forces a scale up to 16 ------------------------
R=$($G /orchestrate '{"command": "scale", "target": 4}' 2>/dev/null)
printf '%s' "$R" | grep -q '"online": 4' || fail "reset to 4: $R"
R=$($G /orchestrate '{"instances": 16, "topologies": ["4,4,2"], "input": [0.1,0.2,0.3,0.4], "aggregate": "mean"}' 2>/dev/null)
RID=$(printf '%s' "$R" | sed -n 's/.*"run_id": \([0-9]*\).*/\1/p')
ST=""
for i in $(seq 1 30); do
    sleep 2
    ST=$($G /orchestrate '{"command": "status"}' 2>/dev/null)
    case "$ST" in *'"state"'*) ;; *) continue;; esac
    printf '%s' "$ST" | grep -q '"state": "done"' && break
done
printf '%s' "$ST" | grep -q '"state": "done"' || fail "the 16-instance run must be done: $ST"
printf '%s' "$ST" | grep -q '"online": 16' \
    || fail "the run must have scaled the fleet up to 16: $ST"

# --- 4. idle timeout -> back to the floor 4 -------------------------------
sleep 5
ST=$($G /orchestrate '{"command": "status"}' 2>/dev/null)
say "status after idle: $(printf '%s' "$ST" | head -c 160)"
printf '%s' "$ST" | grep -q '"online": 4' \
    || fail "after the idle timeout the fleet must be back to 4: $ST"
is_mounted /llm32 && fail "/llm32 must be detached again after the idle scale-down"
# detach is asynchronous and goes from the HIGHEST id down: wait
# until /llm5 (the last one above the floor of 4) is a REALLY plain
# file, so the next test sees a stable fleet
i=0; while [ $i -lt 15 ]; do
    settrans /llm5 >/dev/null 2>&1 && break
    sleep 1; i=$((i+1))
done

# restore the boot configuration: this test remounted /orchestrate
# WITH mount enabled (the autoscaler owns the /llm mounts here); a
# later recovery run on that process would remount /llm5..32 and the
# next test's fleet scan would see a stale 32 (canary probed a dead
# /llm32 -> previous-failed)
settrans -fg /orchestrate 2>/dev/null
for i in $(seq 1 10); do
    settrans /orchestrate >/dev/null 2>&1 && break
    sleep 1
done
sh /root/scripts/guest-boot-translators.sh >>/tmp/boot-after-autoscale.log 2>&1
sleep 3

[ "$FAIL" = 0 ] && say "test_autoscale_e2e: OK (32->4, 4->32 in $((E - S))s < 30s, run scales to 16, idle back to 4)"
exit "$FAIL"
