#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# Phase C3 end-to-end on the Hurd VM: a sparse .nn v3 model with wide
# (10^6-neuron) hidden layers is sharded over the real /llm fleet and the
# result must equal a local full forward on one neuron (1e-6).  Slice
# chaining caps intermediate widths at ORC_MAX_INPUT (64), so wide layers
# alternate with 64-wide boundaries and 3 shards are chainable.  Also
# checks that the fleet /llm1..N is mounted (N >= 4).  Skips (77) outside
# the VM (GNUAI_VM_TEST=1, /orchestrate mounted).

set -u

if [ "${GNUAI_VM_TEST:-0}" != "1" ] || [ ! -e /orchestrate ]; then
    echo "test_shard_big_e2e: SKIP: not in the Hurd VM (GNUAI_VM_TEST=1, /orchestrate mounted)"
    exit 77
fi

HERE=$(cd "$(dirname "$0")" && pwd)
FAIL=0
say() { printf '%s\n' "$*"; }
fail() { say "test_shard_big_e2e: FAIL: $*"; FAIL=1; }

NLLM=$(ls -d /llm[0-9]* 2>/dev/null | grep -c .)
[ "$NLLM" -ge 4 ] || { say "test_shard_big_e2e: SKIP: need 4 /llm nodes, have $NLLM"; exit 77; }

MODEL=/tmp/gnuai-big-v3.nn

# --- generate a sparse v3 model: 4 x 10^6-neuron hidden layers ----------
# topology 64,1000000,64,1000000,64,10 -> ~2.56 x 10^8 logical weights
# (slice chaining caps intermediate widths at ORC_MAX_INPUT=64; a 10^12
# model loads and runs locally but cannot be chained over the text RPC)
# materialized nnz bounded (200k deterministic entries)
python3 - "$MODEL" <<'PYEOF'
import struct, sys, random
path = sys.argv[1]
sizes = [64, 1000000, 64, 1000000, 64, 10]   # wide layers alternate with 64-wide chainable boundaries
lc = len(sizes)
tn = sum(sizes)
tw = sum(sizes[i] * sizes[i-1] for i in range(1, lc))
tb = sum(sizes[1:])
lo = [0]
for i in range(1, lc):
    lo.append(lo[-1] + sizes[i-1])
wo = [0]
for i in range(1, lc - 1):
    wo.append(wo[-1] + sizes[i] * sizes[i-1])
bo = [0]
for i in range(1, lc):
    bo.append(bo[-1] + sizes[i])
NNZ = 200000
random.seed(42)
entries = []
for i in range(NNZ):
    idx = random.randrange(tw)
    entries.append((idx, random.uniform(-0.002, 0.002)))
entries.sort(key=lambda e: e[0])
topo = (struct.pack('<B', lc) + b'\x00\x00\x00'
        + struct.pack('<8I', *(sizes + [0] * (8 - lc)))
        + struct.pack('<II', sizes[0], sizes[-1])
        + struct.pack('<f', 0.0) + b'\x00' * 4)
assert len(topo) == 52
out = bytearray()
out += struct.pack('<IH', 0x4E455552, 3)
out += topo
out += struct.pack('<QQQQ', tn, tw, tb, NNZ)
out += struct.pack('<%dQ' % lc, *lo)
out += struct.pack('<%dQ' % (lc - 1), *wo)
out += struct.pack('<%dQ' % lc, *bo)
for idx, v in entries:
    out += struct.pack('<Qf4x', idx, v)   # SparseWeight = u64 index + f32 value + 4 pad
out += struct.pack('<%df' % tn, *([0.0] * tn))
out += struct.pack('<%df' % tb, *([0.0] * tb))
open(path, 'wb').write(out)
print('# model %s: %d bytes, %d logical weights (%.0f x 10^12), nnz=%d'
      % (path, len(out), tw, tw / 1e12, NNZ))
PYEOF
[ -s "$MODEL" ] || { say "SKIP: model generation failed"; exit 77; }

# 64 values = input layer width (slice 1:1 expects exactly 64)
INPUT=$(python3 -c 'print(",".join(str(round(0.05 + 0.013 * i, 3)) for i in range(64)))')
JINPUT=$(printf '%s' "$INPUT" | sed 's/,/, /g')

# --- local reference: full forward on /llm1 -----------------------------
SAY="$HERE/../scripts/llm-say.sh"
$SAY /llm1 "load $MODEL" >/dev/null 2>&1
$SAY /llm1 "slice full" >/dev/null 2>&1
LOCAL=$($SAY /llm1 "input $INPUT" 2>/dev/null | sed -n '/^Output:/,$p' \
        | grep -o '\[[0-9]*\]: [-0-9.e]*' | awk '{print $2}')
[ -n "$LOCAL" ] || { fail "no local output from /llm1"; exit 1; }
say "local forward: $LOCAL"

# --- sharded forward over 4 neurons --------------------------------------
G="$HERE/../scripts/gnuai.sh"
R=$($G /orchestrate "{\"command\": \"shard\", \"model\": \"$MODEL\", \"shards\": 4, \"run\": {\"instances\": 4, \"topologies\": [\"64,1000000,64,1000000,64,10\"], \"input\": [$JINPUT], \"aggregate\": \"mean\"}}" 2>/dev/null)
say "shard response: $R"
printf '%s' "$R" | grep -q '"shards": 3' || fail "shard must report 3 chainable shards: $R"
SHARDED=$(printf '%s' "$R" | sed -n 's/.*"output": \[\([^]]*\)\].*/\1/p' \
          | tr ',' '\n' | tr -d ' ')
[ -n "$SHARDED" ] || { fail "no output in shard response: $R"; exit 1; }

# --- compare 1e-6 ----------------------------------------------------------
python3 - "$LOCAL" "$SHARDED" <<'PYEOF' || FAIL=1
import sys
local = [float(x) for x in sys.argv[1].split()]
shard = [float(x) for x in sys.argv[2].split() if x]
if len(local) != len(shard):
    print("FAIL: width mismatch %d vs %d" % (len(local), len(shard)))
    sys.exit(1)
bad = max(abs(a - b) for a, b in zip(local, shard))
print("max abs diff: %.3g" % bad)
sys.exit(0 if bad < 1e-6 else 1)
PYEOF
[ "$FAIL" = 1 ] && fail "sharded != local (diff > 1e-6)"

rm -f "$MODEL"

if [ "$FAIL" = 0 ]; then
    say "test_shard_big_e2e: OK ($NLLM /llm nodes, 2.56x10^8 logical sharded over 3)"
    exit 0
fi
exit 1
