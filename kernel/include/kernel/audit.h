// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_AUDIT_H
#define KERNEL_AUDIT_H

#include <stdint.h>

/*
 * Kernel audit records (plan 00 L12).
 *
 * klog_audit() emits a structured kernel record for a security-relevant
 * event and rate limits the audit event IDs (log_event_is_audit) to one
 * record per second and sender.  The real implementation lives in
 * kernel/utility/kaudit.c and is part of the kernel build only; host tests
 * compile individual kernel sources without the kernel log, so the call
 * compiles away.  CONFIG_KLOG_AUDIT is a kernel-build flag.
 *
 * The no-op is a macro on purpose: it keeps <log.h> (and its event IDs)
 * out of host test include paths that only compile a single kernel source.
 */
#if defined(CONFIG_KLOG_AUDIT) && CONFIG_KLOG_AUDIT

#include <log.h>

void klog_audit(uint16_t event_id, int32_t error, const char *component,
                const char *fmt, ...);

#else

#define klog_audit(...) ((void)0)

#endif

#endif /* KERNEL_AUDIT_H */
