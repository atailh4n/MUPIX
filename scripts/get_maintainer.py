#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
"""get_maintainer.py - who to send a MUPIX patch to.

Parses the MAINTAINERS file at the repository root (Linux kernel
format) and prints the people and lists responsible for the files a
patch or a file touches.

Usage:
    get_maintainer.py --patch <file.patch>
    get_maintainer.py --file <path> [--file <path> ...]
    get_maintainer.py [--to] [--cc] ...

Options:
    --to   print only M: entries (maintainers)
    --cc   print only R: and L: entries (reviewers and lists)
    -q     quiet: no "no match" note on stderr

Without --to/--cc every unique address is printed, sorted, one per line.

Matching follows the Linux conventions: an F: pattern is matched with
fnmatch against the file path; a pattern ending in "/" matches by
directory prefix (so "F: kernel/mm/" covers kernel/mm/sched.c).  A patch
is scanned for its "diff --git a/X b/Y" paths (renames match both
sides).  When nothing matches, the top-level MUPIX KERNEL section is
used.
"""

import argparse
import fnmatch
import os
import re
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MAINTAINERS = os.path.join(REPO_ROOT, "MAINTAINERS")

# Roles that are people vs. lists / reviewers, following the Linux tool.
TO_ROLES = {"M"}
CC_ROLES = {"R", "L"}


def parse_maintainers(path):
    """Return a list of sections: {'name', 'roles': {tag: [values]},
    'files': [patterns], 'status'}.

    A section is a blank-line separated block: its first plain line is
    the subsystem name, the rest are M:/R:/L:/S:/F: tags (a tag may
    repeat, e.g. several M: or F: lines).
    """
    sections = []
    block = []

    def flush():
        nonlocal block
        if not block:
            return
        sec = {"name": None, "roles": {}, "files": [], "status": None}
        names = []
        for tag, value in block:
            if tag is None:
                names.append(value)
            elif tag == "F":
                sec["files"].append(value)
            elif tag in ("M", "R", "L"):
                sec["roles"].setdefault(tag, []).append(value)
            elif tag == "S":
                sec["status"] = value
        sec["name"] = names[0] if names else "(unnamed)"
        sections.append(sec)
        block = []

    with open(path, encoding="utf-8") as f:
        for lineno, raw in enumerate(f, 1):
            line = raw.rstrip("\n")
            if not line.strip():
                flush()
                continue
            if line.startswith("#"):
                continue
            m = re.match(r"^([A-Z]):\s*(.*)$", line)
            if m:
                block.append((m.group(1), m.group(2).strip()))
            elif block and any(t is not None for t, _ in block):
                # Description line after tags: unusual, keep it as text.
                block.append((None, line.strip()))
            else:
                block.append((None, line.strip()))

    flush()
    return sections


def address(value):
    """'Name <mail>' -> 'mail'.

    A bare address ('Name mail@host' without angle brackets) is still
    understood: the first mail-looking token wins.  A list name with no
    address is returned unchanged.
    """
    m = re.search(r"<([^>]+)>", value)
    if m:
        return m.group(1).strip()
    m = re.search(r"\S+@\S+", value)
    return m.group(0).strip() if m else value.strip()


def match(patterns, path):
    while path.startswith("./"):
        path = path[2:]
    for pat in patterns:
        pat = pat.strip()
        if pat.endswith("/"):
            if path == pat[:-1] or path.startswith(pat):
                return True
        elif fnmatch.fnmatch(path, pat) or path == pat:
            return True
    return False


def paths_from_patch(patch):
    """Paths touched by a patch file, or by stdin when @patch is '-'."""
    paths = []
    seen = set()
    if patch == "-":
        f = sys.stdin
        close = False
    else:
        f = open(patch, encoding="utf-8", errors="replace")
        close = True
    try:
        for line in f:
            m = re.match(r"^diff --git a/(\S+) b/(\S+)$", line.rstrip("\n"))
            if not m:
                continue
            for p in (m.group(1), m.group(2)):
                if p not in seen:
                    seen.add(p)
                    paths.append(p)
    finally:
        if close:
            f.close()
    return paths


def main():
    ap = argparse.ArgumentParser(description="Who to send a MUPIX patch to")
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--patch", metavar="FILE",
                     help="a git patch file ('-' reads stdin, as "
                          "git send-email invokes --to-cmd/--cc-cmd)")
    src.add_argument("--file", metavar="PATH", action="append",
                     help="a repository path (repeatable)")
    ap.add_argument("--to", action="store_true",
                    help="print only maintainers (M:)")
    ap.add_argument("--cc", action="store_true",
                    help="print only reviewers and lists (R:, L:)")
    ap.add_argument("-q", "--quiet", action="store_true",
                    help="no note when nothing matches")
    args = ap.parse_args()

    if args.to and args.cc:
        ap.error("--to and --cc are mutually exclusive")

    if not os.path.exists(MAINTAINERS):
        print(f"get_maintainer: {MAINTAINERS} not found", file=sys.stderr)
        return 2

    sections = parse_maintainers(MAINTAINERS)

    paths = paths_from_patch(args.patch) if args.patch else args.file
    if not paths:
        print(f"get_maintainer: no paths found in {args.patch}", file=sys.stderr)
        return 2

    matched = []
    for path in paths:
        hit = [s for s in sections if match(s["files"], path)]
        if hit:
            matched.extend(hit)
        elif not args.quiet:
            print(f"get_maintainer: no maintainer for {path}", file=sys.stderr)

    if not matched:
        # Fall back to the top-level entry (Linux prints a warning too).
        matched = sections[:1]
        if not args.quiet and sections:
            print("get_maintainer: falling back to the top-level entry",
                  file=sys.stderr)

    roles = (TO_ROLES if args.to else CC_ROLES if args.cc else
             TO_ROLES | CC_ROLES)

    out = set()
    for sec in matched:
        for tag, values in sec["roles"].items():
            if tag in roles:
                for v in values:
                    out.add(address(v))

    for addr in sorted(out):
        print(addr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
