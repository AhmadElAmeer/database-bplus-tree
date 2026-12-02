#!/bin/sh
# Smoke test for the bptctl command-line tool: usage $0 path/to/bptctl
set -eu
BPT="$1"
DB=$(mktemp -u /tmp/bptctl.XXXXXX)
trap 'rm -f "$DB"' EXIT
fail() { echo "FAIL: $*"; exit 1; }

"$BPT" "$DB" put apple red
"$BPT" "$DB" put banana yellow
[ "$("$BPT" "$DB" get apple)" = "red" ] || fail "get"
"$BPT" "$DB" put apple green
[ "$("$BPT" "$DB" get apple)" = "green" ] || fail "replace"
printf 'cherry\tdark red\ndate\tbrown\nno tab here\n' | "$BPT" "$DB" load | grep -q "loaded 2 pairs" || fail "load"
[ "$("$BPT" "$DB" scan b d | cut -f1 | tr '\n' ' ')" = "banana cherry " ] || fail "scan range"
"$BPT" "$DB" del banana
if "$BPT" "$DB" get banana 2>/dev/null; then fail "deleted key still there"; fi
if "$BPT" "$DB" del banana 2>/dev/null; then fail "deleting twice succeeded"; fi
"$BPT" "$DB" check | grep -q "keys 3" || fail "check"
"$BPT" "$DB" check | grep -q "all invariants hold" || fail "invariants"
if "$BPT" "$DB" put "" x 2>/dev/null; then fail "empty key accepted"; fi
if "$BPT" "$DB" frobnicate 2>/dev/null; then fail "unknown command accepted"; fi
seq 1 3000 | awk '{printf "key%05d\tvalue %d\n", $1, $1}' | "$BPT" "$DB" load >/dev/null
"$BPT" "$DB" stats | grep -q "height 2" || fail "tree did not grow"
echo "bptctl: all checks passed"
