#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
#
# Self-test for scripts/no-stubs.sh (Auth-A A11).
#
# The gate must flag unfinished-work markers and nothing else: a comment
# that legitimately talks about a boot stub or a host-test stub is fine.

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
gate="$root/scripts/no-stubs.sh"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/no-stubs.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

fail=0

pass() { echo "  PASS: $1"; }
bad() { echo "  FAIL: $1"; fail=1; }

mkdir -p "$tmp/pos" "$tmp/neg"

: > "$tmp/pos/sample.c"
printf '/* TODO: wire the rest */\n' >> "$tmp/pos/sample.c"
printf '// FIXME: wrong errno\n' >> "$tmp/pos/sample.c"
printf '/* XXX remove */\n' >> "$tmp/pos/sample.c"
printf '/* HACK around the lock */\n' >> "$tmp/pos/sample.c"
printf '/* the fast path is not implemented yet */\n' >> "$tmp/pos/sample.c"
positive_lines=5

cat > "$tmp/neg/sample.c" <<'EOF'
/* The riscv64 boot stub runs before paging exists. */
/* Host tests stub this arch hook. */
#define TODO_LIST_MAX 8
static int todo_count; /* a counter named todo_count is not a marker */
/* Anything after this point is done. */
EOF

echo "no-stubs gate self-test"
echo "======================="

echo "positive samples:"
out=$("$gate" "$tmp/pos" 2>&1)
rc=$?
if [ $rc -eq 0 ]; then
    bad "gate accepted a directory full of markers"
else
    pass "gate rejects markers"
fi
hits=$(printf '%s\n' "$out" | grep -c 'sample\.c:')
if [ "$hits" -eq "$positive_lines" ]; then
    pass "all $positive_lines markers reported ($hits)"
else
    bad "expected $positive_lines reported markers, got $hits"
    printf '%s\n' "$out"
fi

echo "negative samples:"
out=$("$gate" "$tmp/neg" 2>&1)
rc=$?
if [ $rc -eq 0 ] && printf '%s\n' "$out" | grep -q 'no-stubs: PASS'; then
    pass "gate accepts legitimate stub vocabulary"
else
    bad "gate rejected legitimate source"
    printf '%s\n' "$out"
fi

echo "missing input:"
"$gate" "$tmp/does-not-exist" >/dev/null 2>&1
if [ $? -eq 2 ]; then
    pass "gate reports missing input with status 2"
else
    bad "missing input should be status 2"
fi

if [ $fail -eq 0 ]; then
    echo "no-stubs self-test: PASS"
    exit 0
fi
echo "no-stubs self-test: FAIL"
exit 1
