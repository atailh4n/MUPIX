#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
#
# no-uid0.sh - fail when a uid is compared against the literal zero.
#
# The Auth-A security model has no "root" special case: privileges come
# from capabilities, ownership and ACLs, never from a uid being 0.  This
# gate finds the remaining zero comparisons so the A7 cleanup can close
# every one of them.  There is no allowlist: the same rule applies to
# cred.c and security.c.
#
# It flags ONLY comparisons against zero:
#
#     p->uid == 0        0 == p->euid       !task->proc->uid
#     getuid() == 0      0 != geteuid()     uid >= 0
#
# It does NOT flag a comparison between two credential fields, e.g.
#
#     c->uid == o->owner_uid
#     inode->gid == cred->egid
#
# and it does not flag assignments/initializers (inode->uid = 0).
#
# Usage: scripts/no-uid0.sh [dir-or-file ...]
#        (default: kernel user libc)
#
# The self-test is tests/test_no_uid0.sh (positive and negative samples).

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root" || exit 1

targets=("$@")
if [ ${#targets[@]} -eq 0 ]; then
    targets=(kernel user libc)
fi

files=()
while IFS= read -r f; do
    files+=("$f")
done < <(find "${targets[@]}" -type f \
             \( -name '*.c' -o -name '*.h' -o -name '*.S' -o -name '*.s' \) \
             2>/dev/null | sort)

if [ ${#files[@]} -eq 0 ]; then
    echo "no-uid0: no source files under: ${targets[*]}" >&2
    exit 2
fi

# A zero literal is all decimal digits that are 0, optionally with a C
# integer suffix (0, 00, 0u, 0UL).  Anything else (0x10, 010, 0.5) is not
# zero.
program='
function is_zero(tok,   t) {
    t = tok
    sub(/[uUlL]+$/, "", t)
    if (t == "")
        return 0
    return t ~ /^0+$/
}

# The matched comparison ends with a numeric token: is that token zero?
function numeric_tail_is_zero(m,   tail) {
    tail = m
    sub(/[0-9][0-9A-Za-z_.]*$/, "", tail)
    return is_zero(substr(m, length(tail) + 1))
}

# The matched comparison starts with a numeric token: is that token zero?
function numeric_head_is_zero(m,   head) {
    if (!match(m, /^[^0-9]*[0-9][0-9A-Za-z_.]*/))
        return 0
    head = substr(m, RSTART, RLENGTH)
    sub(/^[^0-9]+/, "", head)
    return is_zero(head)
}

function report(why) {
    printf "%s:%d: %s: %s\n", FILENAME, FNR, why, $0
    found = 1
}

{
    # Normalize spacing so the patterns only have to reason about tokens.
    n = $0
    gsub(/[ \t]/, "", n)

    # 1. uid expression on the left: p->uid == 0, uid != 0, getuid() == 0 ...
    #    The operator is a comparison (==, !=, <=, >=, <, >); a lone '='
    #    is an assignment and is not a check.
    if (match(n, /(^|[^0-9A-Za-z_])((e|s)?uid|[A-Za-z_][A-Za-z0-9_]*((->|\.)[A-Za-z_][A-Za-z0-9_]*)*(->|\.)(e|s)?uid|get(e)?uid\(\))(==|!=|<=|>=|<|>)[0-9][0-9A-Za-z_.]*/)) {
        m = substr(n, RSTART, RLENGTH)
        if (numeric_tail_is_zero(m)) {
            report("uid compared with zero")
            next
        }
    }

    # 2. zero on the left: 0 == p->euid, 0u != uid ...
    if (match(n, /(^|[^0-9A-Za-z_.])[0-9][0-9A-Za-z_.]*(==|!=|<=|>=|<|>)((e|s)?uid|[A-Za-z_][A-Za-z0-9_]*((->|\.)[A-Za-z_][A-Za-z0-9_]*)*(->|\.)(e|s)?uid|get(e)?uid\(\))/)) {
        m = substr(n, RSTART, RLENGTH)
        if (numeric_head_is_zero(m)) {
            report("zero compared with uid")
            next
        }
    }

    # 3. logical negation: !uid, !p->euid, !getuid()
    if (match(n, /!(get(e)?uid\(\)|(e|s)?uid([^0-9A-Za-z_]|$)|[A-Za-z_][A-Za-z0-9_]*((->|\.)[A-Za-z_][A-Za-z0-9_]*)*(->|\.)(e|s)?uid([^0-9A-Za-z_]|$))/)) {
        report("negated uid")
        next
    }
}

END {
    exit found ? 1 : 0
}
'

out=$(awk "$program" "${files[@]}")
rc=$?

if [ $rc -ne 0 ]; then
    echo "no-uid0: uid compared against zero (privileges must not come from uid 0):"
    echo "$out"
    echo "no-uid0: FAIL"
    exit 1
fi

echo "no-uid0: PASS"
