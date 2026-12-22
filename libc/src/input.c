// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <input.h>
#include <stdint.h>

extern uintptr_t syscall(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c);

int input_read(mupix_input_event_t *buf, unsigned int max, uint32_t timeout_ms)
{
    return (int)syscall(107, (uintptr_t)buf, (uintptr_t)max,
                        (uintptr_t)timeout_ms);
}
