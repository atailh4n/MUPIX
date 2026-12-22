// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_PERCPU_H
#define ARCH_PERCPU_H

#include <stdint.h>

typedef struct percpu
{
    uint32_t index;
    int      need_resched;
} percpu_t;

percpu_t *this_cpu(void);

#endif /* ARCH_PERCPU_H */
