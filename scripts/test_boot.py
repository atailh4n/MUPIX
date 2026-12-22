# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
"""Run the same interactive boot checks on each MUPIX architecture."""

import os
import re
import select
import subprocess
import sys
import tempfile
import time
from pathlib import Path


FAILURES = (b"PANIC", b"[FAULT]", b"PAGE FAULT", b"[trap] user", b"stack smashing",
            b"FAIL", b"vfs self-test failed")


REPO_ROOT = Path(__file__).resolve().parent.parent


def identity(name, kind="UID"):
    """Read one number from the single identity table (libc/include/mupix_ids.h)."""
    text = (REPO_ROOT / "libc/include/mupix_ids.h").read_text()
    match = re.search(rf"^#define MUPIX_{kind}_{name}\s+(\d+)u?", text, re.M)
    if not match:
        sys.exit(f"Missing MUPIX_{kind}_{name} in libc/include/mupix_ids.h")
    return int(match.group(1))


ASYNC_LOG_PREFIXES = (
    b"[init] ",
    b"[drvmgr] ",
    b"drv_virtio_blk: ",
    b"drv_virtio_net: ",
    b"blksrv: ",
    b"fssrv: ",
    b"netsrv: ",
    b"procsrv: ",
    b"consrv: ",
)


def _drain_pending(vm):
    """Consume any asynchronous service logs already queued on stdout."""
    drained = bytearray()
    while select.select([vm.stdout], [], [], 0.0)[0]:
        chunk = os.read(vm.stdout.fileno(), 4096)
        if not chunk:
            break
        sys.stdout.buffer.write(chunk)
        sys.stdout.buffer.flush()
        drained.extend(chunk)
        if any(s in drained for s in FAILURES):
            sys.exit("Guest failure in asynchronous console output")


def filter_async_logs(text):
    """Service writes can interrupt a drvctl row even between two digits."""
    kept = []
    for line in text.splitlines(keepends=True):
        cut = min((line.index(p) for p in ASYNC_LOG_PREFIXES if p in line),
                  default=len(line))
        kept.append(line[:cut])
    return b"".join(kept)


def exchange(vm, command=b"", *, until=None):
    if command:
        _drain_pending(vm)
        # A log message can cause the line editor to redraw the prompt
        # before it has even accepted the command. Wait for the shell's
        # echo builtin, with quotes to distinguish it from typed input.
        vm.stdin.write(command + b";echo @'end'@\n")
        vm.stdin.flush()
    output = bytearray()
    deadline = time.monotonic() + 45
    while True:
        wait = deadline - time.monotonic()
        if wait <= 0 or not select.select([vm.stdout], [], [], wait)[0]:
            sys.exit(f"Timed out waiting for shell after {command!r}")
        data = os.read(vm.stdout.fileno(), 4096)
        if not data:
            sys.exit(f"QEMU exited during {command!r}")
        sys.stdout.buffer.write(data)
        sys.stdout.buffer.flush()
        output.extend(data)
        if any(s in output for s in FAILURES):
            sys.exit(f"Guest failure during {command!r}")
        norm = bytes(output).replace(b"\r", b"")
        if command:
            result, done, rest = norm.partition(b"@end@")
            # Concurrent service logs can precede the prompt on the same line.
            if done and b"mupix:/$ " in rest:
                return result
        elif until is not None:
            if until in norm:
                return norm
        elif b"mupix:/$ " in norm.partition(b"MUPIX Shell")[2]:
            return norm


def check(vm, command, expected):
    output = exchange(vm, command)
    if command:
        output = filter_async_logs(output)
    if expected not in output:
        sys.exit(f"Missing {expected!r} after {command!r}")
    return output


def wait_for_prompt(vm, timeout=45):
    """Wait for an interactive shell prompt, tolerating a shell restart.

    After a console (re)start the session shell may be restarted (a new
    banner) or may keep running on the display terminal (no banner at
    all).  Sending an empty line covers both: the live or the new shell
    answers with its prompt.
    """
    deadline = time.monotonic() + timeout
    output = bytearray()
    vm.stdin.write(b"\n")
    vm.stdin.flush()
    while True:
        wait = deadline - time.monotonic()
        if wait <= 0 or not select.select([vm.stdout], [], [], wait)[0]:
            sys.exit("Timed out waiting for a shell prompt")
        data = os.read(vm.stdout.fileno(), 4096)
        if not data:
            sys.exit("QEMU exited while waiting for a shell prompt")
        sys.stdout.buffer.write(data)
        sys.stdout.buffer.flush()
        output.extend(data)
        if any(s in output for s in FAILURES):
            sys.exit("Guest failure while waiting for a shell prompt")
        if b"mupix:/$ " in bytes(output).replace(b"\r", b""):
            return bytes(output)


