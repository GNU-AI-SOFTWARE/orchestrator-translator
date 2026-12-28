#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# REGRESSION SUITE for the Scheme/Lisp command syntax of /orchestrate
# (src/scheme.c).  Every line below is one command; the expected answer
# is grepped.  Covers: plain commands, keywords '#:', lists, numbers
# (int, decimal, rational a/b), booleans #t/#f/t/nil, quote ' and
# (quote ...), line comments ';', and the invalid shapes that must
# answer {"invalid": ...} and never crash.
#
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
fail() { say "test_scheme: FAIL: $*"; FAIL=1; }
cleanup() { [ -n "$WORK" ] && rm -rf "$WORK"; }
trap cleanup EXIT INT TERM

if [ ! -x "$BINARY" ]; then
    say "test_scheme: SKIP: $BINARY not built"
    exit 77
fi

WORK=$(mktemp -d)
: > "$WORK/llm1.in"
printf 'Output:\n[0]: 0.9\n' > "$WORK/llm1.out"

# one <line> <grep-pattern> pair per expectation
check() {
    line="$1"; pat="$2"
    R=$(printf '%s\n' "$line" | "$BINARY" --instances "dir:$WORK" --storage mem 2>/dev/null)
    printf '%s' "$R" | grep -q "$pat" \
        || fail "line [$line] must match [$pat], got: $R"
}

# --- valid commands ---------------------------------------------------
check '(status)'                            '"run_id":'
check '(result)'                            '"empty": true'
check '(history)'                           '"run_id"'
check '(metrics)'                           'gnuai_fleet_online'
check '(queue)'                             '"queue"'
check '(watch)'                              '"run_id"'
check '(spec "common-lisp")'                      '"spec": "common-lisp"'
check '(spec #:name "common-lisp")'                 '"spec": "common-lisp"'
check '(run #:instances 1 #:topologies ("2,4,1") #:input (0.5 0.3) #:aggregate mean)' '"run_id": 1'
check '(run #:instances 1 #:topologies ("2,4,1") #:input (1/2 0.25 -3) #:aggregate (quote mean))' '"run_id":'  # rationals + quote
check '(run #:instances 1 #:topologies ("2,4,1") #:input (0.5) #:aggregate majority #:priority 5)' '"run_id":'
check '(autolearn #:enabled #t #:threshold 0.9)' '"enabled": true'
check '(autolearn #:enabled #f)'              '"enabled": false'
check '(autolearn #:enabled t)'               '"enabled": true'    # Lisp t
check '(autolearn #:enabled nil)'             '"enabled": false'   # Lisp nil
check '(scale #:target 2)'                    '"online": 2'
check '(autoscale #:enabled #t #:min 1 #:max 8)' '"autoscale"'
check '(replay #:run_id 1)'                  '"run_id"'
check '(cancel #:run_id 1)'                  ''

# --- Lisp spellings: quote and (quote ...) ---------------------------
check "'(status)"                            '"run_id":'
check '(quote status)'                      '"run_id":'
check "'(spec \"common-lisp\")"                     '"spec": "common-lisp"'
check "(quote (spec))"                       '{"invalid": "quote"}'  # quote of a list: clean rejection

# --- comments ----------------------------------------------------------
check '; commentaire de ligne
(status)'                                    '"run_id":'

# --- invalid shapes: readable {"invalid": ...}, never a crash ------------
check '(bogus)'                              '{"invalid": "command"}'
check '(spec)'                               '{"invalid": "name"}'
check '(spec #:name "r8rs")'                 '{"invalid": "spec"}'
check '(run #:instances 999 #:topologies ("2,4,1") #:input (0.5) #:aggregate mean)' '{"invalid": "instances"}'
check '(run #:instances 1 #:topologies ("2,4,1") #:input (0.5) #:aggregate bogus)' '{"invalid": "aggregate"}'
check '(run #:instances 1 #:topologies ("2,4,1") #:aggregate mean)' '{"invalid": "input"}'
check '(status'                              '{"invalid":'
check '(status))'                            '{"invalid":'
check '(run #:instances 1 #:topologies ("2,4,1") #:input (0.5) #:aggregate "mean" #:unknown 1)' '{"invalid": "unknown"}'
check '("not-a-symbol")'                    '{"invalid":'
check '(status) extra'                       '{"invalid":'

# --- Common Lisp reader forms -----------------------------------------
check '#| commentaire bloc |# (status)'       '"run_id":'
check '#| imbrique #| deux |# un |# (status)'    '"run_id":'
check '`(status)'                                '"run_id":'
check '(run #:instances #x1 #:topologies ("2,4,1") #:input (#b1010 #o17 2d1 1.5e1 1/3) #:aggregate mean)' '"run_id":'
check '(run :instances 1 :topologies ("2,4,1") :input (0.5) :aggregate :mean)' '"run_id":'
check '(spec :name "common-lisp")'                      '"spec": "common-lisp"'
check '(agents)'                                 '"count": 72'
check "(quote (spec))"                           '{"invalid": "quote"}'
check '(run #:instances 1 #:topologies ("2,4,1") #:input (0.5) #:aggregate |mean value|)' '{"invalid": "aggregate"}'

# --- robustness: long reader-macro prefix runs must answer {"invalid": ...},
# never crash (prefixes are consumed iteratively, no unbounded recursion) --
check "$(printf "%.0s'" $(seq 1 60000))status)"   '{"invalid":'
check "$(printf "%.0s#'" $(seq 1 30000))(status)"  '{"invalid":'

if [ "$FAIL" = 0 ]; then
    say "test_scheme: OK"
    exit 0
fi
exit 1
