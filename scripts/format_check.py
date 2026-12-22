#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
"""format_check.py - style check a MUPIX patch before sending it.

Checks the lines a patch ADDS (lines starting with '+' but not the
'+++' header), the files it creates and its commit message.

  ERROR    trailing whitespace
  WARNING  line longer than 80 characters
  WARNING  tab indentation in a C source (the tree uses 4 spaces)
  WARNING  a brace on the same line as a function signature (Allman)
  ERROR    a new source/build file without an SPDX-License-Identifier
           in its first 5 lines
  WARNING  a new .c file without a top-of-file documentation block
           after its includes
  WARNING  a new public (non-static) function without a preceding
           comment
  WARNING  a patch that removes a documentation block without adding a
           replacement
  ERROR    empty commit subject
  ERROR    missing Signed-off-by: in the commit message

Exit status is 1 if there was any ERROR, otherwise 0.

Usage:
    scripts/format_check.py <patch-file>
"""

import re
import sys

MAX_LEN = 80
INDENT_WIDTH = 4  # the C style of this repository

# Files that must carry an SPDX identifier when they are created.
SPDX_SUFFIXES = (".c", ".h", ".S", ".ld", ".py", ".sh", ".mk")
SPDX_NAMES = ("Makefile", "make.config")

# Embedded public-domain data (Daniel Hepper's font8x8) keeps its own
# provenance note and deliberately carries no project license header.
PUBLIC_DOMAIN_NAMES = ("font8x8.c", "font8x8.h")


def eligible_for_spdx(path):
    base = path.rsplit("/", 1)[-1]
    if base in PUBLIC_DOMAIN_NAMES:
        return False
    return path.endswith(SPDX_SUFFIXES) or base in SPDX_NAMES


def is_c_source(path):
    return path.endswith((".c", ".h"))


class PatchFile:
    def __init__(self, path):
        self.path = path
        self.is_new = False
        self.added = []    # (patch line number, text without the leading +)
        self.removed = []  # (patch line number, text without the leading -)


def parse_patch(lines):
    files = []
    current = None

    for lineno, line in enumerate(lines, 1):
        if line.startswith("diff --git "):
            m = re.search(r" b/(\S+)$", line)
            current = PatchFile(m.group(1) if m else "(unknown)")
            files.append(current)
            continue
        if current is None:
            continue
        if line.startswith("new file mode"):
            current.is_new = True
            continue
        if line.startswith("--- "):
            if line[4:].strip() == "/dev/null":
                current.is_new = True
            continue
        if line.startswith("+++ ") or line.startswith("@@"):
            continue
        if line.startswith("+"):
            current.added.append((lineno, line[1:]))
        elif line.startswith("-"):
            current.removed.append((lineno, line[1:]))
    return files


# ---------------------------------------------------------------------------
# Documentation helpers
# ---------------------------------------------------------------------------

FUNC_KEYWORDS = ("if", "for", "while", "switch", "return", "else", "do",
                 "sizeof")


def is_comment_line(text):
    t = text.strip()
    return (t.startswith("/*") or t.startswith("*") or t.startswith("//") or
            t.endswith("*/"))


def added_comment_lines(f):
    return sum(1 for _, t in f.added if is_comment_line(t))


def removed_comment_lines(f):
    count = 0
    for _, t in f.removed:
        s = t.strip()
        if s.startswith(("/*", "*", "//")) or s.endswith("*/"):
            count += 1
    return count


def has_doc_block_after_includes(f):
    """A comment block between the includes and the first definition."""
    added = [t for _, t in f.added]
    last_include = -1
    for i, t in enumerate(added):
        if t.startswith("#include"):
            last_include = i
    for t in added[last_include + 1:]:
        stripped = t.strip()
        if stripped.startswith(("/*", "//")):
            return True
        # Stop at the first real code after the includes.
        if stripped and not stripped.startswith("*") and \
                not stripped.endswith("*/"):
            return False
    return False


def is_trivial_c_file(f):
    """Small stubs (a few lines, or just an empty main) need no doc block."""
    code = [t for _, t in f.added if t.strip()]
    return len(code) < 12


def function_signatures(f):
    """Yield (lineno, text) for added non-static function definitions."""
    added = f.added
    for i, (lineno, text) in enumerate(added):
        if not text or text[0].isspace():
            continue
        if text.lstrip().startswith(("static", "#", "/*", "*", "//")):
            continue
        m = re.match(r"^[A-Za-z_][\w \t\*]*\b(\w+)\s*\(.*\)\s*$", text)
        if not m:
            continue
        name = m.group(1)
        if name in FUNC_KEYWORDS:
            continue
        # Allman style: the opening brace is on the next line.
        if i + 1 < len(added) and added[i + 1][1].strip() == "{":
            yield lineno, text


def has_preceding_comment(f, lineno):
    preceding = [t for l, t in f.added if l < lineno][-3:]
    return any(is_comment_line(t) for t in preceding)


# ---------------------------------------------------------------------------
# Main check
# ---------------------------------------------------------------------------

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
            if not lines[subject_idx][len("Subject:"):].strip():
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

    # ---- per-file checks ------------------------------------------------
    for f in parse_patch(lines):
        name = f.path

        # 1. Style of every added line.
        for lineno, text in f.added:
            where = f"{name}:{lineno}"

            if text != text.rstrip():
                print(f"ERROR: {where}: trailing whitespace")
                errors += 1
            if len(text) > MAX_LEN:
                print(f"WARNING: {where}: {len(text)} characters "
                      f"(max {MAX_LEN})")
                warnings += 1
            if is_c_source(name) and text.startswith("\t"):
                print(f"WARNING: {where}: tab indentation "
                      f"(C sources use {INDENT_WIDTH} spaces)")
                warnings += 1
            if (is_c_source(name) and not text[:1].isspace() and
                    re.search(r"\)\s*\{$", text) and
                    not text.lstrip().startswith(("#", "}", "/*", "*"))):
                print(f"WARNING: {where}: brace on the same line "
                      f"(Allman style puts it on its own line)")
                warnings += 1

        # 2. SPDX on newly created files.
        if f.is_new and eligible_for_spdx(name):
            head = [t for _, t in f.added[:5]]
            if not any("SPDX-License-Identifier:" in t for t in head):
                print(f"ERROR: {name}: new file without an "
                      f"SPDX-License-Identifier in its first 5 lines")
                errors += 1

        # 3. Documentation of a new C file.
        if f.is_new and name.endswith(".c") and not is_trivial_c_file(f):
            if not has_doc_block_after_includes(f):
                print(f"WARNING: {name}: new C file without a top-of-file "
                      f"documentation block after its includes")
                warnings += 1

        # 4. Public functions need a comment.
        if name.endswith(".c"):
            for lineno, text in function_signatures(f):
                if not has_preceding_comment(f, lineno):
                    print(f"WARNING: {name}:{lineno}: public function "
                          f"without a preceding comment")
                    warnings += 1

        # 5. Do not silently strip documentation.
        if removed_comment_lines(f) >= 3 and added_comment_lines(f) == 0:
            print(f"WARNING: {name}: removes documentation comment lines "
                  f"without adding a replacement")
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