def settle(vm, quiet=1.5, timeout=15):
    """Drain asynchronous service output until it has been quiet for a bit.

    A service restart (console in particular) also restarts the session
    shell a moment later; typing the next command into that window splits
    it across two shells.  Waiting for a quiet console makes the next
    command land in one shell.
    """
    deadline = time.monotonic() + timeout
    last = time.monotonic()
    while time.monotonic() < deadline:
        if select.select([vm.stdout], [], [], 0.2)[0]:
            data = os.read(vm.stdout.fileno(), 4096)
            if not data:
                return
            sys.stdout.buffer.write(data)
            sys.stdout.buffer.flush()
            last = time.monotonic()
        elif time.monotonic() - last >= quiet:
            return


def type_bytes(vm, data):
    """Write raw bytes to the guest console (no shell echo marker)."""
    vm.stdin.write(data)
    vm.stdin.flush()


def read_until(vm, marker, timeout=60):
    """Read console output until @marker appears; returns the output."""
    output = bytearray()
    deadline = time.monotonic() + timeout
    while marker not in output:
        wait = deadline - time.monotonic()
        if wait <= 0 or not select.select([vm.stdout], [], [], wait)[0]:
            sys.exit(f"Timed out waiting for {marker!r}")
        data = os.read(vm.stdout.fileno(), 4096)
        if not data:
            sys.exit(f"QEMU exited while waiting for {marker!r}")
        sys.stdout.buffer.write(data)
        sys.stdout.buffer.flush()
        output.extend(data)
        if any(s in output for s in FAILURES):
            sys.exit(f"Guest failure while waiting for {marker!r}")
    return bytes(output)


def check_tty(vm):
    """Drive the interactive ttytest and the stty tool (plan 00 T5).

    ttytest switches the console tty owned by consrv to canonical mode and
    back; the input below is typed for real through QEMU.  The trailing
    echo gives a reliable end marker on the same shell line.
    """
    type_bytes(vm, b"ttytest;echo @'tty-end'@\n")
    read_until(vm, b"ttytest: canonical> ")
    # ERASE is handled by consrv's line discipline: "helo" + DEL + "lo".
    type_bytes(vm, b"helo\x7flo\n")
    out = read_until(vm, b"ttytest: raw> ")
    if b"helo" not in out or b"\b \b" not in out:
        sys.exit("Canonical echo/ERASE did not reach the console")
    type_bytes(vm, b"RS")
    read_until(vm, b"TTYTEST RESULT: PASS")
    read_until(vm, b"@tty-end@")

    # The session terminal is consrv's 24x80 console or, when a framebuffer
    # exists, dispsrv's full display grid: never smaller than the classic.
    out = check(vm, b"stty -a", b"rows ")
    match = re.search(rb"rows (\d+); columns (\d+)", out)
    if not match or int(match.group(1)) < 24 or int(match.group(2)) < 80:
        sys.exit("Session terminal default size is smaller than 24x80")
    check(vm, b"stty -a", b"-icanon")
    check(vm, b"stty rows 30 cols 100", b"")
    check(vm, b"stty -a", b"rows 30")
    check(vm, b"stty -a", b"columns 100")
    check(vm, b"stty rows 24 cols 80", b"")
    check(vm, b"stty -a", b"rows 24")
    check(vm, b"stty -a", b"columns 80")


def check_jobtest(vm):
    """Drive the standalone job-control test (plan 00 S3).

    jobtest prints a marker before each wait; the terminal character
    (^C/^Z) is typed for real through QEMU, exactly like a user, and the
    console service's line discipline turns it into a signal for the
    foreground process group.  The trailing echo gives an end marker on
    the shell line.
    """
    type_bytes(vm, b"jobtest;echo @'job-end'@\n")
    read_until(vm, b"jobtest: send ^C")
    type_bytes(vm, b"\x03")
    read_until(vm, b"jobtest: send ^Z (one child)")
    type_bytes(vm, b"\x1a")
    read_until(vm, b"jobtest: send ^Z (group)")
    type_bytes(vm, b"\x1a")
    read_until(vm, b"JOBTEST RESULT: PASS")
    read_until(vm, b"@job-end@")


def check_history(vm):
    """The shell's history integration (plan 00 H3).

    A successful "!!" echoes the expanded line and runs it; a failed one
    prints an error and runs nothing, and the shell keeps working.
    """
    check(vm, b"echo @'hist-one'@", b"hist-one")
    check(vm, b"!!", b"hist-one")
    type_bytes(vm, b"!no-such-event\n")
    read_until(vm, b"history expansion failed")
    check(vm, b"echo @'hist-alive'@", b"hist-alive")


def check_dmesgtest(vm):
    """SYS_DMESG cursor semantics (plan 00 L1).

    The guest test drains the ring, writes a marker, reads with the
    returned cursor and checks that the next round neither repeats the
    old marker nor loses the new one.
    """
    check(vm, b"dmesgtest", b"dmesgtest: PASS")


