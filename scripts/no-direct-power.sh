#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
#
# no-direct-power.sh - power management goes through the PID 1 coordinator.
#
# Plan 0.10-03 §3.8/§5: powerctl only sends SVC_OP_POWER.  It must not call
# shutdown()/reboot(), stop or start services, unbind drivers or signal
# processes.  The same rule holds for every other userspace program except
# init: SYS_SHUTDOWN/SYS_REBOOT are reached only by the coordinator.
#
# The check strips comments and string literals first, so documentation
# that names the forbidden calls does not fail the gate.
#
# Usage: scripts/no-direct-power.sh

set -u

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root" || exit 1

python3 - <<'PY'
import re
import sys
from pathlib import Path

root = Path(".")

def strip(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    text = re.sub(r'"(?:\\.|[^"\\])*"', '""', text)
    return text

def check(path, forbidden):
    src = strip(path.read_text())
    bad = []
    for pat, why in forbidden:
        for m in re.finditer(pat, src):
            line = src.count("\n", 0, m.start()) + 1
            bad.append(f"{path}:{line}: {why}: {m.group(0)}")
    return bad

bad = []

# 1. powerctl is a thin client.
powerctl = Path("user/powerctl/powerctl.c")
if not powerctl.exists():
    sys.exit("no-direct-power: missing user/powerctl/powerctl.c")
bad += check(powerctl, [
    (r"\bshutdown\s*\(", "powerctl must not call shutdown()"),
    (r"\breboot\s*\(", "powerctl must not call reboot()"),
    (r"\bsyscall\s*\(", "powerctl must not issue raw syscalls"),
    (r"\bSVC_OP_(START|STOP|RESTART|SPAWN_DRV|STOP_DRV)\b",
     "powerctl must not drive service lifecycle"),
    (r"\bDRV_OP_(UNBIND|REBIND|RESCAN)\b",
     "powerctl must not drive driver lifecycle"),
    (r"\bkill\s*\(", "powerctl must not signal processes"),
])

# 2. Only init calls the power syscalls in userspace.
for path in sorted(Path("user").rglob("*.c")):
    if path.parts[:2] == ("user", "init"):
        continue
    bad += check(path, [
        (r"(?<![A-Za-z0-9_])(shutdown|reboot)\s*\(\s*\)",
         "power syscall outside init"),
    ])

if bad:
    print("no-direct-power: forbidden direct power control:")
    for line in bad:
        print(line)
    print("no-direct-power: FAIL")
    sys.exit(1)
print("no-direct-power: PASS")
PY
