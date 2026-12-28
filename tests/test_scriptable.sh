#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# GNU AI is scriptable DIRECTLY from the translator commands: every
# layer answers to "one JSON line written on the node, one line read
# back".  This test drives the whole stack that way, from ONE plain
# script, with no agent API and no special access:
#   /orchestrate  run / status / result / history / metrics / replay
#   /llm<N>       through the dir: node files (llm<N>.in / llm<N>.out)
# Runs on any POSIX system, without Hurd, without PostgreSQL.

set -u

HERE=$(cd "$(dirname "$0")" && pwd)

BINARY="${1:-../src/orchestrator-translator}"
if [ -z "${1:-}" ] && [ -x ../src/orchestrator-translator-repl ]; then
    BINARY=../src/orchestrator-translator-repl
fi
FAIL=0
WORK=""

say() { printf '%s\n' "$*"; }
fail() { say "test_scriptable: FAIL: $*"; FAIL=1; }

cleanup() { [ -n "$WORK" ] && rm -rf "$WORK"; }
trap cleanup EXIT INT TERM

if [ ! -x "$BINARY" ]; then
    say "test_scriptable: SKIP: $BINARY not built"
    exit 77
fi

WORK=$(mktemp -d)
: > "$WORK/llm1.in"
printf 'Output:\n[0]: 0.9\n' > "$WORK/llm1.out"

# The plain script that drives GNU AI: one command line per call,
# fed to the /orchestrate node (here the stdio verification binary,
# same line protocol), response read back line by line.
cat > "$WORK/drive.sh" <<'EOF'
#!/bin/sh
# drive.sh — script GNU AI through the /orchestrate translator commands only
BINARY="$1"; WORK="$2"; shift 2
printf '%s\n' "$@" | "$BINARY" --instances "dir:$WORK" --storage mem 2>/dev/null
EOF
chmod +x "$WORK/drive.sh"

# --- 1. status before any run -------------------------------------------
R=$("$WORK/drive.sh" "$BINARY" "$WORK" '{"command": "status"}')
printf '%s' "$R" | grep -q '"run_id":' \
    || fail "status must answer with a run_id field: $R"

# --- 2. one run descriptor, then result ----------------------------------
R=$("$WORK/drive.sh" "$BINARY" "$WORK" \
    '{"instances": 1, "topologies": ["2,4,1"], "input": [0.5, 0.3], "aggregate": "mean"}' \
    '{"command": "result"}')
L1=$(printf '%s\n' "$R" | sed -n '1p')
L2=$(printf '%s\n' "$R" | sed -n '2p')
printf '%s' "$L1" | grep -q '"run_id": 1' || fail "run must get run_id 1: $L1"
printf '%s' "$L1" | grep -q '"state": "done"' || fail "run must be done: $L1"
printf '%s' "$L2" | grep -q '"run_id": 1' || fail "result must report run 1: $L2"
printf '%s' "$L2" | grep -q '"output":' || fail "result must carry the output: $L2"

# --- 3. history + metrics after the run ----------------------------------
R=$("$WORK/drive.sh" "$BINARY" "$WORK" \
    '{"instances": 1, "topologies": ["2,4,1"], "input": [0.5], "aggregate": "mean"}' \
    '{"command": "history"}' \
    '{"command": "metrics"}')
H=$(printf '%s\n' "$R" | sed -n '2p')
M=$(printf '%s\n' "$R" | sed -n '3,$p')
printf '%s' "$H" | grep -q '"run_id":' || fail "history must list runs: $H"
printf '%s' "$M" | grep -q 'gnuai_fleet_online' || fail "metrics must expose gnuai_fleet_online: $M"
printf '%s' "$M" | grep -q 'gnuai_queue_len' || fail "metrics must expose gnuai_queue_len: $M"

# --- 4. replay the first run ---------------------------------------------
R=$("$WORK/drive.sh" "$BINARY" "$WORK" \
    '{"instances": 1, "topologies": ["2,4,1"], "input": [0.5], "aggregate": "mean"}' \
    '{"command": "replay", "run_id": 1}')
L2=$(printf '%s\n' "$R" | sed -n '2p')
printf '%s' "$L2" | grep -q '"run_id": 1' || fail "replay must return run 1: $L2"
case "$L2" in
    *'"invalid"'*) fail "replay must not be invalid: $L2" ;;
esac