def check_logdtest(vm):
    """The logd service (plan 00 L3).

    The guest test drives the real service through liblog: filters,
    pagination, ring pressure with the ERROR/FATAL reserve, kernel
    handoff, unauthorized queries and a SIGKILL restart that must keep
    records and the queued request.
    """
    check(vm, b"logdtest", b"logdtest: PASS")


def check_svcauthztest(vm):
    """Service control authorization separation (plan 0.10-03 B6e).

    The guest test runs every capability matrix through forked children:
    each op succeeds only with its own capability, and the other
    capabilities alone, none, and uid 0 without capabilities are denied.
    A denied power request must leave an audit record behind.
    """
    check(vm, b"svcauthztest", b"svcauthztest: PASS")
    check(vm, b"logread -e 0x41c -n 4", b"power")


def check_boottest(vm):
    """Boot service order and logd crash/restart (plan 0.10-03 B6b).

    The guest test reads the service READY records through logd, SIGKILLs
    logd and checks that the system, the queued records and the kernel-ring
    handoff survive, then drives `dmesg -k` with logd stopped.
    """
    check(vm, b"boottest", b"boottest: PASS")


def check_audittest(vm):
    """Audit sources, rate limit and privacy (plan 00 L5/L12).

    A userland denial is redacted into one WARN record, a real kernel EPERM
    lands in the kernel ring, and a burst of one sender+event stays at one
    record per second with the suppressed rest counted as dropped.
    """
    check(vm, b"audittest", b"audittest: PASS")


def check_logstoretest(vm):
    """logd file storage and the log reader tools (plan 00 L4).

    The guest test runs on a disposable FAT32 disk: attach/detach,
    4 x 1 MiB rotation, read-only and full-disk degradation, and a
    SIGKILL restart with an exact message count on disk.  The tools are
    exercised through both read APIs.  The test takes minutes on an
    emulated slow port, so it gets its own long deadline.
    """
    check(vm, b"logctl", b"degraded=")
    check(vm, b"dmesg -k", b"] event=")
    check(vm, b"dmesg", b"] event=")
    check(vm, b"logread -n 3", b"")
    type_bytes(vm, b"logstoretest;echo LST-EN''D\n")
    out = read_until(vm, b"LST-END", timeout=900)
    if b"logstoretest: PASS" not in out:
        sys.exit("logstoretest did not pass")


def check_shell_jobs(vm):
    """Drive the shell's own job table (plan 00 H3/H7).

    jobtest --hold keeps running on the first SIGCONT and exits on the
    second, so ^Z, jobs, bg and fg each have a deterministic effect.  The
    shell must survive all of it and keep a working prompt.
    """
    type_bytes(vm, b"jobtest --hold\n")
    read_until(vm, b"jobtest: hold ready")
    type_bytes(vm, b"\x1a")  # ^Z stops the foreground job
    read_until(vm, b"[1]+  Stopped")
    type_bytes(vm, b"jobs\n")
    read_until(vm, b"[1]+  Stopped")
    type_bytes(vm, b"bg\n")  # first SIGCONT: still running
    read_until(vm, b"[1]+  Running")
    type_bytes(vm, b"jobs\n")
    read_until(vm, b"[1]+  Running")
    type_bytes(vm, b"fg\n")  # second SIGCONT: the job exits
    read_until(vm, b"jobtest: hold done")
    read_until(vm, b"mupix:")
    type_bytes(vm, b"jobs\n")
    type_bytes(vm, b"echo @'jobctl-end'@\n")
    read_until(vm, b"@jobctl-end@")


def check_binding(vm):
    # The device ID is assigned after real hardware and varies by machine.
    def wait_state(state):
        deadline = time.monotonic() + 8
        while True:
            rows = check(vm, b"drvctl list", b"ID  GEN")
            match = re.search(rb"^(\d+)\s+\d+\s+test-null\s+.*?\s" + state +
                              rb"\s+(\S+)\s+(\S+)", rows, re.M)
            if match:
                return match.groups()
            if time.monotonic() >= deadline:
                sys.exit(f"test-null never reached {state!r}")
            time.sleep(0.1)

    dev_id, name, pid = wait_state(b"BOUND")
    if name != b"null-virtual" or not pid.isdigit():
        sys.exit("Expected a running null-virtual driver")
    check(vm, b"drvctl unbind " + dev_id, b"unbind dev_id=" + dev_id + b" ok")
    wait_state(b"UNBOUND")
    check(vm, b"drvctl rebind " + dev_id, b"rebind dev_id=" + dev_id + b" ok")
    new_id, new_name, new_pid = wait_state(b"BOUND")
    if (dev_id, name) != (new_id, new_name) or not new_pid.isdigit() or pid == new_pid:
        sys.exit("Rebind did not start a new driver for the same device")


