// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/kstat.h>

/*
 * Global object counters (kernel/include/kernel/kstat.h).
 *
 * Plain signed 64-bit cells touched only through the compiler's atomic
 * builtins: increments are relaxed because a counter is a diagnostic
 * total, not a synchronization point.
 */
static int64_t kstat_counters[KSTAT_ID_COUNT];

static const char *const kstat_names[KSTAT_ID_COUNT] = {
    [KSTAT_CRED_LIVE] = "cred_live",
    [KSTAT_ACL_LIVE] = "acl_live",
    [KSTAT_TOKEN_LIVE] = "token_live",
};

void kstat_add(kstat_id_t id, int64_t delta)
{
    if ((unsigned)id >= (unsigned)KSTAT_ID_COUNT)
        return;
    __atomic_add_fetch(&kstat_counters[id], delta, __ATOMIC_RELAXED);
}

int64_t kstat_read(kstat_id_t id)
{
    if ((unsigned)id >= (unsigned)KSTAT_ID_COUNT)
        return 0;
    return __atomic_load_n(&kstat_counters[id], __ATOMIC_RELAXED);
}

const char *kstat_name(kstat_id_t id)
{
    if ((unsigned)id >= (unsigned)KSTAT_ID_COUNT)
        return "?";
    return kstat_names[id];
}
