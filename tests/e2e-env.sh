#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# e2e-env.sh — shared environment for the e2e tests, sourced (not run)
# by every tests/test_*_e2e.sh.  Two modes:
#
#   VM  (GNUAI_VM_TEST=1 and /orchestrate mounted):
#       ORC=/orchestrate  DB=/db  LLMT=/llm  — the real Hurd nodes.
#
#   host (anything else): the same nodes are EMULATED in a temp dir so
#       the e2e scenarios run on a plain Linux CI worker too — no more
#       SKIP.  An emulated node <N> is a file pair:
#         <N>.in   writers append one JSON command per line (the tests,
#                  scripts/gnuai.sh and gnuai-api all do ">> node")
#         <N>.out  the engine's responses, one line per command; readers
#                  take the last line (gnuai.sh host branch, api-core's
#                  ".out sibling" fallback)
#       A pump feeds a PERSISTENT engine process (stdio REPL) from
#       <N>.in so the queue/state survives across commands — exactly
#       like a mounted translator.
#
#   Storage on host is a disposable PostgreSQL cluster (same pattern
#   as data-base-translator/tests/test_pg.sh), reached by the
#   orchestrator through --storage dbexec:<db-translator>.
#
#   /llm<N> nodes are dir: instances (llm<N>.in / llm<N>.out files)
#   answered by a tiny stub loop, because the scheduler in dir: mode
#   speaks to plain files.
#
# Variables exported: ON_VM ORC DB LLMT ORC_BIN DB_BIN
# Helpers: count_llm, orc, dbq, wllm, rllm, remount_orc, host_cleanup

set -u

# NB: this file is SOURCED by tests of other repos too (httpfs…), so
# $0 is the caller, not this file — derive our own dir from GNUAI_ROOT
# (this file always lives in <GNUAI_ROOT>/orchestrator-translator/tests).
E2E_TOP=$(cd "$(dirname "$0")/.." && pwd)
GNUAI_ROOT=${GNUAI_ROOT:-$(cd "$E2E_TOP/.." && pwd)}
E2E_HERE=$GNUAI_ROOT/orchestrator-translator/tests
ORC_BIN=$GNUAI_ROOT/orchestrator-translator/src/orchestrator-translator
DB_BIN=$GNUAI_ROOT/data-base-translator/src/db-translator

if [ "${GNUAI_VM_TEST:-0}" = "1" ] && [ -e /orchestrate ]; then
    ON_VM=1
    ORC=/orchestrate
    DB=/db
    DBW=/db
    DBR=/db
    LLMT=/llm
    count_llm() { ls -d /llm[0-9]* 2>/dev/null | grep -c .; }
    orc() { "$E2E_HERE/../scripts/gnuai.sh" "$ORC" "$@"; }
    dbq() { "$E2E_HERE/../scripts/gnuai.sh" "$DB" "$@"; }
    wllm() { printf '%s\n' "$2" >> "${LLMT}$1" 2>/dev/null; }
    rllm() { cat "${LLMT}$1" 2>/dev/null; }
    kill_orc() { settrans -fg /orchestrate 2>/dev/null; }
    remount_llms() { :; }   # VM: nodes are already up
    dwrite() { printf '%s\n' "$1" >> "$DB" 2>/dev/null; }
    dread() { cat "$DB" 2>/dev/null; }
    # Remount the orchestrator node (VM); host mode uses the pump
    # restart below.
    remount_orc() {
        settrans -fg /orchestrate 2>/dev/null
        sleep 1
        rm -f /orchestrate
        touch /orchestrate
        setsid nohup sh -c "settrans -a /orchestrate \
            /root/src/orchestrator-translator/src/orchestrator-translator \
            --storage db:/db --instances node:/llm \
            --neuron /root/src/neuron-translator/src/sigmoid-neuron-translator \
            --no-mount --nodes 4 --fleet 32 --min-instances 4 \
            --idle-timeout 60" >/dev/null 2>&1 &
        sleep 2
    }
    host_cleanup() { :; }
