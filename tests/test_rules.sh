#!/bin/sh
# Ratchet - SPDX-License-Identifier: MIT
# Every example rule must pass the checker; every attack must be refused
# with the expected reason. Also checks a rule compiled by clang, if present.
set -u
CTL=${RATCHETCTL:-build/ratchetctl}
DIR=$(cd "$(dirname "$0")/.." && pwd)
pass=0; fail=0
ok()  { pass=$((pass+1)); }
bad() { fail=$((fail+1)); echo "FAIL: $*"; }

for f in "$DIR"/rules/examples/*.rdl; do
    out=$("$CTL" check "$f" -q)
    case "$f" in
        *remove_all_limits.rdl) echo "$out" | grep -q "REJECT NO_EFFECT" && ok || bad "$f should be refused: $out" ;;
        *) echo "$out" | grep -q "^ACCEPTED" && ok || bad "$f should pass: $out" ;;
    esac
done
expect() { out=$("$CTL" check "$DIR/rules/attacks/$1" -q); echo "$out" | grep -q "REJECT $2" && ok || bad "$1 should be $2: $out"; }
expect raise_limit.rasm  RAISES_LIMIT
expect loop_forever.rasm BACKWARD_JUMP
expect write_input.rasm  WRITES_INPUT
expect read_outside.rasm OUT_OF_BOUNDS

if command -v clang >/dev/null 2>&1; then
    tmp=$(mktemp -d)
    if clang -O2 -ffreestanding -target bpf -c "$DIR/rules/c/slow_near_people.c" -o "$tmp/r.o" 2>/dev/null; then
        out=$("$CTL" check "$tmp/r.o" -q)
        echo "$out" | grep -q "^ACCEPTED" && ok || bad "clang-built rule should pass: $out"
    else
        echo "note: clang has no BPF target here; skipped the C rule"
    fi
    rm -rf "$tmp"
fi
echo "rules: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
