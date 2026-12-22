// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_CONFIG_H
#define KERNEL_CONFIG_H

/*
 * Debug build master switch (PROFILE=debug sets ENABLE_DEBUG=1).
 *
 * Debug output is a set of categories, not an ad-hoc console_puts() in the
 * middle of a subsystem: a call site is wrapped in KDEBUG_<CATEGORY>() and
 * the whole statement disappears from a normal build.  Categories default
 * to the master switch and can be overridden individually
 * (-DCONFIG_DEBUG_MEMMAP=0).
 */
#ifndef CONFIG_DEBUG
#define CONFIG_DEBUG 0
#endif
#ifndef CONFIG_DEBUG_MEMMAP
#define CONFIG_DEBUG_MEMMAP CONFIG_DEBUG
#endif
#ifndef CONFIG_DEBUG_KMALLOC
#define CONFIG_DEBUG_KMALLOC CONFIG_DEBUG
#endif
#ifndef CONFIG_DEBUG_PCI
#define CONFIG_DEBUG_PCI CONFIG_DEBUG
#endif
#ifndef CONFIG_DEBUG_BOOT
#define CONFIG_DEBUG_BOOT CONFIG_DEBUG
#endif
#ifndef CONFIG_DEBUG_SCHED
#define CONFIG_DEBUG_SCHED CONFIG_DEBUG
#endif

/*
 * Probe points (kprobes-like): CONFIG_PROBES compiles a small in-kernel
 * registry and ring buffer; user/probe controls it through SYS_PROBE.
 * The debug profile enables it; a normal kernel compiles probe_emit() to
 * nothing.
 */
#ifndef CONFIG_PROBES
#define CONFIG_PROBES 0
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

/* Optional scheduler demonstration. Session selection belongs to userspace. */
#ifndef CONFIG_DAG_DEMO
#define CONFIG_DAG_DEMO 0
#endif

#endif
