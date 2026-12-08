#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# llm-say.sh — script the LLM through its translator node ONLY.
# Two plain POSIX calls on the mounted node: one write, one read.
# No daemon, no special API, no model file access.
#
# usage: llm-say.sh <node> <texte...>
#   on GNU/Hurd:  scripts/llm-say.sh /llm1 "quelle heure est-il ?"
#   in dir: tests: node = a directory prefix, commands go to <node>.in,
#                  the state text is read from <node>.out
#
# example (host test transport):
#   printf 'idle\n' > llm1.out
#   scripts/llm-say.sh llm1 "bonjour"        # appends to llm1.in, cats llm1.out

set -u

node=${1:?usage: llm-say.sh <node> <texte...>}
shift

# Host e2e emulation (tests/e2e-env.sh): map /llm<N> onto the dir:
# file pair $GNUAI_HOST_WORK/llms/llm<N>.in / .out.
if [ -n "${GNUAI_HOST_WORK:-}" ]; then
    case "$node" in
        /llm*) node=$GNUAI_HOST_WORK/llms/llm${node#/llm} ;;
    esac
    printf '%s\n' "$*" >> "$node.in"
    sleep 0.3
    cat "$node.out"
    exit 0
fi

if [ -d "$node" ]; then
    # dir: transport — the "node" is the file pair <node>/llm<N>.*
    printf '%s\n' "$*" >> "$node/llm1.in"
    cat "$node/llm1.out"
elif [ -e "$node/input" ]; then
    # mounted neuron translator, phase 4: text input goes to <node>/input
    printf '%s\n' "$*" > "$node/input"
    cat "$node"
else
    # mounted neuron translator: one command line written to the node
    printf '%s\n' "$*" > "$node"
    cat "$node"
fi
