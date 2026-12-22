#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
#
# abi-doc-sync.sh - the ABI sources and sdk/ABI.md must agree.
#
# Checks:
#   1. sdk/VERSION equals the "ABI version" line of sdk/ABI.md.
#   2. every SYS_* constant in kernel/include/kernel/syscall.h has a row
#      (single number or range) in the ABI syscall table,
#   3. every SYS_* constant has an entry in the dispatch table,
#   4. the dispatch table size assertion, the ABI table prose count and the
#      highest SYS_* number agree,
#   5. no ABI table row names a number the kernel does not define.
#
# Run by scripts/run_tests.sh (and therefore by CI's make test).

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root" || exit 1

exec python3 - <<'PY'
import re
import sys


def fail(msg):
    print("abi-doc-sync: " + msg, file=sys.stderr)
    sys.exit(1)


try:
    version = open("sdk/VERSION", encoding="ascii").read().strip()
except OSError:
    fail("cannot read sdk/VERSION")

abi = open("sdk/ABI.md", encoding="utf-8").read()
versions = re.findall(r"\*\*ABI version:\s*([0-9][0-9.]*)\*\*", abi)
if not versions:
    fail("sdk/ABI.md has no '**ABI version: X**' line")
if len(set(versions)) != 1:
    fail("sdk/ABI.md declares several ABI versions: %r" % (versions,))
if versions[0] != version:
    fail("sdk/VERSION is %s but sdk/ABI.md says %s" % (version, versions[0]))

src = open("kernel/include/kernel/syscall.h", encoding="utf-8").read()
defines = {}
for name, num in re.findall(r"^#define\s+(SYS_[A-Z0-9_]+)\s+(\d+)\s*$",
                           src, re.M):
    num = int(num)
    if name in defines and defines[name] != num:
        fail("%s is defined twice with different numbers" % name)
    defines[name] = num

if not defines:
    fail("no SYS_* constants found")

nums = sorted(set(defines.values()))
if nums[0] != 0:
    fail("SYS_INVALID must be 0")
dups = [n for n in nums if list(defines.values()).count(n) > 1]
if dups:
    fail("syscall number(s) used twice: %r" % dups)
highest = nums[-1]

documented = set()
for line in abi.splitlines():
    m = re.match(r"^\|\s*(\d+)(?:\s*[\u2013-]\s*(\d+))?\s*\|", line)
    if not m:
        continue
    lo = int(m.group(1))
    hi = int(m.group(2)) if m.group(2) else lo
    documented.update(range(lo, hi + 1))

# Number 0 is reserved and described in prose, not as a table row.
missing = [n for n in nums if n != 0 and n not in documented]
if missing:
    fail("SYS numbers missing from the sdk/ABI.md table: %r" % missing)

phantom = sorted(n for n in documented if n > highest)
if phantom:
    fail("sdk/ABI.md documents numbers above the highest SYS_*: %r" % phantom)

dispatch = open("kernel/syscall/syscall.c", encoding="utf-8").read()
for name, num in sorted(defines.items(), key=lambda kv: kv[1]):
    if name == "SYS_INVALID":
        continue
    if ("[%s]" % name) not in dispatch:
        fail("no dispatch entry for %s (%d)" % (name, num))

m = re.search(r"NUM_SYSCALLS\s*==\s*(\d+)", dispatch)
if not m:
    fail("kernel/syscall/syscall.c has no NUM_SYSCALLS assertion")
slots = int(m.group(1))
if slots != highest + 1:
    fail("dispatch asserts %d slots but the highest SYS_* is %d"
         % (slots, highest))

m = re.search(r"table has\s+(\d+)\s+slots", abi)
if not m:
    fail("sdk/ABI.md does not state the syscall table size")
if int(m.group(1)) != slots:
    fail("sdk/ABI.md says %s slots, the kernel has %d"
         % (m.group(1), slots))

print("abi-doc-sync: PASS (ABI %s, %d slots, %d SYS_* constants)"
      % (version, slots, len(defines)))
PY
