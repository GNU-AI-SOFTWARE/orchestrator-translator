#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# gnuai.sh — script GNU AI DIRECTLY from the translator commands.
# One JSON command line written on the node, one response line read
# back.  That is the whole scripting interface of the project.
#
# usage (GNU/Hurd, translators mounted):
#   scripts/gnuai.sh /orchestrate '{"command": "status"}'
#   scripts/gnuai.sh /orchestrate '{"command": "agent", "goal": "..."}'
#   scripts/gnuai.sh /db '{"table": "training_data", "row": {...}}'
#   scripts/llm-say.sh /llm1 "question"        # the /llm<N> special case
#   cat /web/example.org/page                  # /web needs no command
#
# host verification mode (no mounted node, stdio binary):
#   echo '{"command": "status"}' | scripts/gnuai.sh --stdin \
#       src/orchestrator-translator --instances dir:inst --storage mem

set -u

if [ "${1:-}" = "--stdin" ]; then
    shift
    bin=${1:?usage: gnuai.sh --stdin <binary> [engine-args...] < command-line}
    shift
    printf '%s\n' "$(cat)" | "$bin" "$@"
else
    node=${1:?usage: gnuai.sh <node> '<commande JSON>'}
    shift
    # Host emulation (tests/e2e-env.sh): GNUAI_HOST_WORK is set, the
    # node is a file pair — commands append to <node>.in, the engine
    # answers on <node>.out (one line per command).
    if [ -n "${GNUAI_HOST_WORK:-}" ]; then
        node=$GNUAI_HOST_WORK/$(basename "$node")
        # byte offset before our command: the answer is everything the
        # engine appends to <node>.out afterwards (multi-line answers
        # like the Prometheus metrics are returned whole)
        off=$(wc -c < "$node.out" 2>/dev/null | tr -d ' ')
        [ -z "$off" ] && off=0
        printf '%s\n' "$*" >> "$node.in"
        want=$((off + 1))
        i=0
        R=""
        while [ $i -lt 240 ]; do
            have=$(wc -c < "$node.out" 2>/dev/null | tr -d ' ')
            [ -z "$have" ] && have=0
            if [ "$have" -ge "$want" ]; then
                R=$(tail -c +"$want" "$node.out" 2>/dev/null)
                [ -n "$R" ] && break
            fi
            sleep 0.25
            i=$((i+1))
        done
        printf '%s\n' "$R"
        return 0 2>/dev/null || exit 0
    fi
    # NB: the translator nodes take O_APPEND writes only — a plain
    # `>` / tee (O_TRUNC) answers EROFS on /orchestrate and /db.
    printf '%s\n' "$*" >> "$node"
    # The answer is written back asynchronously: poll a little instead
    # of reading once (an immediate cat can return an empty/stale slot
    # under load, which used to make the e2e tests flake).
    i=0
    R=""
    while [ $i -lt 20 ]; do
        R=$(cat "$node" 2>/dev/null)
        [ -n "$R" ] && break
        sleep 0.5
        i=$((i+1))
    done
    printf '%s\n' "$R"
fi
