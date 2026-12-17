/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_CONFIG_H
#define KERNEL_CONFIG_H

#ifndef CONFIG_KMSG
#define CONFIG_KMSG 1
#endif

/*
 * Exec tracing: when 1, a failed execve() prints the path (or the ELF
 * error) on the console.  Off by default: the shell already reports
 * "command not found" and the kernel line would interleave with its
 * prompt.  Enable for debugging a loader problem.
 */
#ifndef CONFIG_EXEC_TRACE
#define CONFIG_EXEC_TRACE 0
#endif

/*
 * Exit tracing: when 1, every process exit prints its status.  Off by
 * default because every external command is a fork+exec+exit; only the
 * init process's exit is always reported (see sys_exit).
 */
#ifndef CONFIG_EXIT_TRACE
#define CONFIG_EXIT_TRACE 0
#endif

/*
 * Boot demos.  The DAG scheduler demo and the display-server session are
 * development demonstrations, not boot steps: they print a lot and the
 * display demo takes over the session (and powers the machine off at the
 * end).  Off by default; `make ENABLE_DAG_DEMO=1` or
 * `make ENABLE_DISPLAY_DEMO=1` brings them back.
 */
#ifndef CONFIG_DAG_DEMO
#define CONFIG_DAG_DEMO 0
#endif

#ifndef CONFIG_DISPLAY_DEMO
#define CONFIG_DISPLAY_DEMO 0
#endif

/*
 * Kernel network driver ownership.
 *
 * One NIC has one driver.  On riscv64 the user-space network server
 * (user/netsrv) can drive virtio-mmio from ring 3, so the kernel gives the
 * NIC up by default: it still publishes /devices/virtio-net, but does not
 * run the handshake or register a netdev, and netsrv owns the device.  The
 * kernel's own ping then reports "no network device" - use nettest, which
 * goes through the server.
 *
 * On i386 the transport is virtio-pci and virtio_pci needs PCI config
 * space (ports 0xCF8/0xCFC), which ring 3 does not have, so the kernel
 * keeps the NIC and netsrv exits with a message.
 *
 * `make ENABLE_KERNEL_NET=0` / `=1` overrides the per-arch default.
 */
#ifndef CONFIG_KERNEL_NET
#define CONFIG_KERNEL_NET 1
#endif

#endif
