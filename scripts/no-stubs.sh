#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
#
# no-stubs.sh - fail when a source file still carries a stub marker.
#
# A released tree has no TODO/FIXME/XXX/HACK markers and no "not implemented
# yet" placeholder: unfinished work is either done or tracked outside the
# sources.  There is no allowlist.
#
# Usage: scripts/no-stubs.sh [dir-or-file ...]
#        (default: kernel user libc libs drivers arch)
#
# The self-test is tests/test_no_stubs.sh.

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root" || exit 1

targets=("$@")
if [ ${#targets[@]} -eq 0 ]; then
    targets=(kernel user libc libs drivers arch)
fi

files=()
while IFS= read -r f; do
    files+=("$f")
done < <(find "${targets[@]}" -type f \
             \( -name '*.c' -o -name '*.h' -o -name '*.S' -o -name '*.s' \) \
             2>/dev/null | sort)

if [ ${#files[@]} -eq 0 ]; then
    echo "no-stubs: no source files under: ${targets[*]}" >&2
    exit 2
fi

hits=$(grep -nHE '\b(TODO|FIXME|XXX|HACK)\b|not implemented yet|not yet implemented' \
           "${files[@]}" 2>/dev/null)

if [ -n "$hits" ]; then
    echo "no-stubs: unfinished-work markers in the sources:"
    echo "$hits"
    echo "no-stubs: FAIL"
    exit 1
fi

echo "no-stubs: PASS"
