#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
"""MUPIX kaynaklarının bileşen, katman ve dosya bazında satır sayıları."""

import argparse
from collections import Counter, defaultdict
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
NATIVE = {".c", ".h", ".S", ".s", ".asm", ".ld"}
CONFIG = {".mk", ".config", ".cfg", ".conf", ".mupix", ".yml", ".yaml"}
HASH_FORMATS = CONFIG | {".py", ".sh", ".gdb", "Makefile"}
SOURCE_FORMATS = NATIVE | HASH_FORMATS
COMPONENTS = {
    "kernel": "Çekirdek",
    "userspace": "Kullanıcı alanı",
    "shared": "Ortak kaynaklar",
    "tests": "Testler",
    "sdk": "SDK örnekleri",
    "tools": "Araçlar ve betikler",
    "build": "Derleme ve ayarlar",
    "other": "Diğer",
}

# Match literals first so URLs and comment delimiters inside strings survive.
LITERAL = r'"(?:\\.|[^"\\])*"' + "|" + r"'(?:\\.|[^'\\])*'"
C_TOKENS = re.compile(LITERAL + r"|//[^\n]*|/\*.*?(?:\*/|\Z)", re.DOTALL)
NASM_TOKENS = re.compile(LITERAL + r"|;[^\n]*")
ASM_COMMENT = re.compile(r"^\s*#(?!\s*(?:include|define|undef|if\w*|else|elif|endif|error|warning|pragma|line)\b)")


def count_lines(text, suffix):
    """Partition physical lines. Blank takes priority, then code, then comments."""
    source = text.splitlines()
    blank = sum(not line.strip() for line in source)
    if suffix in HASH_FORMATS:
        comments = sum(line.lstrip().startswith("#") for line in source)
        return Counter(files=1, code=len(source) - blank - comments,
                       comments=comments, blank=blank, lines=len(source))

    tokens = NASM_TOKENS if suffix == ".asm" else C_TOKENS

    def strip_comment(match):
        token = match.group()
        if token[0] in "\"'":
            return token
        return " " + "\n" * token.count("\n")

    stripped = tokens.sub(strip_comment, text).splitlines()
    assembly = suffix in (".S", ".s")
    code = sum(1 for line in stripped
               if line.strip() and not (assembly and ASM_COMMENT.match(line)))
    return Counter(files=1, code=code, comments=len(source) - blank - code,
                   blank=blank, lines=len(source))


def component(path):
    top = path.parts[0]
    if path.name == "Makefile" or path.suffix in CONFIG:
        return "build"
    if top in ("kernel", "arch"):
        return "kernel"
    if path.parts[:2] == ("libs", "virtio"):
        return "shared"
    if top in ("user", "drivers", "libc", "libs"):
        return "userspace"
    if top in ("sdk", "tests"):
        return top
    if top in ("tools", "scripts") or path.suffix in (".py", ".sh", ".gdb"):
        return "tools"
    if path.parts[:2] == ("musl", "examples"):
        return "userspace"
    return "other"


def repository_sources():
    build = ROOT / os.getenv("BUILD_DIR", "build")
    for directory, dirs, files in os.walk(ROOT):
        base = Path(directory)
        dirs[:] = [d for d in dirs if d not in ("build", "__pycache__", "docs")
                   and (not d.startswith(".") or d == ".github")
                   and base / d != build and not (base / d).is_symlink()]
        for name in files:
            path = (base / name).relative_to(ROOT)
            if path.parts[0] == ".github" and path.parts[:2] != (".github", "workflows"):
                continue
            if (path.suffix or name) in SOURCE_FORMATS and not (base / name).is_symlink():
                yield path


def sources(arch=None, kernel=False):
    if not arch:
        return {p for p in repository_sources() if not kernel or
                (p.suffix in NATIVE and component(p) in ("kernel", "shared"))}

    # Reuse Make's configuration and Clang's preprocessor. Ignore the parent's
    # jobserver and implicit make options, keeping exported feature toggles.
    env = os.environ.copy()
    for key in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL"):
        env.pop(key, None)
    data = subprocess.check_output(
        ["make", "-s", "--no-print-directory", "ARCH=" + arch, "_loc-deps"],
        cwd=ROOT, env=env, text=True)
    return {Path(name) for name in shlex.split(data.replace("\\\n", " "))
            if name != "loc:" and Path(name).suffix in NATIVE}


def layer(path, focus):
    top = path.parts[0]
    if path.suffix in CONFIG:
        if top in ("arch", "drivers") and len(path.parts) == 3:
            return top + "/*/" + path.name
        return str(path) if top in ("arch", "musl") else str(path.parent)
    if top == "musl" and len(path.parts) == 2:
        return str(path)
    if top in ("arch", "kernel", "libs", "musl") or focus == Path(top):
        if len(path.parts) == 2:
            return top + "/"
        return "/".join(path.parts[:2])
    return top