else
    # ---------------- host emulation ----------------
    ON_VM=0
    GNUAI_HOST_WORK=$(mktemp -d /tmp/gnuai-e2e.XXXXXX)
    export GNUAI_HOST_WORK
    ORC=$GNUAI_HOST_WORK/orchestrate
    DB=$GNUAI_HOST_WORK/db
    DBW=$DB.in
    DBR=$DB.out
    LLMT=$GNUAI_HOST_WORK/llms/llm
    mkdir -p "$GNUAI_HOST_WORK/llms"
    : > "$ORC.in"; : > "$ORC.out"
    : > "$DB.in";  : > "$DB.out"

    # --- disposable PostgreSQL cluster (pattern of test_pg.sh) -----
    PGBIN=""
    for d in /usr/lib/postgresql/*/bin /usr/local/pgsql/bin; do
        [ -x "$d/initdb" ] && { PGBIN=$d; break; }
    done
    aspg() { # run a pg tool: as postgres when root, else directly
        if [ "$(id -u)" = "0" ] && id postgres >/dev/null 2>&1; then
            if command -v runuser >/dev/null 2>&1; then
                runuser -u postgres -- "$@"
            else
                su postgres -s /bin/sh -c "$*"
            fi
        else
            "$@"
        fi
    }
    # pick a port that is actually free (a stale cluster from a killed
    # run may still hold the pid-derived one)
    PGPORT=$(python3 -c 'import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()' 2>/dev/null) || PGPORT=$((55400 + ($$ % 500)))
    [ -n "$PGPORT" ] || PGPORT=$((55400 + ($$ % 500)))
    PGSOCK=$GNUAI_HOST_WORK/pgsock
    mkdir -p "$PGSOCK"
    CI="dbname=gnuai host=127.0.0.1 port=$PGPORT"
    if [ -n "$PGBIN" ]; then
        aspg "$PGBIN/initdb" -D "$GNUAI_HOST_WORK/cluster" \
            -A trust --no-locale >/dev/null 2>&1
        chmod 777 "$PGSOCK" 2>/dev/null
        aspg "$PGBIN/pg_ctl" -D "$GNUAI_HOST_WORK/cluster" -l "$GNUAI_HOST_WORK/pg.log" \
            -o "-c listen_addresses=127.0.0.1 -p $PGPORT -k $PGSOCK" start >/dev/null 2>&1
        sleep 1
        aspg "$PGBIN/createdb" -h 127.0.0.1 -p "$PGPORT" gnuai >/dev/null 2>&1
        # wait until the cluster really accepts connections: the
        # orchestrator's dbexec child connects at engine init and dies
        # if PG is not ready yet
        w=0; while [ $w -lt 20 ]; do
            "$PGBIN/pg_isready" -h 127.0.0.1 -p "$PGPORT" >/dev/null 2>&1 && break
            sleep 0.5; w=$((w+1))
        done
        STORAGE_SPEC="dbexec:$DB_BIN"
    else
        # no PG tools: in-memory storage (crash-recovery sub-checks
        # that need /db persistence are skipped in that case)
        STORAGE_SPEC="mem"
    fi

    # --- pumps: persistent stdio engines behind the node pairs -----
    # start_orc_pump: one persistent engine behind $ORC.in -> $ORC.out
    start_orc_pump() {
        ( tail -f "$ORC.in" | "$ORC_BIN" --no-mount \
            --instances "dir:$GNUAI_HOST_WORK/llms" \
            --nodes 4 --fleet 32 --min-instances 4 --idle-timeout 60 \
            --storage "$STORAGE_SPEC" --conninfo "$CI" >> "$ORC.out" 2>/dev/null ) >/dev/null 2>&1 &
        ORC_PUMP=$!
    }
    ( tail -f "$DB.in"  | "$DB_BIN" --conninfo "$CI" > "$DB.out" 2>/dev/null ) >/dev/null 2>&1 &
    DB_PUMP=$!
    : > "$ORC.out"
    start_orc_pump

    # --- 32 scripted llm instances (dir: transport) -----------------
    # Canned neuron state text: an Output section (sigmoid forward) and
    # an LLM generation line (llm sub-model), so the e2e parsers find
    # what they expect.  A "load ...cand..." command gets different
    # values so the canary test sees a divergent candidate.
    printf 'Output:\n[0]: 0.5\n[1]: 0.5\nLLM generation (last):\n  abc\n' \
        > "$GNUAI_HOST_WORK/answer.txt"
    printf 'Output:\n[0]: 0.9\n[1]: 0.9\nLLM generation (last):\n  xyz\n' \
        > "$GNUAI_HOST_WORK/answer-cand.txt"
    i=1
    while [ $i -le 32 ]; do
        (
          in=$GNUAI_HOST_WORK/llms/llm$i.in
          out=$GNUAI_HOST_WORK/llms/llm$i.out
          : > "$in"
          # pre-seed the answer: the scheduler reads .out right after
          # writing .in, the stub loop only refines it afterwards
          cp "$GNUAI_HOST_WORK/answer.txt" "$out"
          n=0
          while :; do
            lines=$(wc -l < "$in" 2>/dev/null | tr -d ' ')
            [ -z "$lines" ] && lines=0
            if [ "$lines" -gt "$n" ]; then
                n=$lines
                if grep '^load' "$in" 2>/dev/null | tail -1 | grep -q 'cand'; then
                    cp "$GNUAI_HOST_WORK/answer-cand.txt" "$out"
                else
                    cp "$GNUAI_HOST_WORK/answer.txt" "$out"
                fi
            fi
            sleep 0.02 2>/dev/null || sleep 1
          done
        ) >/dev/null 2>&1 &
        i=$((i+1))
    done
    sleep 1

    count_llm() { ls "$GNUAI_HOST_WORK"/llms/llm[0-9]*.in 2>/dev/null | grep -c .; }
    orc() { GNUAI_HOST_WORK=$GNUAI_HOST_WORK "$E2E_HERE/../scripts/gnuai.sh" "$ORC" "$@"; }
    dbq() { GNUAI_HOST_WORK=$GNUAI_HOST_WORK "$E2E_HERE/../scripts/gnuai.sh" "$DB" "$@"; }
    wllm() { printf '%s\n' "$2" >> "$GNUAI_HOST_WORK/llms/llm$1.in" 2>/dev/null; }
    rllm() { cat "$GNUAI_HOST_WORK/llms/llm$1.out" 2>/dev/null; }
    kill_orc() {
        kill $ORC_PUMP 2>/dev/null
        pkill -f "orchestrator-translator --no-mount" 2>/dev/null
    }
    dwrite() { printf '%s\n' "$1" >> "$DB.in" 2>/dev/null; }
    dread() { tail -1 "$DB.out" 2>/dev/null; }   # one JSON line per command
    remount_llms() { :; }   # host: the stub loops never die
    # "Remount" on host = restart the engine pump (same recovery
    # contract as the VM: runs persist in /db across the restart).
    remount_orc() {
        kill $ORC_PUMP 2>/dev/null
        pkill -f "orchestrator-translator --no-mount" 2>/dev/null
        sleep 1
        start_orc_pump
        # wait until the engine really answers (PG connect + init)
        w=0; while [ $w -lt 40 ]; do
            printf '%s\n' '{"command": "status"}' >> "$ORC.in"
            sleep 0.5
            [ -s "$ORC.out" ] && break
            w=$((w+1))
        done
    }
    host_cleanup() {
        kill $ORC_PUMP $DB_PUMP 2>/dev/null
        pkill -f "orchestrator-translator --no-mount" 2>/dev/null
        pkill -f "db-translator --conninfo" 2>/dev/null
        pkill -f "gnuai-e2e" 2>/dev/null
        if [ -n "$PGBIN" ] && [ -d "$GNUAI_HOST_WORK/cluster" ]; then
            aspg "$PGBIN/pg_ctl" -D "$GNUAI_HOST_WORK/cluster" stop -m immediate >/dev/null 2>&1
        fi
        rm -rf "$GNUAI_HOST_WORK"
    }
fi
