#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
"""Boot the display terminal and prove the input paths reach the shell.

The session runs on dispsrv's display terminal (virtio-gpu, no visible
window) while dispsrv mirrors the terminal text to the serial console.  The
test drives the shell over that serial mirror, then injects keystrokes
through the QEMU monitor (sendkey), which is the display input path, and
finally checks that kbdctl's live layout switch reaches that same path.

Usage:
    test_display_term.py <qemu> <kernel> <initrd> [qemu accel args...]
"""

import os
import re
import select
import socket
import subprocess
import sys
import tempfile
import time


def die(msg):
    sys.stderr.write("test_display_term: %s\n" % msg)
    sys.exit(1)


class VM:
    def __init__(self, qemu, kernel, initrd, extra):
        self.dir = tempfile.mkdtemp(prefix="display-term-", dir="/tmp/opencode"
                                   if os.path.isdir("/tmp/opencode") else None)
        self.mon_path = os.path.join(self.dir, "monitor.sock")
        cmd = [qemu] + list(extra) + [
            "-kernel", kernel,
            "-initrd", initrd,
            "-display", "none",
            "-device", "virtio-gpu-pci",
            "-serial", "stdio",
            "-monitor", "unix:%s,server=on,wait=off" % self.mon_path,
            "-no-reboot",
        ]
        self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE,
                                    stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT)
        self.buf = bytearray()
        self.mon = None

    def read_until(self, marker, timeout=60):
        deadline = time.monotonic() + timeout
        while marker not in self.buf:
            wait = deadline - time.monotonic()
            if wait <= 0:
                die("timed out waiting for %r; last output:\n%s"
                    % (marker, bytes(self.buf[-1500:]).decode("latin-1")))
            ready = select.select([self.proc.stdout], [], [], wait)[0]
            if not ready:
                continue
            data = os.read(self.proc.stdout.fileno(), 4096)
            if not data:
                die("QEMU exited while waiting for %r" % marker)
            sys.stdout.buffer.write(data)
            sys.stdout.buffer.flush()
            self.buf.extend(data)
        return bytes(self.buf)

    def wait_prompt(self, timeout=60):
        """Wait until the shell prompt is the last thing on the wire."""
        deadline = time.monotonic() + timeout
        while not self.buf.endswith(b"mupix:/$ "):
            wait = deadline - time.monotonic()
            if wait <= 0:
                die("timed out waiting for the prompt; last output:\n%s"
                    % bytes(self.buf[-1500:]).decode("latin-1"))
            ready = select.select([self.proc.stdout], [], [], wait)[0]
            if not ready:
                continue
            data = os.read(self.proc.stdout.fileno(), 4096)
            if not data:
                die("QEMU exited while waiting for the prompt")
            sys.stdout.buffer.write(data)
            sys.stdout.buffer.flush()
            self.buf.extend(data)

    def run_serial(self, command, marker, timeout=60):
        self.buf.clear()
        self.send_serial(command + b"\n")
        if marker:
            self.read_until(marker, timeout)
        self.wait_prompt(timeout)
        return bytes(self.buf)

    def send_serial(self, text):
        self.proc.stdin.write(text)
        self.proc.stdin.flush()

    def monitor(self):
        if self.mon is None:
            self.mon = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            self.mon.connect(self.mon_path)
            time.sleep(0.2)
        return self.mon

    def send_keys(self, keys, hold=0.2):
        mon = self.monitor()
        for key in keys:
            mon.sendall(("sendkey %s\n" % key).encode())
            time.sleep(hold)

    def close(self):
        try:
            if self.mon is not None:
                self.mon.close()
        finally:
            self.proc.kill()
            self.proc.wait()
            try:
                os.unlink(self.mon_path)
                os.rmdir(self.dir)
            except OSError:
                pass


def main():
    if len(sys.argv) < 4:
        die("usage: test_display_term.py <qemu> <kernel> <initrd> [accel...]")

    vm = VM(sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:])
    try:
        vm.wait_prompt()

        # 1. Serial input reaches the session terminal and its output is
        #    mirrored back: the prompt, the command and the result.
        vm.send_serial(b"echo serial-ok\n")
        vm.read_until(b"serial-ok\r\n")
        vm.wait_prompt()
        print("\ntest_display_term: serial input PASS")

        # 2. The CONS control protocol answers on the display terminal:
        #    the terminal starts at the framebuffer grid (not a small
        #    80x24 corner) and a resize is reflected back by stty.
        out = vm.run_serial(b"stty -a", b"rows ")
        match = re.search(rb"rows (\d+); columns (\d+)", out)
        if not match or int(match.group(1)) <= 24:
            die("display terminal does not use the framebuffer grid: %r"
                % (out[-300:],))
        vm.run_serial(b"stty rows 30 cols 100", b"")
        vm.run_serial(b"stty -a", b"rows 30")
        print("\ntest_display_term: terminal control PASS")

        # 3. Display input: sendkey goes through the PS/2 controller, consrv
        #    translates it and forwards it to the display terminal, and the
        #    shell runs the command.
        vm.buf.clear()
        vm.send_keys(["i", "d", "ret"])
        vm.read_until(b"uid=")
        vm.wait_prompt()
        print("\ntest_display_term: display input PASS")

        # 4. The live keymap is consrv's, so kbdctl must change what the
        #    display terminal receives.  Under Turkish-Q the 'i' key is the
        #    dotless 'ı' (UTF-8 C4 B1); the shell echo is visible through the
        #    serial mirror.  Under US it is plain 'i' again, proven by the
        #    'id' command succeeding once more.
        vm.run_serial(b"kbdctl set trq", b"layout set to trq")
        vm.buf.clear()
        vm.send_keys(["i"])
        vm.read_until(b"\xc4\xb1")
        vm.send_keys(["ctrl-u"])  # clear the half-typed line
        print("\ntest_display_term: trq layout PASS")

        vm.run_serial(b"kbdctl set us", b"layout set to us")
        vm.buf.clear()
        vm.send_keys(["i", "d", "ret"])
        vm.read_until(b"uid=")
        vm.wait_prompt()
        print("\ntest_display_term: us layout restored PASS")

        print("test_display_term: PASS")
        return 0
    finally:
        vm.close()


if __name__ == "__main__":
    sys.exit(main())
