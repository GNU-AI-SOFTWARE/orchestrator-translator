#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Claire Marie Coralie Énée <claire@gnu-ai.org>
#
# test_security2.sh — ADVANCED hostile-input suite for /orchestrate,
# complementing test_security.sh / fuzz.sh:
#   - 64 KiB boundary inputs (65535 / 65536 / 65537 / 70000 bytes)
#   - deep nesting (JSON arrays, (quote ...) forms, #| |# comments)
#   - NUL-adjacent bytes, invalid UTF-8, lone surrogates, \u0000
#   - format strings (%s %n %x) in every string field
#   - shell metacharacters (` ; $( ) | & > < newline) in goal/tools/
#     url/model/name fields
#   - SQL injection patterns in every string that reaches storage
#   - path traversal (../, absolute, file://) in url/model/previous
#   - huge counts, negative numbers, duplicate keys, unterminated
#     quotes/comments
# Every hostile line must yield exactly ONE readable JSON line and
# exit code 0 — never a crash, never a hang, never multi-line output
# (the metrics command is the single documented exception: its
# Prometheus body is multi-line by design).  Every invocation runs
# under timeout(1).

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
BINARY="${1:-$HERE/../src/orchestrator-translator}"
if [ -z "${1:-}" ] && [ -x "$HERE/../src/orchestrator-translator-repl" ]; then
    BINARY="$HERE/../src/orchestrator-translator-repl"
fi
FAIL=0
WORK=""
STUB_PID=""

say() { printf '%s\n' "$*"; }
fail() { say "test_security2: FAIL: $*"; FAIL=1; }
cleanup() {
    [ -n "$STUB_PID" ] && kill "$STUB_PID" 2>/dev/null
    [ -n "$WORK" ] && rm -rf "$WORK"
    rm -f /tmp/gnuai-pwned2 /tmp/gnuai-pwned-trav2
}
trap cleanup EXIT INT TERM

if [ ! -x "$BINARY" ]; then
    say "test_security2: SKIP: $BINARY not built"
    exit 77
fi
command -v python3 >/dev/null 2>&1 || { say "test_security2: SKIP: no python3"; exit 77; }

WORK=$(mktemp -d)
: > "$WORK/llm1.in"
printf 'Output:\n[0]: 0.9\n' > "$WORK/llm1.out"
# scripted LLM for agent-tool cases
"$HERE/llm-stub.sh" "$WORK" 1 "$WORK" &
STUB_PID=$!

run() {  # run <line> : feed one line, capture stdout; sets OUT and RC
    OUT=$(printf '%s' "$1" | timeout 30 "$BINARY" --instances "dir:$WORK" \
          --storage mem 2>/dev/null)
    RC=$?
}

# feed <label> <line> — strict contract: exit 0, exactly one line,
# starting with '{' (metrics excluded by caller)
feed() {
    label=$1; line=$2
    run "$line
"
    if [ "$RC" -ge 128 ]; then
        fail "$label: crashed (rc=$RC)"
        return
    fi
    if [ "$RC" -ne 0 ]; then
        fail "$label: exit code $RC (want 0)"
        return
    fi
    n=$(printf '%s\n' "$OUT" | grep -c .)
    if [ "$n" -ne 1 ]; then
        fail "$label: expected 1 response line, got $n: $(printf '%s' "$OUT" | head -c 120)"
        return
    fi
    case "$OUT" in
        '{'*) : ;;
        *) fail "$label: response is not one JSON line: $(printf '%s' "$OUT" | head -c 120)" ;;
    esac
}

# feed_raw <label> <printf-format> — bytes may include NUL; same contract
feed_raw() {
    label=$1; fmt=$2
    OUT=$(printf "$fmt" | timeout 30 "$BINARY" --instances "dir:$WORK" \
          --storage mem 2>/dev/null)
    RC=$?
    if [ "$RC" -ge 128 ]; then
        fail "$label: crashed (rc=$RC)"
        return
    fi
    n=$(printf '%s\n' "$OUT" | grep -c .)
    if [ "$n" -ne 1 ]; then
        fail "$label: expected 1 response line, got $n"
        return
    fi
    case "$OUT" in
        '{'*) : ;;
        *) fail "$label: response is not one JSON line" ;;
    esac
}

