#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Boot MUPIX under QEMU and verify the userspace network stack (MUPIX 0.9-D)
# across i386, amd64 (UEFI), and riscv64.
#
#   scripts/run_nettest.sh [i386|amd64|riscv64]
#
# Uses local offline host responders on ephemeral loopback ports (HTTP server,
# UDP echo server, RFC 1035 DNS server answering mupix.local -> 10.0.2.2) so
# verification is 100% deterministic, requires no external internet access, and
# avoids fixed port-8000 collisions.
#
# Verifies:
#   1. Compiled kernel ELF contains ZERO protocol stack / virtio-net symbols.
#   2. With VirtIO-Net attached (PROFILE=full):
#        - drvmgr binds standalone drv_virtio_net (BOUND, never KERNEL)
#        - netsrv attaches via net.v2 (/services/net.<dev>)
#        - nettest passes INFO + DNS + ICMP + UDP echo + TCP HTTP GET
#        - ping -c 3 10.0.2.2 passes via ring-3 netsrv (0% packet loss)
#        - httpget 10.0.2.2 /hello.txt <port> fetches payload via ring-3 netsrv
#        - svcctl restart net preserves NIC ownership and restores ping
#        - drvctl unbind fails closed (-ENODEV) and drvctl rebind recovers ping
#   3. Without any NIC (-nic none):
#        - boot completes cleanly, netsrv is READY, ping reports no network device
set -euo pipefail

# These runners boot test images: pack the profile test binaries.
export TEST_MODE=1

ARCH=${1:-riscv64}
BUILD_DIR=${BUILD_DIR:-build}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

export TMPDIR="$ROOT/$BUILD_DIR/tmp"
mkdir -p "$TMPDIR"

if [ "$ARCH" = "amd64" ]; then
    make -j4 ARCH=amd64 PROFILE=full BUILD_DIR="$BUILD_DIR" uefi-img >/dev/null
    KERN_ELF="$BUILD_DIR/amd64/kernel.bin"
elif [ "$ARCH" = "riscv64" ]; then
    make -j4 ARCH=riscv64 PROFILE=full BUILD_DIR="$BUILD_DIR" kernel initrd >/dev/null
    KERN_ELF="$BUILD_DIR/riscv64/kernel-core.bin"
elif [ "$ARCH" = "i386" ]; then
    make -j4 ARCH=i386 PROFILE=full BUILD_DIR="$BUILD_DIR" all >/dev/null
    KERN_ELF="$BUILD_DIR/i386/kernel.bin"
else
    echo "Unknown ARCH=$ARCH (expected i386, amd64, or riscv64)" >&2
    exit 1
fi

# Check 1: verify ZERO protocol stack or virtio-net symbols in kernel ELF.
BAD_SYMS=$(llvm-nm --defined-only "$KERN_ELF" | awk '{print $3}' | \
    grep -E '^(tcp_|udp_|ipv4_|icmp_|arp_|dns_|ethernet_|net_register|net_ping|net_receive|virtio_net_|sys_net_)' || true)
if [ -n "$BAD_SYMS" ]; then
    echo "FAIL: kernel ELF ($KERN_ELF) still defines network stack symbols:" >&2
    echo "$BAD_SYMS" >&2
    exit 1
fi
echo "PASS: $ARCH kernel ELF contains zero protocol stack symbols"

python3 - "$ARCH" "$ROOT/$BUILD_DIR" <<'PY'
import http.server
import os
import re
import select
import socket
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path.cwd() / "scripts"))
from qemu_accel import accel_args
import run_amd64

arch = sys.argv[1]
build_dir = Path(sys.argv[2])
barch = build_dir / arch