def driver_devices(args, tmp):
    """Use isolated, disposable disk images for write tests."""
    from mk_uefi_img import Fat32Builder

    args = list(args)
    riscv = "virt" in args
    uefi = "q35" in args
    if uefi:
        # The AMD64 kernel drives legacy IDE. The UEFI ESP occupies hda.
        args[args.index("q35")] = "pc"

    def make_fat_disk(name):
        path = Path(tmp) / name
        fs = Fat32Builder(64 * 2048, 0, "TEST")
        fs.add_file("DISK.TXT", b"Hello from FAT32 on virtio-blk\n")
        fs.add_file("HELLO.TXT", b"MUPIX driver test\n")
        with path.open("wb") as disk:
            disk.truncate(64 << 20)
            fs.write_to_file(disk, 0)
        return path

    if riscv:
        # Attach 2 virtio-mmio disks: vda & vdb (both UNBOUND -> standalone
        # drv_virtio_blk via drvmgr; blksrv proxies vda, fssrv mounts /disk).
        for i in range(2):
            path = make_fat_disk(f"disk{i}.img")
            args += ["-drive", f"file={path},format=raw,if=none,id=hd{i}",
                     "-device", f"virtio-blk-device,drive=hd{i}"]
        args += ["-device", "virtio-keyboard-device"]
    else:
        # Legacy IDE (hda UNBOUND -> blksrv EXTERNAL, mounted at /disk by fssrv;
        # on UEFI -M pc, hda is the GPT FAT32 UEFI boot image under -snapshot)
        # plus 2 virtio-blk-pci disks driven by standalone drv_virtio_blk.
        if not uefi:
            path = make_fat_disk("ide0.img")
            args += ["-drive", f"file={path},format=raw,if=ide,index=0"]
        for i in range(2):
            path = make_fat_disk(f"vblk{i}.img")
            mode = "disable-legacy=on" if i else "disable-modern=on"
            args += ["-drive", f"file={path},format=raw,if=none,id=vblk{i}",
                     "-device", f"virtio-blk-pci,drive=vblk{i},{mode}"]
    # No host network required to check who owns the virtual NIC.
    args += ["-nic", "none", "-device", "virtio-net-device" if riscv else "virtio-net-pci"]
    return args


def wait_drv_state(vm, dev_pat, state):
    deadline = time.monotonic() + 10
    while True:
        rows = check(vm, b"drvctl list", b"ID  GEN")
        match = re.search(rb"^(\d+)\s+\d+\s+(" + dev_pat + rb")\s+.*?\s" + state +
                          rb"\s+(\S+)\s+(\S+)", rows, re.M)
        if match:
            return match.groups()
        if time.monotonic() >= deadline:
            sys.exit(f"Device matching {dev_pat!r} never reached {state!r}")
        time.sleep(0.1)


def wait_svc_ready(vm, name, old_pid=None):
    deadline = time.monotonic() + 10
    while True:
        # Adoption logs may interrupt even the state field. Retry this
        # read-only query until the complete READY record is observed.
        status = filter_async_logs(exchange(vm, b"svcctl status " + name))
        match = re.search(re.escape(name) + rb": state=READY pid=(\d+)", status)
        if match and (old_pid is None or match.group(1) != old_pid):
            return match.group(1)
        if time.monotonic() >= deadline:
            sys.exit(f"Service {name!r} did not reach READY")
        time.sleep(0.1)


