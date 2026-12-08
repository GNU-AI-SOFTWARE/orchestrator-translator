#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# llm-stub.sh — a SCRIPTED LLM as ONE simple file, playing the neuron by
# calling the translator node files directly (the same two calls any
# script can make in dir: mode):
#   commands appended by the orchestrator land in <dir>/llm<N>.in
#   the state text served back is <dir>/llm<N>.out
#
# For each new line N seen in llm<N>.in, copy <replies>/resp<N> over
# llm<N>.out.  No daemon inside the orchestrator, no special API.
#
# usage: llm-stub.sh <dir> <instance> <replies-dir>   (run in background)
#   e.g. tests/llm-stub.sh "$WORK" 1 "$WORK" &
#   with replies: $WORK/resp1, $WORK/resp2, ... (each a full state text,
#   e.g. 'Agent:\n{"answer": "pong"}\n')

set -u

dir=${1:?usage: llm-stub.sh <dir> <instance> <replies-dir>}
inst=${2:-1}
replies=${3:-$dir}

in="$dir/llm$inst.in"
out="$dir/llm$inst.out"
# per-instance counter (n<inst>), falling back to the shared "n" for
# single-instance drivers
cnt="$dir/n$inst"
[ -f "$cnt" ] || cnt="$dir/n"
n=0

while :; do
    # re-read the counter each pass: the driver may reset it (and the
    # .in file) between two agent sessions
    [ -f "$cnt" ] && n=$(cat "$cnt" 2>/dev/null)
    if [ -f "$in" ]; then
        lines=$(wc -l < "$in" | tr -d ' ')
        if [ "$lines" -gt "$n" ]; then
            n=$lines
            echo "$n" > "$cnt"
            if [ -f "$replies/resp$n" ]; then
                cp "$replies/resp$n" "$out"
            fi
        fi
    fi
    sleep 0.1 2>/dev/null || sleep 1
done