FAILURES = (b"PANIC", b"[FAULT]", b"PAGE FAULT", b"[trap] user", b"stack smashing")
ASYNC_PREFIXES = (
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


def start_local_services(www_dir):
    # 1. Local HTTP server on ephemeral loopback port.
    (www_dir / "hello.txt").write_text("hello from the mupix host web server\n")

    class QuietHandler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, directory=str(www_dir), **kwargs)

        def log_message(self, format, *args):
            pass

    httpd = socketserver.TCPServer(("127.0.0.1", 0), QuietHandler)
    http_port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()

    # 2. Local UDP echo server on ephemeral loopback port.
    udp_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp_sock.bind(("127.0.0.1", 0))
    udp_port = udp_sock.getsockname()[1]

    def udp_echo_loop():
        while True:
            try:
                data, addr = udp_sock.recvfrom(2048)
                udp_sock.sendto(data, addr)
            except OSError:
                break

    threading.Thread(target=udp_echo_loop, daemon=True).start()

    # 3. Local RFC 1035 DNS server answering A query for mupix.local -> 10.0.2.2.
    dns_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    dns_sock.bind(("127.0.0.1", 0))
    dns_port = dns_sock.getsockname()[1]

    def parse_qname(msg, off):
        labels = []
        while off < len(msg):
            n = msg[off]
            off += 1
            if n == 0:
                return ".".join(labels).lower(), off
            if off + n > len(msg):
                return "", len(msg)
            labels.append(msg[off:off + n].decode("ascii", errors="ignore"))
            off += n
        return "", len(msg)

    def dns_loop():
        while True:
            try:
                data, addr = dns_sock.recvfrom(512)
            except OSError:
                break
            if len(data) < 12:
                continue
            txid, flags, qd = struct.unpack_from("!HHH", data, 0)
            if qd < 1:
                continue
            qname, end_q = parse_qname(data, 12)
            if end_q + 4 > len(data):
                continue
            qtype, qclass = struct.unpack_from("!HH", data, end_q)
            question = data[12:end_q + 4]
            rd = flags & 0x0100
            if qname == "mupix.local" and qtype == 1 and qclass == 1:
                resp_hdr = struct.pack("!HHHHHH", txid, 0x8180 | rd, 1, 1, 0, 0)
                # Pointer 0xC00C to question name, TYPE A, CLASS IN, TTL 60, RDLEN 4, 10.0.2.2
                answer = struct.pack("!HHHLHBBBB", 0xC00C, 1, 1, 60, 4, 10, 0, 2, 2)
                dns_sock.sendto(resp_hdr + question + answer, addr)
            else:
                resp_hdr = struct.pack("!HHHHHH", txid, 0x8183 | rd, 1, 0, 0, 0)
                dns_sock.sendto(resp_hdr + question, addr)

    threading.Thread(target=dns_loop, daemon=True).start()
    return httpd, udp_sock, dns_sock, http_port, udp_port, dns_port


def qemu_cmd(with_nic):
    if arch == "i386":
        cmd = [
            "qemu-system-i386", *accel_args("i386"), "-smp", "2",
            "-kernel", str(barch / "kernel.bin"),
            "-initrd", str(barch / "mupixfs.img"),
            "-serial", "stdio", "-display", "none", "-no-reboot",
        ]
    elif arch == "amd64":
        import shutil
        qemu = shutil.which(os.getenv("QEMU_X86_64") or "qemu-system-x86_64")
        if not qemu:
            sys.exit("FAIL: qemu-system-x86_64 not found")
        cmd = [
            qemu, *accel_args("amd64"), "-M", "q35", "-m", "512M", "-smp", "2",
            *run_amd64.firmware(qemu),
            "-drive", f"format=raw,file={barch / 'mupix-uefi.img'},snapshot=on",
            "-serial", "stdio", "-display", "none", "-no-reboot",
        ]
    else:
        cmd = [
            "qemu-system-riscv64", *accel_args("riscv64"),
            "-M", "virt", "-m", "128M", "-smp", "2",
            "-kernel", str(barch / "kernel-core.bin"),
            "-initrd", str(barch / "initrd" / "mupixfs.img"),
            "-display", "none", "-serial", "stdio", "-no-reboot",
        ]

    if with_nic:
        if arch == "riscv64":
            cmd += ["-device", "virtio-net-device,netdev=n0", "-netdev", "user,id=n0"]
        else:
            cmd += ["-device", "virtio-net-pci,netdev=n0", "-netdev", "user,id=n0"]
    else:
        cmd += ["-nic", "none"]
    return cmd