def check_dual_virtio_blk(vm, riscv):
    """Verify two independent drv_virtio_blk instances, drvmgr restart adoption,
    blksrv reconnect on rebind, isolation on unbind/crash, and quarantine."""
    drv_name = b"virtio-blk-mmio" if riscv else b"virtio-blk-pci"
    if riscv:
        d1_id, d1_name, d1_drv, d1_pid = wait_drv_state(vm, b"vda", b"BOUND")
        d2_id, d2_name, d2_drv, d2_pid = wait_drv_state(vm, b"vdb", b"BOUND")
    else:
        deadline = time.monotonic() + 10
        matches = []
        while True:
            rows = check(vm, b"drvctl list", b"ID  GEN")
            # printf("%x:%x") prints 8-digit uppercase hex (e.g. 00001AF4:00001001).
            matches = re.findall(
                rb"^(\d+)\s+\d+\s+(pci-\S+)\s+pci\s+block\s+0*1af4:0*10(?:01|42)\s+BOUND\s+(virtio-blk-pci\S*)\s+(\d+)",
                rows, re.M | re.I)
            if len(matches) >= 2:
                break
            if time.monotonic() >= deadline:
                sys.exit("Two virtio-blk-pci disks did not bind via drvmgr")
            time.sleep(0.1)
        d1_id, d1_name, d1_drv, d1_pid = matches[0]
        d2_id, d2_name, d2_drv, d2_pid = matches[1]

    expected = {drv_name} if riscv else {drv_name, drv_name + b"-modern"}
    if {d1_drv, d2_drv} != expected:
        sys.exit(f"Unexpected VirtIO Block drivers: {d1_drv!r}, {d2_drv!r}")
    if d1_pid == d2_pid:
        sys.exit("Two VirtIO Block disks must run in separate driver PIDs")

    # Round-trip both disks over IPC v2 directly.
    for name in (d1_name, d2_name):
        probe = check(vm, b"blktest block." + name, b"blktest: PASS")
        if b"read-only" not in probe or b"write last sector" in probe:
            sys.exit("Default blktest must be read-only")
        result = check(vm, b"blktest --rw block." + name, b"blktest: PASS")
        if (b"restored last sector matches original" not in result or
                b"restored sector N-2 matches original" not in result):
            sys.exit("Missing disk restoration checks")

    # Restart drvmgr: must adopt live PID 1-supervised drivers as BOUND (not EXTERNAL)!
    old_drvmgr_pid = wait_svc_ready(vm, b"drvmgr")
    check(vm, b"svcctl restart drvmgr", b"drvmgr ok")
    wait_svc_ready(vm, b"drvmgr", old_drvmgr_pid)
    _, _, _, d1_pid_after = wait_drv_state(vm, re.escape(d1_name), b"BOUND")
    _, _, _, d2_pid_after = wait_drv_state(vm, re.escape(d2_name), b"BOUND")
    if d1_pid_after != d1_pid or d2_pid_after != d2_pid:
        sys.exit("Restarted drvmgr did not adopt existing driver PIDs")

    # Unbind + rebind disk 1 on riscv -> blksrv must reconnect automatically (no svcctl restart)!
    if riscv:
        check(vm, b"drvctl unbind " + d1_id, b"unbind dev_id=" + d1_id + b" ok")
        wait_drv_state(vm, re.escape(d1_name), b"UNBOUND")
        # A mounted filesystem must never silently switch to its sibling.
        check(vm, b"blktest --ro", b"the server has no block device (status -19)")
        check(vm, b"blktest --ro block." + d2_name, b"blktest: PASS")
        check(vm, b"drvctl rebind " + d1_id, b"rebind dev_id=" + d1_id + b" ok")
        _, _, _, d1_new_pid = wait_drv_state(vm, re.escape(d1_name), b"BOUND")
        if d1_new_pid == d1_pid:
            sys.exit("Rebound disk 1 did not receive a fresh PID")
        check(vm, b"blktest --rw", b"blktest: PASS")

    # Unbind disk 2 cleanly -> disk 2 UNBOUND (not quarantined), disk 1 keeps working.
    check(vm, b"drvctl unbind " + d2_id, b"unbind dev_id=" + d2_id + b" ok")
    wait_drv_state(vm, re.escape(d2_name), b"UNBOUND")
    check(vm, b"blktest --rw block." + d1_name, b"blktest: PASS")

    # Rebind disk 2 -> new PID, persisted disk still passes round-trip.
    check(vm, b"drvctl rebind " + d2_id, b"rebind dev_id=" + d2_id + b" ok")
    _, _, _, new_pid = wait_drv_state(vm, re.escape(d2_name), b"BOUND")
    if new_pid == d2_pid:
        sys.exit("Rebound VirtIO Block driver did not receive a fresh PID")
    check(vm, b"blktest --rw block." + d2_name, b"blktest: PASS")

    # Abruptly SIGKILL disk 2's driver while DMA buffers are active (0.7-I):
    # disk 2 must enter QUARANTINED and refuse rebind, while sibling disk 1
    # keeps serving full IPC v2 block I/O uninterrupted!
    check(vm, b"kill -9 " + new_pid, b"kill: sent 9 to " + new_pid)
    wait_drv_state(vm, re.escape(d2_name), b"QUARANTINED")
    check(vm, b"drvctl rebind " + d2_id, b"rebind failed")
    check(vm, b"blktest --rw block." + d1_name, b"blktest: PASS")


