/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef __ARCH_RISCV64_TIMER_H
#define __ARCH_RISCV64_TIMER_H

#include <stdint.h>

/*
 * S-mode timer: the `time` CSR for reading the counter and the SBI TIME
 * extension for programming the next event (the actual mtimecmp lives in
 * M-mode behind OpenSBI).
 */

#define TIMER_HZ        100
#define TIMER_STOP_TICKS 20   /* calibration probe length, in ticks */

/* Set in timer_init() around the first rdtime, so the trap handler can
 * turn an illegal-instruction fault into "time CSR unavailable". */
extern volatile int timer_probe_active;

void timer_init(uint64_t timebase_freq);
void timer_enable(void);

/*
 * timer_hart_start - Arm this hart's timer and unmask STIE
 *
 * The per-hart half of timer_enable(), used by the AP entry: each hart has
 * its own mtimecmp behind SBI, so every hart must arm its own timer.  The
 * caller still enables sstatus.SIE.
 */
void timer_hart_start(void);

/* Called from the trap handler on an S-mode timer interrupt. */
void timer_tick(int from_user);

/* Timer frequency in Hz (from the device tree). */
uint64_t timer_frequency(void);

uint64_t timer_ticks(void);

/*
 * Called from the trap handler for an illegal instruction.  Returns 1
 * when the fault came from the rdtime probe (the handler then resumes),
 * 0 otherwise.
 */
int timer_handle_illegal(void);

#endif /* __ARCH_RISCV64_TIMER_H */