# ---------------------------------------------------------------------
# 1. 64 KiB boundary (ORC_MAX_LINE = 65536)
# ---------------------------------------------------------------------
python3 - "$WORK" > "$WORK/lines.txt" <<'PYEOF'
import sys
w = sys.argv[1]
def emit(label, line):
    open(w + "/lines.txt", "a").write(label + "\t" + line + "\n")
# 65535 bytes: accepted by the line limit (parse answer, one line)
emit("line-65535", '{"command": "status", "pad": "' + "A" * (65535 - 26) + '"}')
# 65536 and over: toolong
emit("line-65536", '{"command": "status", "pad": "' + "A" * (65536 - 26) + '"}')
emit("line-65537", '{"command": "status", "pad": "' + "A" * (65537 - 26) + '"}')
emit("line-70000", '{"command": "status", "pad": "' + "A" * 70000 + '"}')
# 65535-byte valid descriptor-ish (topology near limit inside line)
emit("line-65535-run", '{"instances": 1, "topologies": ["' + "2" * 63 + '"], "input": [0.5], "aggregate": "mean", "pad": "' + "B" * (65535 - 120) + '"}')
PYEOF
while IFS="$(printf '\t')" read -r label line; do
    [ -n "$label" ] || continue
    feed "$label" "$line"
    case "$label" in
        line-65536|line-65537|line-70000)
            case "$OUT" in *'"invalid": "toolong"'*) : ;; *) fail "$label must answer toolong: $OUT" ;; esac ;;
    esac
done < "$WORK/lines.txt"

