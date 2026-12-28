# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>

#!/bin/sh
# fuzz.sh — phase E6/D4: mutation fuzz of the /orchestrate command
# parser (fuzz_orc).  Any signal (exit >= 128) fails the test.
# ITERS mutations (default 300; ITERS=100000 for a long soak).
set -u
cd "$(dirname "$0")/.."

DRV=tests/fuzz_orc
[ -x "$DRV" ] || { echo "fuzz: SKIP: driver not built"; exit 77; }
command -v python3 >/dev/null 2>&1 || { echo "fuzz: SKIP: no python3"; exit 77; }

ITERS=${ITERS:-300}
TMPD=$(mktemp -d /tmp/orch-fuzz-XXXXXX)
trap 'rm -rf "$TMPD"' EXIT

cat > "$TMPD/seed" <<'EOF'
{"instances": 4, "topologies": ["2,4,1"], "input": [0.5, 0.3], "aggregate": "majority"}
{"command": "status"}
{"command": "result"}
{"command": "replay", "run_id": 3}
{"command": "history"}
{"command": "watch"}
{"command": "autolearn", "enabled": true, "threshold": 0.9}
{"command": "conversation", "rounds": 2, "run": {"instances": 2, "topologies": ["2,4,1"], "input": [0.1], "aggregate": "mean"}}
{"command": "shard", "model": "/root/m.nn", "shards": 3, "run": {"instances": 1, "topologies": ["4,6,5,3"], "input": [0.1, 0.2], "aggregate": "mean"}}
{"command": "metrics"}
{"command": "fetch", "url": "https://example.org/x"}
{"command": "fetch_run", "url": "https://example.org/x", "run": {"instances": 1, "topologies": ["2,1"], "aggregate": "mean"}}
{"command": "agent", "goal": "store then answer", "tools": ["db_insert", "status"], "max_turns": 4, "instance": 1}
{"command": "agent", "goal": "x", "tools": ["shell"], "max_turns": 999}
{"command": "agent", "goal": "vote", "fleet": 4, "budget": 65536}
{"command": "canary", "model": "/root/m.nn", "previous": "/root/old.nn", "run": {"instances": 1, "topologies": ["2,1"], "input": [0.5], "aggregate": "mean"}}
{"command": "scale", "target": 8}
{"command": "autoscale", "enabled": true, "min": 1, "max": 16, "idle_timeout": 5}
{"command": "spec", "name": "lisp"}
{"command": "agents"}
{"command": "cancel", "run_id": 2}
{"command": "queue"}
(run #:instances 2 #:topologies ("2,4,1") #:input (0.5 0.3) #:aggregate mean)
(agent #:goal "g" #:tools (status) #:max-turns 2)
(fetch "https://example.org/x")
EOF

python3 - "$TMPD" "$ITERS" "$DRV" <<'PYEOF'
import os, random, subprocess, sys
d, iters, driver = sys.argv[1], int(sys.argv[2]), sys.argv[3]
base = open(os.path.join(d, 'seed'), 'rb').read()
random.seed(20261130)
bad = 0
for i in range(iters):
    b = bytearray(base)
    for _ in range(random.randint(1, 30)):
        op = random.random()
        if not b:
            break
        pos = random.randrange(len(b))
        if op < 0.5:
            b[pos] = random.randrange(256)
        elif op < 0.75:
            del b[pos:pos + random.randint(1, 24)]
        else:
            b[pos:pos] = bytes(random.randrange(256) for _ in range(random.randint(1, 24)))
    p = os.path.join(d, 'mut')
    open(p, 'wb').write(bytes(b))
    r = subprocess.run([driver, p], capture_output=True, timeout=20)
    if r.returncode < 0 or r.returncode >= 128:
        open(os.path.join(d, 'crash-%d' % i), 'wb').write(bytes(b))
        print('CRASH rc=%d iteration %d (saved crash-%d)' % (r.returncode, i, i))
        bad += 1
        if bad > 3:
            break
sys.exit(1 if bad else 0)
PYEOF
if [ $? -ne 0 ]; then
    echo "FAIL: fuzz_orc crashed (see $TMPD)"
    exit 1
fi
echo "fuzz: OK ($ITERS mutations, 0 crash)"