def check_owners(vm, riscv):
    check(vm, b"drvctl rescan", b"rescan ok")
    if riscv:
        wait_drv_state(vm, b"virtio-net", b"BOUND")
    else:
        deadline = time.monotonic() + 10
        while True:
            rows = check(vm, b"drvctl list", b"ID  GEN")
            if re.search(rb"^\d+\s+\d+\s+pci-\S+\s+pci\s+net\s+0*1af4:0*10(?:00|41)\s+BOUND\s+virtio-net-pci\S*\s+\d+",
                         rows, re.M | re.I):
                break
            if time.monotonic() >= deadline:
                sys.exit("Expected BOUND ownership of virtio-net-pci by drv_virtio_net")
            time.sleep(0.1)
    rows = check(vm, b"drvctl list", b"ID  GEN")
    if re.search(rb"^\d+\s+\d+\s+\S+\s+\S+\s+net\s+\S+\s+KERNEL\s", rows, re.M):
        sys.exit("Kernel must not own any NIC in 0.9-D")
    expected = {b"vda": b"BOUND", b"vdb": b"BOUND",
                b"virtio-net": b"BOUND"} if riscv else {
        b"hda": b"EXTERNAL"}
    expected[b"virtio-input" if riscv else b"ps2-kbd"] = b"KERNEL"
    for name, owner in expected.items():
        if not re.search(rb"^\d+\s+\d+\s+" + name + rb"\s+.*\s" + owner + rb"\s", rows, re.M):
            sys.exit(f"Expected {owner!r} ownership of {name!r}")
    if not riscv:
        match = re.search(rb"^\d+\s+\d+\s+hda\s+.*\sEXTERNAL\s+-\s+(\d+)", rows, re.M)
        if not match:
            sys.exit("Missing block server PID")
        return match.group(1)
    status = check(vm, b"svcctl status block", b"block: state=")
    match = re.search(rb"block: state=READY pid=(\d+)", status)
    if not match:
        sys.exit("Missing block server PID")
    return match.group(1)


def check_restart(vm, riscv):
    old_pid = check_owners(vm, riscv)
    check(vm, b"blktest --rw", b"blktest: PASS")
    check(vm, b"svcctl restart block", b"block ok")
    new_pid = wait_svc_ready(vm, b"block", old_pid)
    if check_owners(vm, riscv) != new_pid:
        sys.exit("New block server does not own/serve the data disk")
    check(vm, b"blktest --rw", b"blktest: PASS")
    check_dual_virtio_blk(vm, riscv)


def hardware_devices(args, tmp):
    """Use the Q35 SATA boot disk, isolated virtual devices and two scratch disks."""
    args = [*args, "-nic", "none", "-device", "e1000e",
            "-device", "qemu-xhci,id=xhci",
            "-device", "usb-kbd,bus=xhci.0", "-device", "usb-mouse,bus=xhci.0",
            "-audiodev", "none,id=snd", "-device", "intel-hda",
            "-device", "hda-duplex,audiodev=snd"]
    for name, device in (("nv0", "nvme,serial=MUPIX08"),
                         ("usb0", "usb-storage,bus=xhci.0")):
        path = Path(tmp) / (name + ".raw")
        with path.open("wb") as disk:
            disk.truncate(64 << 20)
        args += ["-drive", f"file={path},format=raw,if=none,id={name}",
                 "-device", f"{device},drive={name}"]
    return args


def check_hardware(vm):
    deadline = time.monotonic() + 15
    while True:
        rows = exchange(vm, b"drvctl list")
        bound = set(re.findall(rb"\bBOUND\s+(\S+)\s+\d+", rows))
        missing = {b"ahci", b"e1000", b"hda", b"nvme", b"xhci"} - bound
        if not missing:
            break
        if time.monotonic() >= deadline:
            sys.exit(f"Missing bound drivers on Q35: {sorted(missing)!r}")
        time.sleep(0.2)
    usb = check(vm, b"lsusb", b"Controller /services/usb.")
    for device in (b"HID Keyboard", b"HID Mouse", b"Mass Storage"):
        if device not in usb:
            sys.exit(f"USB device missing: {device!r}")
    check(vm, b"version", b"MUPIX")
    print("\nQ35 driver binding and USB enumeration passed")