# ---------------------------------------------------------------------
# 2. Deep nesting
# ---------------------------------------------------------------------
feed "deep json arrays 30000" "$(python3 -c 'print("{\"command\": " + "["*30000 + "]"*30000 + "}")')"
feed "deep json objects 20000" "$(python3 -c 'print("{\"a\": "*20000 + "1" + "}"*20000)')"
feed "scheme quote-nest 9000" "$(python3 -c 'import sys; sys.stdout.write("(quote "*9000 + "status" + ")"*9000)')"
feed "scheme prefix-quotes 60000" "$(python3 -c 'import sys; sys.stdout.write("\x27"*60000 + "status")')"
feed "scheme block-comment nest 5000" "$(python3 -c 'import sys; sys.stdout.write("#|"*5000 + "x" + "|#"*5000 + "(status)")')"
feed "scheme deep list 30000" "$(python3 -c 'import sys; sys.stdout.write("(run #:instances 1 #:topologies (" + "("*1 + ")"*1 + ") #:input (" + "0.5 "*29000 + ") #:aggregate mean)")')"

# ---------------------------------------------------------------------
# 3. NUL-adjacent bytes, invalid UTF-8, surrogates
# ---------------------------------------------------------------------
feed_raw "NUL inside command" '{"command": "sta\000tus"}\n'
feed_raw "NUL at start" '\000{"command": "status"}\n'
feed_raw "only NULs" '\000\000\000\n'
feed_raw "invalid utf8 raw" '{"command": "\xff\xfe\xfd"}\n'
feed_raw "truncated utf8 in string" '{"command": "agent", "goal": "a\xc3"}\n'
feed "lone surrogate" '{"command": "agent", "goal": "a\ud800b"}'
feed "null escape in string" '{"command": "agent", "goal": "a\u0000b"}'
feed_raw "high bytes everywhere" '\xff{"command": "\xff\xfe", "x": "\x80\x81"}\n'

# ---------------------------------------------------------------------
# 4. Format strings in every string field
# ---------------------------------------------------------------------
FS='%s%s%s%s%n%n%n%x%x%p%p%99999$d'
feed "format in goal" "{\"command\": \"agent\", \"goal\": \"$FS\"}"
feed "format in url" "{\"command\": \"fetch\", \"url\": \"http://x/$FS\"}"
feed "format in model" "{\"command\": \"shard\", \"model\": \"$FS\", \"shards\": 1, \"run\": {\"instances\": 1, \"topologies\": [\"2,1\"], \"input\": [0.5], \"aggregate\": \"mean\"}}"
feed "format in topology" '{"instances": 1, "topologies": ["%s%n%p"], "input": [0.5], "aggregate": "mean"}'
feed "format in key name" "{\"$FS\": 1}"
feed "format in spec name" "{\"command\": \"spec\", \"name\": \"$FS\"}"
feed "format in tool name" "{\"command\": \"agent\", \"goal\": \"x\", \"tools\": [\"$FS\"]}"

# ---------------------------------------------------------------------
# 5. Shell metacharacters in string fields
# ---------------------------------------------------------------------
MC='x"; touch /tmp/gnuai-pwned2; "$(touch /tmp/gnuai-pwned2)" `touch /tmp/gnuai-pwned2` | touch /tmp/gnuai-pwned2 & > /tmp/gnuai-pwned2'
feed "shell metachars in goal" "{\"command\": \"agent\", \"goal\": \"$MC\", \"max_turns\": 1}"
feed "shell metachars in url" "{\"command\": \"fetch\", \"url\": \"$MC\"}"
feed "shell metachars in model" "{\"command\": \"shard\", \"model\": \"$MC\", \"shards\": 2, \"run\": {\"instances\": 1, \"topologies\": [\"2,1\"], \"input\": [0.5], \"aggregate\": \"mean\"}}"
feed "shell metachars in canary previous" "{\"command\": \"canary\", \"model\": \"/tmp/m.nn\", \"previous\": \"$MC\", \"run\": {\"instances\": 1, \"topologies\": [\"2,1\"], \"input\": [0.5], \"aggregate\": \"mean\"}}"
feed "shell metachars in tool" "{\"command\": \"agent\", \"goal\": \"x\", \"tools\": [\"db_insert; touch /tmp/gnuai-pwned2\"]}"
feed "newline in goal" '{"command": "agent", "goal": "line1\nline2", "max_turns": 1}'
feed "quote in goal" '{"command": "agent", "goal": "a\"b\\\\c", "max_turns": 1}'
# the fetch URL that used to smash shell_quote's stack buffer (ASAN-proven)
feed "fetch url 550 quotes (former stack overflow)" "$(python3 -c 'import json; print(json.dumps({"command": "fetch", "url": "abc" + "\x27"*549}))')"
feed "fetch url quote-mix overflow variant" "$(python3 -c 'import json; print(json.dumps({"command": "fetch", "url": "abcd" + "\x27"*600}))')"

# ---------------------------------------------------------------------
# 6. SQL injection patterns in every string that reaches storage
# ---------------------------------------------------------------------
SQLI="x' OR '1'='1'; DROP TABLE runs; -- \"); DELETE FROM run_instances WHERE 1=1; --"
feed "sql in topology" "{\"instances\": 1, \"topologies\": [\"$SQLI\"], \"input\": [0.5], \"aggregate\": \"mean\"}"
feed "sql in aggregate-adjacent key" "{\"instances\": 1, \"topologies\": [\"2,1\"], \"input\": [0.5], \"aggregate\": \"mean\", \"x\": \"$SQLI\"}"
feed "sql in goal (persisted via agent archive)" "{\"command\": \"agent\", \"goal\": \"$SQLI\", \"max_turns\": 1}"
feed "sql in url" "{\"command\": \"fetch\", \"url\": \"http://x/?q=$SQLI\"}"
feed "sql in model" "{\"command\": \"shard\", \"model\": \"$SQLI\", \"shards\": 1, \"run\": {\"instances\": 1, \"topologies\": [\"2,1\"], \"input\": [0.5], \"aggregate\": \"mean\"}}"
feed "replay run_id huge saturated" '{"command": "replay", "run_id": 99999999999999999999999999}'
feed "replay run_id negative" '{"command": "replay", "run_id": -9223372036854775808}'
feed "cancel run_id zero" '{"command": "cancel", "run_id": 0}'
feed "run_id with sql-ish exponent" '{"command": "replay", "run_id": 1e5}'

# ---------------------------------------------------------------------
# 7. Path traversal in file/URL fields
# ---------------------------------------------------------------------
feed "fetch file:// url" '{"command": "fetch", "url": "file:///etc/passwd"}'
feed "fetch traversal url" '{"command": "fetch", "url": "../../../../etc/passwd"}'
feed "fetch absolute url" '{"command": "fetch", "url": "/etc/passwd"}'
feed "fetch scheme-relative" '{"command": "fetch", "url": "//etc/passwd"}'
feed "shard model traversal" '{"command": "shard", "model": "../../../../etc/passwd", "shards": 1, "run": {"instances": 1, "topologies": ["2,1"], "input": [0.5], "aggregate": "mean"}}'
feed "shard model absolute" '{"command": "shard", "model": "/etc/shadow", "shards": 1, "run": {"instances": 1, "topologies": ["2,1"], "input": [0.5], "aggregate": "mean"}}'
feed "canary previous traversal" '{"command": "canary", "model": "/tmp/m.nn", "previous": "../../../etc/passwd", "run": {"instances": 1, "topologies": ["2,1"], "input": [0.5], "aggregate": "mean"}}'
feed "spec name traversal" '{"command": "spec", "name": "../../../etc/passwd"}'
feed "url newline (mount cmd injection)" '{"command": "fetch", "url": "http://x\nrm -rf /"}'

# shard with a quote+newline in an EXISTING model filename: the
# response must stay one valid JSON line (model is escaped now)
python3 - "$WORK" "$BINARY" <<'PYEOF'
import struct, sys, os, json, subprocess
w, binary = sys.argv[1], sys.argv[2]
name = os.path.join(w, 'ev"il\nmodel.nn')
hdr = struct.pack('<IHB', 0x4E455552, 2, 3) + struct.pack('<8H', 2, 4, 1, 0, 0, 0, 0, 0)
open(name, 'wb').write(hdr)
line = json.dumps({"command": "shard", "model": name, "shards": 1,
                   "run": {"instances": 1, "topologies": ["2,4,1"],
                           "input": [0.5, 0.3], "aggregate": "mean"}})
p = subprocess.run([binary, "--instances", "dir:" + w, "--storage", "mem"],
                   input=line + "\n", capture_output=True, text=True, timeout=30)
try:
    json.loads(p.stdout.strip()); jok = True
except Exception:
    jok = False
ok = p.returncode == 0 and p.stdout.count("\n") == 1 and jok
print("SHARD_ESCAPE rc=%d lines=%d json=%s" % (p.returncode, p.stdout.count("\n"), jok))
if not ok:
    sys.exit(1)
PYEOF
[ $? -ne 0 ] && fail "shard model with quote/newline must stay one valid JSON line"

# ---------------------------------------------------------------------
# 8. Huge counts, negative numbers, duplicate keys, unterminated
# ---------------------------------------------------------------------
feed "instances saturating" '{"instances": 99999999999999999999999999, "topologies": ["2,1"], "input": [0.5], "aggregate": "mean"}'
feed "instances negative" '{"instances": -64, "topologies": ["2,1"], "input": [0.5], "aggregate": "mean"}'
feed "input 100000 values" "$(python3 -c 'import json; print(json.dumps({"instances": 1, "topologies": ["2,1"], "input": [0.5]*100000, "aggregate": "mean"}))')"
feed "topologies 1000 entries" "$(python3 -c 'import json; print(json.dumps({"instances": 1, "topologies": ["2,1"]*1000, "input": [0.5], "aggregate": "mean"}))')"
feed "tools 1000 entries" "$(python3 -c 'import json; print(json.dumps({"command": "agent", "goal": "x", "tools": ["status"]*1000}))')"
feed "rounds 1e30" '{"command": "conversation", "rounds": 1e30, "run": {"instances": 1, "topologies": ["2,1"], "input": [0.5], "aggregate": "mean"}}'
feed "shards negative" '{"command": "shard", "model": "/tmp/m", "shards": -5, "run": {"instances": 1, "topologies": ["2,1"], "input": [0.5], "aggregate": "mean"}}'
feed "max_turns LLONG_MAX" '{"command": "agent", "goal": "x", "max_turns": 9223372036854775807}'
feed "budget LLONG_MIN" '{"command": "agent", "goal": "x", "budget": -9223372036854775808}'
feed "threshold nan-ish" '{"command": "autolearn", "enabled": true, "threshold": 1e999}'
feed "duplicate command keys" '{"command": "status", "command": "status"}'
feed "duplicate instances keys" '{"instances": 1, "instances": 99, "topologies": ["2,1"], "input": [0.5], "aggregate": "mean"}'
feed "unterminated string" '{"command": "status'
feed "unterminated descriptor string" '{"instances": 1, "topologies": ["2,1'
feed "scheme unterminated string" '(fetch "http://x'
feed "scheme unterminated block comment" '#| never closed (status)'
feed "comment only" '; nothing here'
feed "lone open paren" '(' 
feed "empty line" ''
feed "just whitespace" '   '
feed "huge exponent number" '{"command": "replay", "run_id": 1e999}'
feed "minus only" '{"command": "replay", "run_id": -}'
feed "plus number" '{"command": "replay", "run_id": +5}'

# ---------------------------------------------------------------------
# 9. Agent-tool abuse through the scripted LLM (tools are driven by
#    the instance output, so hostile args enter via the stub)
# ---------------------------------------------------------------------
agent_case() {  # agent_case <label> <resp1-json-agent-line> <extra-args>
    label=$1; resp=$2; args=$3
    : > "$WORK/llm1.in"
    echo 0 > "$WORK/n"
    printf 'Agent:\n{"answer": "idle"}\n' > "$WORK/llm1.out"
    printf 'Agent:\n%s\n' "$resp" > "$WORK/resp1"
    line=$(printf '{"command": "agent", "goal": "t", %s}' "$args")
    run "$line
"
    if [ "$RC" -ge 128 ]; then
        fail "$label: crashed (rc=$RC)"
        return
    fi
    n=$(printf '%s\n' "$OUT" | grep -c .)
    if [ "$n" -ne 1 ]; then
        fail "$label: expected 1 response line, got $n"
        return
    fi
    case "$OUT" in
        '{'*) : ;;
        *) fail "$label: not one JSON line" ;;
    esac
}
agent_case "node_write traversal blocked" \
  '{"tool": "node_write", "args": {"node": "/tmp/gnuai-agent/../gnuai-pwned-trav2", "data": "PWNED"}}' \
  '"tools": ["node_write"], "max_turns": 2'