def filter_async(text):
    kept = []
    for line in text.splitlines(keepends=True):
        cut = min((line.index(p) for p in ASYNC_PREFIXES if p in line), default=len(line))
        kept.append(line[:cut])
    return b"".join(kept)


def drain(vm):
    while select.select([vm.stdout], [], [], 0.0)[0]:
        chunk = os.read(vm.stdout.fileno(), 4096)
        if not chunk:
            break
        sys.stdout.buffer.write(chunk)
        sys.stdout.buffer.flush()
        if any(f in chunk for f in FAILURES):
            sys.exit("FAIL: guest crash/panic in async output")


def exchange(vm, command=b"", timeout_s=45):
    if command:
        drain(vm)
        vm.stdin.write(command + b";echo @'end'@\n")
        vm.stdin.flush()
    buf = bytearray()
    deadline = time.monotonic() + timeout_s
    while True:
        rem = deadline - time.monotonic()
        if rem <= 0 or not select.select([vm.stdout], [], [], rem)[0]:
            sys.exit(f"FAIL: timed out waiting for shell after {command!r}")
        data = os.read(vm.stdout.fileno(), 4096)
        if not data:
            sys.exit(f"FAIL: QEMU exited during {command!r}")
        sys.stdout.buffer.write(data)
        sys.stdout.buffer.flush()
        buf.extend(data)
        if any(f in buf for f in FAILURES):
            sys.exit(f"FAIL: guest failure during {command!r}")
        norm = bytes(buf).replace(b"\r", b"")
        if command:
            out, done, rest = norm.partition(b"@end@")
            if done and b"mupix:/$ " in rest:
                return filter_async(out)
        elif b"mupix:/$ " in norm.partition(b"MUPIX Shell")[2]:
            return norm


def wait_svc_ready(vm, name, old_pid=None):
    deadline = time.monotonic() + 15
    while True:
        out = exchange(vm, b"svcctl status " + name)
        m = re.search(re.escape(name) + rb": state=READY pid=(\d+)", out)
        if m and (old_pid is None or m.group(1) != old_pid):
            return m.group(1)
        if time.monotonic() >= deadline:
            sys.exit(f"FAIL: service {name!r} never became READY")
        time.sleep(0.1)


def wait_nic_bound(vm):
    deadline = time.monotonic() + 15
    pat = (
        rb"^(\d+)\s+\d+\s+(virtio-net)\s+virtio-mmio\s+net\s+\S+\s+BOUND\s+(virtio-net-mmio)\s+(\d+)"
        if arch == "riscv64"
        else rb"^(\d+)\s+\d+\s+(pci-\S+)\s+pci\s+net\s+0*1af4:0*10(?:00|41)\s+BOUND\s+(virtio-net-pci\S*)\s+(\d+)"
    )
    while True:
        rows = exchange(vm, b"drvctl list")
        if re.search(rb"^\d+\s+\d+\s+\S+\s+\S+\s+net\s+\S+\s+KERNEL\s", rows, re.M):
            sys.exit("FAIL: kernel still owns NIC")
        m = re.search(pat, rows, re.M | re.I)
        if m:
            return m.groups()
        if time.monotonic() >= deadline:
            sys.exit("FAIL: VirtIO-Net NIC never bound to drv_virtio_net")
        time.sleep(0.1)


