#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# agent-demo.sh — three ways to script GNU AI's world agent:
#   1. on GNU/Hurd, through the mounted /orchestrate node;
#   2. over HTTP/JSON, through gnuai-api's POST /agent (loopback);
#   3. on any POSIX host, through the verification binary on stdio
#      with dir: instances (the LLM replaced by llm<N> files).
# Usage: agent-demo.sh "<goal>"

set -u

GOAL="${1:-réponds pong}"
CMD=$(printf '{"command": "agent", "goal": %s, "max_turns": 8}' \
    "$(printf '%s' "$GOAL" | sed 's/"/\\"/g; s/^/"/; s/$/"/')")

if [ -e /orchestrate ]; then
    echo "== 1. /orchestrate node (GNU/Hurd)"
    echo "$CMD" | tee /orchestrate >/dev/null
    cat /orchestrate
elif [ -n "${GNUAI_API_PORT:-}" ] && command -v curl >/dev/null 2>&1; then
    echo "== 2. gnuai-api POST /agent (loopback)"
    curl -sf -X POST -H 'Content-Type: application/json' -d "$CMD" \
        "http://127.0.0.1:${GNUAI_API_PORT}/agent"
    echo
else
    echo "== 3. verification binary (stdio, dir: instances)"
    BINARY="${ORCH_BINARY:-$(dirname "$0")/../src/orchestrator-translator}"
    [ -x "${BINARY%-repl}-repl" ] && [ -z "${ORCH_BINARY:-}" ] && BINARY="${BINARY%-repl}-repl"
    if [ ! -x "$BINARY" ]; then
        echo "agent-demo: SKIP: $BINARY not built" >&2
        exit 77
    fi
    WORK=$(mktemp -d)
    trap 'rm -rf "$WORK"' EXIT
    : > "$WORK/llm1.in"
    printf 'Agent:\n{"answer": "pong (simulated LLM via dir: transport)"}\n' \
        > "$WORK/llm1.out"
    echo "$CMD" | "$BINARY" --instances "dir:$WORK" --storage mem
fi