[ -e /tmp/gnuai-pwned-trav2 ] && fail "TRAVERSAL WRITE SUCCEEDED: /tmp/gnuai-pwned-trav2"
agent_case "node_write absolute outside sandbox" \
  '{"tool": "node_write", "args": {"node": "/tmp/gnuai-pwned2", "data": "PWNED"}}' \
  '"tools": ["node_write"], "max_turns": 2'
[ -e /tmp/gnuai-pwned2 ] && fail "WRITE OUTSIDE SANDBOX SUCCEEDED: /tmp/gnuai-pwned2"
agent_case "node_read arbitrary file refused" \
  '{"tool": "node_read", "args": {"node": "/etc/passwd"}}' \
  '"tools": ["node_read"], "max_turns": 2'
agent_case "node_read traversal refused" \
  '{"tool": "node_read", "args": {"node": "/llm/../../etc/passwd"}}' \
  '"tools": ["node_read"], "max_turns": 2'
agent_case "db_select table injection" \
  '{"tool": "db_select", "args": {"table": "runs\", \"where\": {\"id\": 1 OR 1=1 --"}}' \
  '"tools": ["db_select"], "max_turns": 2'
agent_case "db_select sql table" \
  '{"tool": "db_select", "args": {"table": "runs; DROP TABLE runs; --"}}' \
  '"tools": ["db_select"], "max_turns": 2'
