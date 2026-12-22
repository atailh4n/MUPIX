#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
"""Host checks for MUPIX repository and kernel source statistics."""

import json
from pathlib import Path
import subprocess
import sys
import unittest

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import kloc


class SourceLines(unittest.TestCase):
    def test_physical_lines(self):
        text = ('/* comment\n\nend */ int x; // inline\n'
                'puts("https://mupix/*");\n// tail\n  \n/* last */')
        self.assertEqual(kloc.count_lines(text, ".c"),
                         dict(files=1, lines=7, code=2, comments=3, blank=2))
        self.assertEqual(kloc.count_lines("", ".h")["lines"], 0)

    def test_assembly(self):
        gas = "#define N 2\n# comment\naddi a0, a0, 1 # increment\n"
        self.assertEqual(kloc.count_lines(gas, ".S")["code"], 2)
        self.assertEqual(kloc.count_lines('db ";"\n; note\n', ".asm")["comments"], 1)

    def test_scripts_and_config(self):
        for suffix in (".py", ".sh", "Makefile", ".conf"):
            text = '  # comment\n\nURL="https://mupix/#" # inline\n'
            self.assertEqual(kloc.count_lines(text, suffix),
                             dict(files=1, lines=3, code=1, comments=1, blank=1))

    def test_kernel_tree(self):
        paths = kloc.sources(kernel=True)
        self.assertIn(Path("kernel/main.c"), paths)
        self.assertIn(Path("arch/amd64/linker.ld"), paths)
        self.assertIn(Path("kernel/utility/int64_div.c"), paths)
        self.assertIn(Path("libs/virtio/virtio.h"), paths)
        self.assertNotIn(Path("arch/amd64/make.config"), paths)
        self.assertFalse(any(p.parts[0] in ("build", "drivers", "libc", "user", "tests") for p in paths))

    def test_repository(self):
        paths = kloc.sources()
        samples = {
            "kernel": ["kernel/main.c", "kernel/utility/int64_div.c", "arch/amd64/linker.ld"],
            "userspace": ["user/displib/disp_draw.c", "drivers/usb_hid/main.c", "libc/src/heap.c",
                          "libs/libnet/tcp.c", "musl/examples/hello.c"],
            "shared": ["libs/virtio/virtio.h"],
            "tests": ["tests/test_kloc.py", "tests/test_elf.c"],
            "tools": ["scripts/kloc.py", "scripts/run_tests.sh", "musl/build.sh"],
            "build": ["Makefile", "mk/user.mk", "drivers/null/manifest.conf", "profiles/default.mk"],
            "sdk": ["sdk/examples/sample-driver.c"],
        }
        for key, names in samples.items():
            for name in names:
                self.assertIn(Path(name), paths)
                self.assertEqual(kloc.component(Path(name)), key)
        self.assertFalse(any(p.parts[0] in ("build", "docs") or p.suffix in (".md", ".patch", ".pyc")
                             for p in paths))
        groups, components, total = kloc.measure(paths, False)
        self.assertEqual(total["files"], len(paths))
        self.assertEqual(total["lines"], sum(len((kloc.ROOT / p).read_bytes().splitlines())
                                             for p in paths))
        for field, value in total.items():
            self.assertEqual(sum(group[field] for group in groups.values()), value)
            self.assertEqual(sum(group[field] for group in components.values()), value)
        for group in groups.values():
            self.assertEqual(group["lines"], group["code"] + group["comments"] + group["blank"])

    def test_file_filter_outside_repo(self):
        output = subprocess.check_output(
            [sys.executable, str(kloc.ROOT / "scripts/kloc.py"), "--files", "--json",
             "--no-headers", "kernel/syscall"], cwd=kloc.ROOT.parent)
        report = json.loads(output)
        self.assertEqual(report["scope"], "repo")
        self.assertEqual(report["components"], {"kernel": report["total"]})
        files = list((kloc.ROOT / "kernel/syscall").glob("*.c"))
        self.assertEqual(set(report["files"]), {str(p.relative_to(kloc.ROOT)) for p in files})
        self.assertEqual(report["total"]["lines"], sum(len(p.read_bytes().splitlines()) for p in files))


if __name__ == "__main__":
    unittest.main()
