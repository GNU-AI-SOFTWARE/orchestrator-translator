#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Phase 1.5 end-to-end on the Hurd VM: a .llm v3 model is decoded in
# pipeline-parallel over 2 real /llm neurons (block ranges via
# "llm slice", hidden vector passed at %.9g, per-shard KV-cache, last
# shard samples).  With argmax the sharded decode must be bit-identical
# to a local full decode on one neuron.  Skips (77) outside the VM.

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
. "$HERE/e2e-env.sh"
trap host_cleanup EXIT INT TERM

HERE=$(cd "$(dirname "$0")" && pwd)
SAY="$HERE/../scripts/llm-say.sh"
G="$HERE/../scripts/gnuai.sh"
FAIL=0
say() { printf '%s\n' "$*"; }
fail() { say "test_shard_llm_e2e: FAIL: $*"; FAIL=1; }

NLLM=$(count_llm)
[ "$NLLM" -ge 2 ] || { say "test_shard_llm_e2e: SKIP: need 2 /llm nodes, have $NLLM"; exit 1; }

MODEL=/tmp/gnuai-shard-llm.llm
PROMPT_IDS="259,99"             # "abc" BPE-encoded (merge 97,98 -> 259), as genx does

# --- a valid .llm v3 (sealed with SHA-256) ------------------------------
python3 - "$MODEL" <<'PYEOF'
import struct, sys, hashlib
path = sys.argv[1]
NPAR = 8192*32 + 4096*32 + 2*8352 + 32 + 8192*32 + 8192   # LLM_PARAM_FLOATS
# same deterministic fill as llm_init (seed = i * 2654435761, [-0.2, 0.2])
params = struct.pack('<%df' % NPAR,
    *([(((i * 2654435761) & 0xFFFFFFFF) & 0x7FFFFF) / 0x7FFFFF * 0.4 - 0.2
       for i in range(NPAR)]))
merges = struct.pack('<4H', 97, 98, 99, 100) + struct.pack('<4H', 98, 99, 100, 101)  # a-block then b-block
ti = struct.pack('<dQdq', 0.05, 10, 0.5, 1767225600)
hdr = struct.pack('<IIII', 0x4C4C4D31, 3, NPAR, 4)
digest = hashlib.sha256(hdr + params + merges + ti).digest()
open(path, 'wb').write(hdr + params + merges + ti + digest)
print('# model %s: %d bytes (v3 sealed)' % (path, 16 + len(params) + len(merges) + len(ti) + 32))
PYEOF
[ -s "$MODEL" ] || { say "SKIP: model generation failed"; exit 1; }

if [ "$ON_VM" = 0 ]; then
    # host dir: transport: the shard plumbing must answer a JSON line
    # (the numeric llm decode itself needs the real neuron translator)
    R=$(orc "{\"command\": \"shard\", \"model\": \"$MODEL\", \"shards\": 2, \"run\": {\"instances\": 2, \"topologies\": [\"llm\"], \"input\": [259, 99], \"aggregate\": \"mean\"}}" 2>/dev/null)
    case "$R" in
        '{'*'}'*) say "host shard response (plumbing ok): $(printf '%s' "$R" | head -c 120)" ;;
        *) fail "shard command must answer JSON on host too: $R" ;;
    esac
    rm -f "$MODEL"
    [ "$FAIL" = 0 ] && say "test_shard_llm_e2e: OK (host: shard plumbing)"
    exit "$FAIL"
fi

# --- local reference: full decode on /llm1 (argmax) ----------------------
$SAY /llm1 "llm load $MODEL" >/dev/null 2>&1
LOCAL=$($SAY /llm1 "genx 0 0 1.0 16 1 abc" 2>/dev/null | sed -n '/LLM generation (last):/{n;p}' | sed 's/^  //')
say "local decode: '$LOCAL'"
[ -n "$LOCAL" ] || { fail "no local generation from /llm1"; exit 1; }

# --- sharded pipeline decode over /llm1,/llm2 ------------------------------
R=$(orc "{\"command\": \"shard\", \"model\": \"$MODEL\", \"shards\": 2, \"run\": {\"instances\": 2, \"topologies\": [\"llm\"], \"input\": [259, 99], \"aggregate\": \"mean\"}}" 2>/dev/null)
say "shard response: $R"
printf '%s' "$R" | grep -q '"format": "llm"' || fail "not an llm shard response: $R"
printf '%s' "$R" | grep -q '"shards": 2' || fail "shard must report 2 shards: $R"
TOKENS=$(printf '%s' "$R" | sed -n 's/.*"tokens": \[\([^]]*\)\].*/\1/p' | tr ',' ' ')
[ -n "$TOKENS" ] || { fail "no tokens in shard response: $R"; exit 1; }
say "sharded tokens: $TOKENS"

# --- decode the sharded tokens and compare --------------------------------
# keep only prompt + the same 16 generated tokens as the local reference
TOK19=$(printf '%s' "$TOKENS" | awk '{for (i=1; i<=19 && i<=NF; i++) printf "%s%s", (i>1?",":""), $i}')
SHARDED=$($SAY /llm1 "llm tok2text $TOK19" 2>/dev/null | sed -n '/LLM generation (last):/{n;p}' | sed 's/^  //')
say "sharded decode: '$SHARDED'"
# sharded tokens = prompt + generated; local = generated only
EXPECTED="abc$LOCAL"
if [ "$SHARDED" != "$EXPECTED" ]; then
    fail "sharded decode '$SHARDED' != local 'abc$LOCAL'"
fi

rm -f "$MODEL"

if [ "$FAIL" = 0 ]; then
    say "test_shard_llm_e2e: OK (pipeline 2 shards == local decode, bit-identical)"
    exit 0
fi
exit 1