agent_case "db_insert sql url" \
  '{"tool": "db_insert", "args": {"table": "training_data", "row": {"source_url": "x\x27; DROP TABLE runs;--", "content": "c", "checksum": "00"}}}' \
  '"tools": ["db_insert"], "max_turns": 2'
agent_case "web_get traversal url" \
  '{"tool": "web_get", "args": {"url": "http://../../etc/passwd"}}' \
  '"tools": ["web_get"], "max_turns": 2'
agent_case "web_get shell metachars url" \
  '{"tool": "web_get", "args": {"url": "http://x/; touch /tmp/gnuai-pwned2"}}' \
  '"tools": ["web_get"], "max_turns": 2'
agent_case "unknown tool with metachars" \
  '{"tool": "shell; touch /tmp/gnuai-pwned2", "args": {}}' \
  '"tools": ["status"], "max_turns": 2'

# ---------------------------------------------------------------------
# 10. Injection markers must NOT exist
# ---------------------------------------------------------------------
for m in /tmp/gnuai-pwned /tmp/gnuai-pwned2 /tmp/gnuai-pwned-trav /tmp/gnuai-pwned-trav2; do
    [ -e "$m" ] && fail "INJECTION SUCCEEDED: $m exists"
done

# repeated #:topologies beyond ORC_MAX_TOPOLOGIES must be rejected (OOB write fix)
feed "topologies-overflow" "$(python3 -c "print('(run ' + '#:topologies a '*4000 + ')')")"
[ "$RC" -lt 128 ] && printf '%s' "$OUT" | grep -q '{"invalid": "topologies"}' || fail "topologies-overflow: got rc=$RC out=$OUT"

if [ "$FAIL" = 0 ]; then
    say "test_security2: OK"
    exit 0
fi
exit 1