def measure(paths, by_file, focus=None):
    groups = defaultdict(Counter)
    components = defaultdict(Counter)
    total = Counter()
    for path in sorted(paths):
        counts = count_lines((ROOT / path).read_text(encoding="utf-8"), path.suffix or path.name)
        groups[str(path) if by_file else layer(path, focus)].update(counts)
        components[component(path)].update(counts)
        total.update(counts)
    groups = dict(sorted(groups.items(), key=lambda item: (-item[1]["lines"], item[0])))
    return groups, components, total


def number(value):
    return f"{value:,}".replace(",", ".")


def table(groups, total, heading, color):
    def paint(s, style):
        return f"\033[{style}m{s}\033[0m" if color else s

    def row(label, counts):
        part = 100 * counts["lines"] / max(1, total["lines"])
        if label == "kernel/":
            label = "kernel/ (kök)"
        return [label, *(number(counts[k]) for k in ("files", "code", "comments", "blank", "lines")),
                f"%{part:.1f}".replace(".", ",")]

    header = [heading, "Dosya", "Kod", "Yorum", "Boş", "Satır", "Pay"]
    rows = [header, *(row(name, stats) for name, stats in groups.items()), row("TOPLAM", total)]
    width = shutil.get_terminal_size((100, 24)).columns
    columns = list(range(len(header)))
    if heading == "Dosya":
        columns.remove(1)
    widths = [max(map(len, col)) for col in zip(*rows)]

    def size():
        return sum(widths[i] for i in columns) + 2 * len(columns) + 2

    for optional in (6, 1, 4, 3):
        if size() > width and optional in columns:
            columns.remove(optional)
    bar_width = min(18, width - size() - 2)
    bars = bar_width >= 8
    span = size() - 2 + (bar_width + 2 if bars else 0)
    counts = list(groups.values())
    peak = max(1, max(c["lines"] for c in counts))

    def rule(left, right):
        print(paint(left + "─" * span + right, "36"))

    rule("┌", "┐")
    for index, cells in enumerate(rows):
        last = index == len(rows) - 1
        if index == 1 or last:
            rule("├", "┤")
        values = [cells[i].ljust(widths[i]) if i == 0 else cells[i].rjust(widths[i])
                  for i in columns]
        if bars:
            if index == 0:
                bar = "Ölçek"
            elif last:
                bar = ""
            else:
                units = round(8 * bar_width * counts[index - 1]["lines"] / peak)
                full, part = divmod(units, 8)
                bar = "█" * full + (" ▏▎▍▌▋▊▉"[part] if part else "")
            values.append(paint(bar.ljust(bar_width), "36") if index else bar.ljust(bar_width))
        line = "  ".join(values)
        if index == 0 or last:
            line = paint(line, "1;92" if last else "1")
        print(paint("│", "36") + " " + line + " " + paint("│", "36"))
    rule("└", "┘")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("path", nargs="?", type=Path, help="proje içindeki dizin veya dosya")
    parser.add_argument("--kernel", action="store_true", help="ortak kod dahil çekirdek kaynakları")
    parser.add_argument("--arch", choices=("i386", "amd64", "riscv64"),
                        help="yalnızca bu mimarinin kernel hedefinde seçilen dosyalar")
    parser.add_argument("--files", action="store_true", help="her dosyayı ayrı göster")
    parser.add_argument("--no-headers", action="store_true", help=".h dosyalarını dışarıda bırak")
    parser.add_argument("--json", action="store_true", help="JSON çıktısı ver")
    args = parser.parse_args()
    try:
        paths = sources(args.arch, args.kernel)
        if args.path:
            paths = {p for p in paths if args.path == p or args.path in p.parents}
        if args.no_headers:
            paths = {path for path in paths if path.suffix != ".h"}
        if not paths:
            parser.error("Seçilen kapsamda kaynak dosyası bulunamadı.")
        groups, components, total = measure(paths, args.files, args.path)
    except (OSError, UnicodeError, subprocess.CalledProcessError) as error:
        parser.error(str(error))

    kernel = bool(args.arch or args.kernel)
    if args.json:
        print(json.dumps({"arch": args.arch or "all", "headers": not args.no_headers,
                          "scope": "kernel" if kernel else "repo", "components": components,
                          "total": total, "files" if args.files else "layers": groups},
                         ensure_ascii=False, indent=2))
    else:
        title = "Çekirdek (ortak kod dahil)" if kernel else "Proje kaynakları"
        if args.arch:
            title += "  ·  " + args.arch
        if args.path:
            title += "  ·  " + str(args.path)
        title += "  ·  " + ("Başlıklar hariç" if args.no_headers else "Başlıklar dahil")
        color = sys.stdout.isatty() and "NO_COLOR" not in os.environ and os.getenv("TERM") != "dumb"
        print("MUPIX  ·  " + title)
        print(number(total["lines"]) + " satır  ·  " + number(total["code"]) +
              " kod  ·  " + number(total["files"]) + " dosya")
        table(groups, total, "Dosya" if args.files else "Katman", color)
        if not kernel and len(components) > 1:
            summary = {name: components[key] for key, name in COMPONENTS.items() if key in components}
            table(summary, total, "Bileşen", color)


if __name__ == "__main__":
    try:
        main()
    except BrokenPipeError:
        sys.stdout.close()
