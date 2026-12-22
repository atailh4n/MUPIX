#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
#
# Self-test for scripts/no-uid0.sh (Auth-A A0).
#
# The gate must flag every comparison of a uid against the literal zero and
# nothing else: in particular a comparison between two credential fields
# (c->uid == o->owner_uid) is legitimate DAC, not a root check, and an
# assignment/initializer (inode->uid = 0) is not a check at all.

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
gate="$root/scripts/no-uid0.sh"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/no-uid0.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

fail=0

pass() { echo "  PASS: $1"; }
bad() { echo "  FAIL: $1"; fail=1; }

mkdir -p "$tmp/pos" "$tmp/neg"

# Every line below is a zero check and must be reported (one hit per line).
cat > "$tmp/pos/sample.c" <<'EOF'
if (task->proc->uid == 0) return 1;
if (0 == p->euid) return 1;
if (!cred->suid) return 1;
if (getuid() == 0) return 1;
if (geteuid() != 0) return 1;
if (uid == 0) return 1;
if (!uid) return 1;
if (proc->cred->euid >= 0u) return 1;
if (0u != getuid()) return 1;
EOF
positive_lines=9

# None of these is a uid-vs-zero comparison.
cat > "$tmp/neg/sample.c" <<'EOF'
if (c->uid == o->owner_uid) return 1;
if (inode->gid == cred->egid) return 1;
if (uid == other_uid) return 1;
if (p->uid == q->uid) return 1;
inode->uid = 0;
p->uid = 0;
if (count == 0) return 1;
if (p->gid == 0) return 1; /* the gate is uid-only by plan */
if (p->owner_uid == 0) return 1;
if (cred->cap_effective == 0) return 1;
if (uid_mask == 0) return 1;
if (getuid() == other) return 1;
if (p->guid == 0) return 1;
EOF

echo "no-uid0 gate self-test"
echo "======================"

echo "positive samples:"
out=$("$gate" "$tmp/pos" 2>&1)
rc=$?
if [ $rc -eq 0 ]; then
    bad "gate accepted a directory full of zero checks"
else
    pass "gate rejects zero checks"
fi
hits=$(printf '%s\n' "$out" | grep -c 'sample\.c:')
if [ "$hits" -eq "$positive_lines" ]; then
    pass "all $positive_lines zero checks reported ($hits)"
else
    bad "expected $positive_lines reported zero checks, got $hits"
    printf '%s\n' "$out"
fi

echo "negative samples:"
out=$("$gate" "$tmp/neg" 2>&1)
rc=$?
if [ $rc -eq 0 ] && printf '%s\n' "$out" | grep -q 'no-uid0: PASS'; then
    pass "gate accepts cred-field comparisons and assignments"
else
    bad "gate rejected a legitimate sample"
    printf '%s\n' "$out"
fi

echo "missing input:"
"$gate" "$tmp/does-not-exist" >/dev/null 2>&1
rc=$?
if [ $rc -eq 2 ]; then
    pass "gate reports missing input with status 2"
else
    bad "expected status 2 for missing input, got $rc"
fi

if [ $fail -ne 0 ]; then
    echo "no-uid0 self-test: FAIL"
    exit 1
fi
echo "no-uid0 self-test: PASS"
