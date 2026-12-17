#!/usr/bin/env python3
"""format_check.py - style check a MUPIX patch before sending it.

Checks the lines a patch ADDS (lines starting with '+' but not the
'+++' header) and the commit message of a git-format-patch file.

  ERROR    trailing whitespace
  WARNING  line longer than 80 characters
  WARNING  indentation that does not match the C style of this repo
           (C sources use 4 spaces, never tabs)
  ERROR    empty commit message (no Subject)
  ERROR    missing Signed-off-by: in the commit message

Exit status is 1 if there was any ERROR, otherwise 0.

Usage:
    scripts/format_check.py <patch-file>
"""

import re
import sys

MAX_LEN = 80
INDENT_WIDTH = 4  # the C style of this repository


def is_c_source(path):
    return path.endswith((".c", ".h"))


def check_patch(path):
    errors = 0
    warnings = 0

    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            lines = f.read().splitlines()
    except OSError as e:
        print(f"format_check: cannot read {path}: {e}", file=sys.stderr)
        return 2

    # ---- commit message -------------------------------------------------
    # In a format-patch file the message is the part between the
    # "Subject:" header and the "---" separator (or the first diff).
    subject_idx = next((i for i, l in enumerate(lines)
                        if l.startswith("Subject:")), None)
    is_format_patch = subject_idx is not None or any(
        l.startswith("From ") for l in lines[:3])

    if is_format_patch:
        if subject_idx is None:
            print("ERROR: no Subject line in the patch")
            errors += 1
            message = []
        else:
            start = subject_idx + 1
            end = next((i for i in range(start, len(lines))
                        if lines[i].startswith("---") or
                        lines[i].startswith("diff --git")), len(lines))
            message = lines[start:end]
            subject = lines[subject_idx][len("Subject:"):].strip()
            if not subject:
                print("ERROR: empty commit subject")
                errors += 1
            if not any(l.strip() for l in message):
                print("WARNING: empty commit message body")
                warnings += 1

        if not any(l.strip().lower().startswith("signed-off-by:")
                   for l in message):
            print("ERROR: missing Signed-off-by: in the commit message")
            errors += 1
    else:
        print("note: not a format-patch file, skipping the commit message "
              "checks")

    # ---- added lines ----------------------------------------------------
    current = "(unknown file)"
    in_hunk = False

    for lineno, line in enumerate(lines, 1):
        if line.startswith("diff --git "):
            m = re.search(r" b/(\S+)$", line)
            current = m.group(1) if m else current
            in_hunk = False
            continue
        if line.startswith("+++ "):
            target = line[4:].strip()
            if target.startswith("b/"):
                current = target[2:]
            in_hunk = True
            continue
        if line.startswith("--- ") or line.startswith("@@"):
            in_hunk = line.startswith("@@")
            continue
        if not in_hunk or not line.startswith("+") or line.startswith("+++"):
            continue

        content = line[1:]
        where = f"{current}:{lineno}"

        if content != content.rstrip():
            print(f"ERROR: {where}: trailing whitespace")
            errors += 1

        if len(content) > MAX_LEN:
            print(f"WARNING: {where}: {len(content)} characters "
                  f"(max {MAX_LEN})")
            warnings += 1

        if is_c_source(current) and content.startswith("\t"):
            print(f"WARNING: {where}: tab indentation "
                  f"(C sources use {INDENT_WIDTH} spaces)")
            warnings += 1

    print()
    print(f"{path}: {errors} error(s), {warnings} warning(s)")
    return 1 if errors else 0


def main():
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <patch-file>", file=sys.stderr)
        return 2
    return check_patch(sys.argv[1])


if __name__ == "__main__":
    sys.exit(main())
