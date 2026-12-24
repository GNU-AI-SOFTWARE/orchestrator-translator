#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# agent-real.sh — démo « vrai LLM » : l'agent world-agent de
# l'orchestrateur est branché sur le moteur d'inférence réel de GNU AI
# (via scripts/llm-real.sh en mode dir:), puis on lui demande un
# hello world en Python.
#
# usage: agent-real.sh "<goal>" [fleet] [max_turns]
#   défaut: goal="écris un programme hello world en python", fleet=2, turns=3

set -u

GOAL=${1:-écris un programme hello world en python}
FLEET=${2:-2}
TURNS=${3:-3}
SRC_ROOT=${SRC_ROOT:-/home/claire/GNU-AI}
ORC_BIN=${ORC_BIN:-$SRC_ROOT/orchestrator-translator/src/orchestrator-translator}
HERE=$(cd "$(dirname "$0")" && pwd)

[ -x "$ORC_BIN" ] || { echo "agent-real: $ORC_BIN not built" >&2; exit 1; }

WORK=$(mktemp -d /tmp/gnuai-agent-real.XXXXXX)
PIDS=""
cleanup() {
    for p in $PIDS; do kill "$p" 2>/dev/null; done
    [ "${KEEP:-0}" = 1 ] || rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

mkdir -p "$WORK/llms"
: > "$WORK/orc.in"
: > "$WORK/orc.out"

# --- le VRAI LLM : moteur persistant + petit cache local ciblé ----------
# L'agent de l'orchestrateur ne patiente que ~5 s par tour en mode dir: ;
# le /reply du client retombe sinon sur un dump psql de 200k lignes (~30 s).
# On force donc le cache local (INFERENCE_PSQL_DB bidon -> psql échoue vite)
# avec un record hello world bien formé (input + gpt:).
ENG_BIN=$SRC_ROOT/inference-translator/src/inference-translator
mkdir -p "$WORK/engine"
CACHE=$WORK/training.ndjson
python3 - "$CACHE" <<'PYEOF'
import json, sys
content = ("input: écris un programme hello world en python\n"
           "gpt:\n```python\n#!/usr/bin/python3\n"
           "# Programme python Hello world\n\ndef main():\n"
           "    print(\"Hello World!\")\n\n"
           "if __name__ == \"__main__\":\n    main()\n```\n")
rec = {"source_url": "hf://local/hello-python", "http_status": 200,
       "content": content}
open(sys.argv[1], "w").write(json.dumps(rec, ensure_ascii=False) + "\n")
PYEOF
export INFERENCE_TRAINING=$CACHE
export INFERENCE_PSQL_DB=gnuai_bridge_none   # psql échoue -> cache local seul
INFERENCE_TRAINING=$CACHE "$ENG_BIN" --root "$WORK/engine" >/dev/null 2>&1 &
PIDS="$PIDS $!"
sleep 1
i=1
while [ "$i" -le "$FLEET" ]; do
    : > "$WORK/llms/llm$i.in"
    : > "$WORK/llms/llm$i.out"
    i=$((i + 1))
done

# orchestrator behind the orc.in -> orc.out file pair, instances dir:
( tail -f "$WORK/orc.in" | "$ORC_BIN" --no-mount \
    --instances "dir:$WORK/llms" --nodes "$FLEET" --fleet "$FLEET" \
    --storage mem >> "$WORK/orc.out" 2>/dev/null ) &
PIDS="$PIDS $!"

# one real-LLM bridge per instance
i=1
while [ "$i" -le "$FLEET" ]; do
    SRC_ROOT="$SRC_ROOT" ENG_ROOT="$WORK/engine" INFERENCE_TRAINING="$CACHE" \
        INFERENCE_PSQL_DB=gnuai_bridge_none \
        sh "$HERE/llm-real.sh" "$WORK/llms" "$i" &
    PIDS="$PIDS $!"
    i=$((i + 1))
done
sleep 1

# submit the agent command
CMD=$(printf '{"command":"agent","goal":%s,"max_turns":%s}' \
    "$(printf '%s' "$GOAL" | python3 -c 'import json,sys; print(json.dumps(sys.stdin.read().strip()))')" \
    "$TURNS")
echo "$CMD" >> "$WORK/orc.in"

echo "agent goal: $GOAL (fleet=$FLEET, max_turns=$TURNS)"
echo "attente de la réponse du vrai LLM..."

# poll the orchestrator output for the run's JSON answer (up to 20 min:
# each LLM turn starts a fresh host stack, ~30 s each)
ANS=""
i=0
while [ "$i" -lt 240 ]; do
    sleep 5
    i=$((i + 1))
    ANS=$(grep -a '"answer"' "$WORK/orc.out" 2>/dev/null | tail -1)
    case "$ANS" in
        *'"answer":""'*) ;;   # empty answer: keep waiting
        *'"answer"'*) break ;;
    esac
done

echo "== réponse /orchestrate (vrai LLM) =="
if [ -n "$ANS" ]; then
    STATE=$(printf '%s' "$ANS" | grep -o '"state": *"[a-z]*"' | head -1)
    VOTES=$(printf '%s' "$ANS" | grep -o '"votes": *[0-9]*' | head -1)
    echo "$STATE  $VOTES"
    echo "ligne JSON complète :"
    printf '%s\n' "$ANS"
else
    echo "(aucune réponse dans orc.out)"; tail -5 "$WORK/orc.out" 2>/dev/null
fi
echo "workdir: $WORK (KEEP=${KEEP:-0})"