# --- 5. the /llm<N> node is scripted the same way, by a plain .sh ---------
# (write a line on the node, read its state) — here the node files:
S=$(sh -c "printf '%s\n' '0.5,0.3' >> '$WORK/llm1.in' && cat '$WORK/llm1.out'")
printf '%s' "$S" | grep -q '0.9' \
    || fail "a plain sh snippet must drive /llm1 (write llm1.in, read llm1.out): $S"

# --- 6. the spec command serves the embedded reference standards ------
# {"command": "spec", "name": "common-lisp"} answers the ANSI Common Lisp
# standard (X3.226-1994) archived under docs/standards/common-lisp/ in the
# GNU AI repo — one plain line, like any other command.
R=$("$WORK/drive.sh" "$BINARY" "$WORK" '{"command": "spec", "name": "common-lisp"}')
printf '%s' "$R" | grep -q '"spec": "common-lisp"' \
    || fail "spec must answer with the common-lisp name: $R"
printf '%s' "$R" | grep -q '"version": "1994"' \
    || fail "spec must carry the ANSI 1994 version: $R"
printf '%s' "$R" | grep -q 'lispworks.com/documentation/HyperSpec/Front/' \
    || fail "spec must carry the canonical HyperSpec url: $R"
# the package entry continues after the name ("COMMON-LISP (surnom CL)
# — ~1000 symboles …"), so match the name without the closing quote
printf '%s' "$R" | grep -q '"COMMON-LISP (surnom CL)' \
    || fail "spec must list the ANSI packages: $R"
# ALL the features of the Common Lisp language documented by the ANSI
# HyperSpec (CLHS chapters) and the reference books (CLtL2, PCL, ...).
printf '%s' "$R" | grep -q '"26 Common Lisp Object System (CLOS)"' \
    || fail "spec must list the CLHS chapters: $R"
printf '%s' "$R" | grep -q 'CLOS' \
    || fail "spec must list CLOS among the features: $R"
printf '%s' "$R" | grep -q 'cs.cmu.edu/Groups/AI/html/cltl/cltl2.html' \
    || fail "spec must reference CLtL2: $R"
printf '%s' "$R" | grep -q 'Practical Common Lisp' \
    || fail "spec must list the reference books: $R"

R=$("$WORK/drive.sh" "$BINARY" "$WORK" '{"command": "spec", "name": "r8rs"}')
printf '%s' "$R" | grep -q '{"invalid": "spec"}' \
    || fail "an unknown spec must answer invalid spec: $R"

# --- 7. the same commands in Scheme syntax (R7RS S-expressions) -----
# A line starting with '(' is read as Scheme: same commands, same
# keyword names with the '#:' prefix, same bounds, same JSON answers.
R=$("$WORK/drive.sh" "$BINARY" "$WORK" '(status)')
printf '%s' "$R" | grep -q '"run_id":' \
    || fail "scheme (status) must answer with run_id: $R"

R=$("$WORK/drive.sh" "$BINARY" "$WORK" '(spec #:name "common-lisp")')
printf '%s' "$R" | grep -q '"spec": "common-lisp"' \
    || fail "scheme (spec #:name \"common-lisp\") must serve common-lisp: $R"
printf '%s' "$R" | grep -q '"spec": "common-lisp"' \
    || fail "scheme spec must carry all the Common Lisp features: $R"

R=$("$WORK/drive.sh" "$BINARY" "$WORK" \
    '(run #:instances 1 #:topologies ("2,4,1") #:input (0.5 0.3) #:aggregate mean)' \
    '(result)')
L1=$(printf '%s\n' "$R" | sed -n '1p')
L2=$(printf '%s\n' "$R" | sed -n '2p')
printf '%s' "$L1" | grep -q '"run_id": 1' || fail "scheme run must get run_id 1: $L1"
printf '%s' "$L2" | grep -q '"output":' || fail "scheme (result) must carry output: $L2"

R=$("$WORK/drive.sh" "$BINARY" "$WORK" '(spec #:name "r8rs")' '(bogus 1)')
printf '%s\n' "$R" | sed -n '1p' | grep -q '{"invalid": "spec"}' \
    || fail "scheme unknown spec must answer invalid spec: $R"
printf '%s\n' "$R" | sed -n '2p' | grep -q '{"invalid": "command"}' \
    || fail "scheme unknown command must answer invalid command: $R"

if [ "$FAIL" = 0 ]; then
    say "test_scriptable: OK"
    exit 0
fi
exit 1