def logstore_disk(args, tmp):
    """One disposable FAT32 data disk for the log storage test.

    The image is pre-filled to leave roughly 6 MiB free: rotation needs four
    1 MiB files, and the disk-full check then reaches ENOSPC after a few
    hundred writes instead of many thousands.
    """
    from mk_uefi_img import Fat32Builder

    path = Path(tmp) / "logstore.raw"
    fs = Fat32Builder(48 * 2048, 0, "MUPIXLOG")
    reserve = 6 * 1024 * 1024
    free = fs.num_clusters - (fs.next_free - 2)
    fill = max(0, free - reserve // fs.clus_bytes) * fs.clus_bytes
    if fill:
        fs.add_file("FILL.BIN", b"x" * fill)

    with path.open("wb") as disk:
        disk.truncate(48 << 20)
        fs.write_to_file(disk, 0)

    args = list(args)
    if "riscv64" in args[0]:
        args += ["-drive", f"file={path},format=raw,if=none,id=logdisk",
                 "-device", "virtio-blk-device,drive=logdisk"]
    elif "x86_64" in args[0]:
        # q35 already carries the UEFI image on ide.0: use the primary slave.
        args += ["-drive", f"file={path},format=raw,if=none,id=logdisk",
                 "-device", "ide-hd,drive=logdisk,bus=ide.1"]
    else:
        args += ["-drive", f"file={path},format=raw,if=ide,index=0"]
    return args


def smoke_test(args, *, test_ldt=False):
    if os.getenv("MUPIX_TEST_HARDWARE") == "1":
        with tempfile.TemporaryDirectory() as tmp:
            return run_guest(hardware_devices(args, tmp), test_ldt, False)
    if os.getenv("MUPIX_TEST_DRIVERS") == "1":
        with tempfile.TemporaryDirectory() as tmp:
            return run_guest(driver_devices(args, tmp), test_ldt, True)
    if os.getenv("MUPIX_TEST_LOGSTORE") == "1":
        with tempfile.TemporaryDirectory() as tmp:
            return run_guest(logstore_disk(args, tmp), test_ldt, False)
    return run_guest(args, test_ldt, False)


def check_processes(vm, expected):
    rows = check(vm, b"ps", expected)
    if not re.search(rb"^1\s+1\s+init\s", rows, re.M):
        sys.exit("Missing init leader with PID/TID 1")
    if re.search(rb"^(?:0\s|\d+\s+0\s|\d+\s+\d+\s+idle\d+\s)", rows, re.M):
        sys.exit("CPU-local idle task visible in ps")


def check_console_recovery(vm):
    pid = wait_svc_ready(vm, b"console")
    for command in (b"svcctl restart console", b"svcctl restart console",
                    b"kill -9", b"svcctl stop console", b"svcctl start console"):
        # The invoking shell loses its endpoints, so wait for a new session.
        if command == b"kill -9":
            command += b" " + pid
        vm.stdin.write(command + b"\n")
        vm.stdin.flush()
        wait_for_prompt(vm)
        # A console restart may also cycle the session shell; let it settle.
        settle(vm)
        if command == b"svcctl stop console":
            check(vm, b"svcctl status console", b"state=STOPPED")
            if re.search(rb"^\d+\s+\d+\s+consrv\s", exchange(vm, b"ps"), re.M):
                sys.exit("Console workers survived stop")
            continue
        pid = wait_svc_ready(vm, b"console", pid)
        rows = check(vm, b"ps", b"consrv")
        workers = re.findall(rb"^(\d+)\s+\d+\s+consrv\s", rows, re.M)
        # Main thread plus the input/sender worker threads; at least the
        # sender and one input loop exist on every platform.  Every row must
        # belong to the restarted console, never a surviving old thread.
        if len(workers) < 3 or any(w != pid for w in workers):
            sys.exit(f"Expected one console process with its threads, "
                     f"got PIDs {workers!r} (console {pid!r})")
        check(vm, b"kbdctl set us", b"layout set to us")


def check_rescue(vm, boot):
    if b"Rescue init: direct console" not in boot or b"svcmgr" in boot:
        sys.exit("Expected standalone rescue init")
    files = check(vm, b"ls", b"shell")
    if any(name in files for name in (b"services.conf", b"drivers.conf", b"drvmgr")):
        sys.exit("Service profile leaked into rescue image")
    check_processes(vm, b"shell")
    vm.stdin.write(b"exit\n")
    vm.stdin.flush()
    exchange(vm, until=b"Press Enter to start a new shell.")
    vm.stdin.write(b"\n")
    vm.stdin.flush()
    check(vm, b"", b"MUPIX Shell")
    check_processes(vm, b"shell")
    check(vm, b"version", b"MUPIX")
    print("\nRescue init smoke test passed")


def run_guest(args, test_ldt, drivers):
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as vm:
        try:
            if os.getenv("MUPIX_INIT_ARGVTEST") == "1":
                # argvtest is PID 1 and diffs its argv against the command
                # line the boot loader received (plan 0.10-03 B2/B3).
                boot = read_until(vm, b"argvtest: RESULT: PASS")
                if b"argvtest: argc=" not in boot:
                    sys.exit("argvtest printed no argv dump")
                print("\nPID 1 argv delivery test passed")
                return
            if os.getenv("MUPIX_INIT_PROBE") == "1":
                boot = exchange(vm, until=b"Custom init: PID 1, no registry")
                if b"svcmgr" in boot or b"MUPIX Shell" in boot:
                    sys.exit("Unexpected supervisor or shell in standalone init")
                return
            if os.getenv("MUPIX_BOOT_PROFILE") == "headless":
                boot = exchange(vm, until=b"[init] svcmgr: net (gen 1): READY")
                if b"svcmgr: drvmgr (gen 1): READY" not in boot or b"MUPIX Shell" in boot:
                    sys.exit("Headless boot did not reach service-only readiness")
                return
            boot = check(vm, b"", b"MUPIX Shell")
            if b"[OK] vfs self-test" not in boot and b"vfs self-test: skipped" not in boot:
                sys.exit("No VFS boot self-test result")
            if os.environ.get("MUPIX_BOOT_PROFILE") == "bare":
                return check_rescue(vm, boot)
            if b"policytest: PASS" not in boot:
                sys.exit("Service policy self-test did not pass at boot")
            check(vm, b"id",
                  f"uid={identity('SHELL')} gid={identity('SVC_SHELL', 'GID')}"
                  .encode())
            check(vm, b"mem", b"Free frames:")
            check_processes(vm, b"procsrv")
            if os.getenv("MUPIX_TEST_PROCESSES") == "1":
                check(vm, b"querytest", b"querytest: PASS")
                pids = {name: wait_svc_ready(vm, name)
                        for name in (b"proc", b"block", b"fs", b"drvmgr", b"net")}
                for _ in range(10):
                    vm.stdin.write(b"exit\n")
                    vm.stdin.flush()
                    check(vm, b"", b"MUPIX Shell")
                    check_processes(vm, b"procsrv")
                # On amd64 the session shell runs on the display terminal, so
                # restarting/stopping consrv neither rewires nor ends it and
                # the console-recovery sequence is not meaningful there.  On
                # i386 and riscv64 the session is consrv-backed and the
                # recovery path is part of the test.
                if "x86_64" not in args[0]:
                    check_console_recovery(vm)
                for name, pid in pids.items():
                    if wait_svc_ready(vm, name) != pid:
                        sys.exit(f"Unrelated service {name!r} restarted during logout or console restart")
                if "x86_64" not in args[0]:
                    print("\nProcess, repeated logout and console recovery checks passed")
                else:
                    print("\nProcess and repeated logout checks passed")
                return
            wait_svc_ready(vm, b"drvmgr")
            if os.getenv("MUPIX_TEST_HARDWARE") == "1":
                return check_hardware(vm)
            check(vm, b"drvctl drivers", b"/drv_virtio_blk")
            check(vm, b"drvctl list", b"ID  GEN")
            dev = check(vm, b"devtest", b"devtest: PASS")
            check(vm, b"drvtest", b"drvtest: PASS")
            if drivers:
                if b"PASS: device_dma_alloc succeeds" not in dev:
                    sys.exit("Test bus missing")
                wait_svc_ready(vm, b"fs")
                check(vm, b"fstest", b"fstest: PASS")
                check_binding(vm)
                check_restart(vm, "virt" in args)
                old_fs_pid = wait_svc_ready(vm, b"fs")
                check(vm, b"svcctl restart fs", b"fs ok")
                wait_svc_ready(vm, b"fs", old_fs_pid)
                check(vm, b"fstest", b"fstest: PASS")
            check(vm, b"svctest", b"svctest: PASS")
            check(vm, b"credtest", b"credtest: PASSED")
            check(vm, b"captest", b"captest: PASSED")
            check(vm, b"dactest", b"dactest: PASS")
            check_svcauthztest(vm)
            check(vm, b"tokentest", b"tokentest: PASSED")
            check(vm, b"ipccredtest", b"ipccredtest: PASSED")
            check(vm, b"kbdctl set trq", b"layout set to trq")
            check(vm, b"kbdctl set us", b"layout set to us")
            check(vm, b"eptest", b"eptest: PASS")
            check(vm, b"vmtest", b"vmtest: PASS")
            check(vm, b"thtest", b"THTEST RESULT: PASS")
            check(vm, b"futextest", b"futextest: 29 passed, 0 failed")
            check(vm, b"sigcoretest", b"sigcoretest: PASS")
            check_tty(vm)
            check_jobtest(vm)
            check_history(vm)
            check_shell_jobs(vm)
            check_dmesgtest(vm)
            check_boottest(vm)
            check_audittest(vm)
            if os.getenv("MUPIX_TEST_LOGSTORE") == "1":
                check_logstoretest(vm)
            # logdtest runs last among the log consumers: its reserve phase
            # leaves pinned ERROR/FATAL records behind, and lower-severity
            # logging can be refused afterwards by design.
            check_logdtest(vm)
            check(vm, b"mounttest", b"mounttest: PASS")
            check(vm, b"userfstest", b"userfstest: PASS")
            check(vm, b"roottest", b"roottest: PASS")
            if test_ldt:
                check(vm, b"tlstest", b"TLSTEST RESULT: PASS")
        finally:
            vm.terminate()
    print("\nBoot and userland smoke test passed")


if __name__ == "__main__":
    args = sys.argv[1:]
    if args[:1] == ["--test-ldt"]:
        smoke_test(args[1:], test_ldt=True)
    else:
        smoke_test(args)