with tempfile.TemporaryDirectory(dir=os.environ["TMPDIR"]) as tmp:
    tmp_path = Path(tmp)
    www_dir = tmp_path / "www"
    www_dir.mkdir()
    httpd, udp_sock, dns_sock, http_port, udp_port, dns_port = start_local_services(www_dir)

    try:
        # Boot 1: Full userspace networking via drv_virtio_net (net.v2) + netsrv (IPC v2)
        print(f"\n=== Boot 1: {arch} VirtIO-Net userspace stack (HTTP={http_port}, UDP={udp_port}, DNS={dns_port}) ===")
        with subprocess.Popen(qemu_cmd(True), stdin=subprocess.PIPE, stdout=subprocess.PIPE) as vm:
            try:
                exchange(vm)
                wait_svc_ready(vm, b"drvmgr")
                net_dev_id, net_dev_name, net_drv_name, net_drv_pid = wait_nic_bound(vm)
                net_pid = wait_svc_ready(vm, b"net")

                cmd = (
                    f"nettest --dns 10.0.2.2:{dns_port} --host mupix.local "
                    f"--expect-ip 10.0.2.2 --http-port {http_port} --udp-port {udp_port}"
                ).encode("ascii")
                out = exchange(vm, cmd, timeout_s=60)
                if b"nettest: PASS" not in out or b"nettest: FAIL" in out:
                    sys.exit("FAIL: nettest failed")
                if b"network server (ring 3, net.v2" not in out:
                    sys.exit("FAIL: nettest did not run over ring-3 netsrv + net.v2")

                ping_out = exchange(vm, b"ping -c 3 10.0.2.2", timeout_s=45)
                if b"0% packet loss" not in ping_out:
                    sys.exit("FAIL: ping through netsrv did not get 0% packet loss")

                http_out = exchange(vm, f"httpget 10.0.2.2 /hello.txt {http_port}".encode("ascii"), timeout_s=45)
                if b"hello from the mupix host web server" not in http_out:
                    sys.exit("FAIL: httpget through netsrv did not receive host payload")

                # Restart netsrv -> new PID, reattaches to drv_virtio_net without losing NIC ownership
                restart_out = exchange(vm, b"svcctl restart net")
                if b"net ok" not in restart_out:
                    sys.exit("FAIL: svcctl restart net failed")
                new_net_pid = wait_svc_ready(vm, b"net", net_pid)
                ping2 = exchange(vm, b"ping -c 2 10.0.2.2", timeout_s=45)
                if b"0% packet loss" not in ping2:
                    sys.exit("FAIL: ping failed after svcctl restart net")

                # Unbind drv_virtio_net -> netsrv must fail closed (-ENODEV), then rebind recovers!
                unbind_out = exchange(vm, b"drvctl unbind " + net_dev_id)
                if b"unbind dev_id=" + net_dev_id + b" ok" not in unbind_out:
                    sys.exit("FAIL: drvctl unbind NIC failed")
                no_nic_ping = exchange(vm, b"ping -c 1 10.0.2.2", timeout_s=30)
                if b"ping: no network device" not in no_nic_ping:
                    sys.exit("FAIL: ping after NIC unbind did not report no network device")

                rebind_out = exchange(vm, b"drvctl rebind " + net_dev_id)
                if b"rebind dev_id=" + net_dev_id + b" ok" not in rebind_out:
                    sys.exit("FAIL: drvctl rebind NIC failed")
                _, _, _, rebound_pid = wait_nic_bound(vm)
                if rebound_pid == net_drv_pid:
                    sys.exit("FAIL: rebound drv_virtio_net did not get a fresh PID")
                ping3 = exchange(vm, b"ping -c 2 10.0.2.2", timeout_s=45)
                if b"0% packet loss" not in ping3:
                    sys.exit("FAIL: ping failed after NIC rebind")
            finally:
                vm.terminate()

        # Boot 2: NIC-less boot must succeed cleanly and report no network device.
        print(f"\n=== Boot 2: {arch} NIC-less boot ===")
        with subprocess.Popen(qemu_cmd(False), stdin=subprocess.PIPE, stdout=subprocess.PIPE) as vm:
            try:
                exchange(vm)
                wait_svc_ready(vm, b"net")
                out = exchange(vm, b"ping -c 1 10.0.2.2", timeout_s=30)
                if b"ping: no network device" not in out:
                    sys.exit("FAIL: NIC-less ping did not report 'ping: no network device'")
            finally:
                vm.terminate()
    finally:
        httpd.shutdown()
        httpd.server_close()
        udp_sock.close()
        dns_sock.close()

print(f"\nPASS: userspace network stack verified in QEMU ({arch})")
PY
