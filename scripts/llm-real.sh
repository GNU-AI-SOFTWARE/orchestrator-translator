#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# llm-real.sh — branche le VRAI LLM de GNU AI comme instance /llm<N> en
# mode dir:.  Même contrat que tests/llm-stub.sh (une boucle, deux
# fichiers), mais chaque nouvelle commande dans <dir>/llm<N>.in est
# transmise au moteur d'inférence réel (par défaut la stack hôte
# launch_inference_host.sh --batch, cf. gnuai-hello-python.sh) et la
# réponse est re-publiée dans <dir>/llm<N>.out sous forme de section
# Agent: que lit l'agent de l'orchestrateur :
#
#   Output:
#   [0]: 0.5
#   Agent:
#   {"answer": "..."}
#
# usage: llm-real.sh <dir> <instance>
#   env: SRC_ROOT        (défaut /home/claire/GNU-AI)
#        ENG_ROOT        racine d'un moteur inference-translator persistant
#                        (défaut: $dir/engine) — le vrai LLM tourne en
#                        --root, le client batch ne fait que le piloter
#        INFERENCE_TRAINING cache d'entraînement (défaut ~/.inference-training.ndjson)
#        LLM_REAL_BACKEND commande personnalisée ; "$goal" est passé en
#                        dernier argument (remplace le client batch)
#
# example: llm-real.sh "$WORK/llms" 1 &

set -u

dir=${1:?usage: llm-real.sh <dir> <instance>}
inst=${2:-1}
SRC_ROOT=${SRC_ROOT:-/home/claire/GNU-AI}
ENG_ROOT=${ENG_ROOT:-$dir/engine}
INF_BIN=$SRC_ROOT/inference-translator/src/inference
[ -n "${INFERENCE_TRAINING:-}" ] || INFERENCE_TRAINING=$HOME/.inference-training.ndjson

in="$dir/llm$inst.in"
out="$dir/llm$inst.out"
cnt="$dir/n$inst"
[ -f "$cnt" ] || cnt="$dir/n"
n=0

# goal extraction: the agent wraps its prompt as
#   AGENT goal="<texte>" turn=.. trace_tail=".." reply with ...
# fall back to the raw line when the wrapper is absent.
extract_goal() {
    sed -n 's/^AGENT goal="\(.*\)" turn=.*/\1/p' | head -1
}

# answer extraction from the batch client output: strip ANSI colors, keep
# the text between the dashed line after "réponse" and the closing one.
extract_answer() {
    sed 's/\x1b\[[0-9;]*m//g' | awk '
        /réponse/ { found=1; next }
        found && !dash && /^[[:space:]]*-{10,}/ { dash=1; next }
        found && dash && /^[[:space:]]*-{10,}/ { exit }
        found && dash { print }
    '
}

call_backend() {
    goal=$1
    if [ -n "${LLM_REAL_BACKEND:-}" ]; then
        # shellcheck disable=SC2086
        printf '%s\n/quit\n' "$goal" | $LLM_REAL_BACKEND "$goal" 2>/dev/null
    else
        # vrai LLM = moteur persistant + client batch (rapide, quelques s)
        printf '%s\n/quit\n' "$goal" | \
            INFERENCE_TRAINING="$INFERENCE_TRAINING" \
            "$INF_BIN" --mount "$ENG_ROOT" --batch - 2>/dev/null
    fi
}

while :; do
    [ -f "$cnt" ] && n=$(cat "$cnt" 2>/dev/null)
    if [ -f "$in" ]; then
        lines=$(wc -l < "$in" | tr -d ' ')
        if [ "$lines" -gt "$n" ]; then
            n=$lines
            echo "$n" > "$cnt"
            line=$(tail -1 "$in")
            goal=$(printf '%s\n' "$line" | extract_goal)
            [ -n "$goal" ] || goal=$line
            raw=$(call_backend "$goal")
            printf '%s\n' "$raw" > "$dir/last-raw.$inst.log" 2>/dev/null
            ans=$(printf '%s\n' "$raw" | extract_answer | sed '/^$/d')
            [ -n "$ans" ] || ans="(pas de réponse du moteur)"
            json=$(printf '%s' "$ans" | python3 -c \
                'import json,sys; print(json.dumps({"answer": sys.stdin.read().strip()}))' \
                2>/dev/null || printf '{"answer": "%s"}' "$(printf '%s' "$ans" | sed 's/"/\\"/g')")
            printf 'Output:\n[0]: 0.5\nAgent:\n%s\n' "$json" > "$out"
        fi
    fi
    sleep 0.2 2>/dev/null || sleep 1
done
