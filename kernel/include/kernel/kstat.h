// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef KERNEL_KSTAT_H
#define KERNEL_KSTAT_H

#include <stdint.h>

/*
 * Kernel object counters (G3: "no leaks").
 *
 * Every long-lived kernel object type that is refcounted or cached gets a
 * counter here.  A test asserts that each counter is back at its baseline
 * when it finishes; a non-zero delta is a leak.  Counters are global and
 * atomic because objects are created and destroyed on any CPU.
 *
 * Adding a counter: add the enum value and the name in kernel/utility/
 * kstat.c.  Never renumber an existing value (guest tests print names).
 */
typedef enum kstat_id {
    KSTAT_CRED_LIVE = 0, /* live cred_t objects (Auth-A A2) */
    KSTAT_ACL_LIVE,      /* live acl_t objects (Auth-A A4) */
    KSTAT_TOKEN_LIVE,    /* live credential tokens (Auth-A A9) */
    KSTAT_ID_COUNT
} kstat_id_t;

/* Add @delta (negative to release) to counter @id; out-of-range is ignored. */
void kstat_add(kstat_id_t id, int64_t delta);

/* Current value of @id (0 for an out-of-range id). */
int64_t kstat_read(kstat_id_t id);

/* Stable counter name ("cred_live", ...), or "?" for an invalid id. */
const char *kstat_name(kstat_id_t id);

#endif /* KERNEL_KSTAT_H */
