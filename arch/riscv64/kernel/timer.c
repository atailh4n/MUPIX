// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <arch/console.h>
#include <arch/sbi.h>
#include <arch/timer.h>
#include <kernel/time.h>
#include <kernel/sched.h>

/*
 * Periodic 100 Hz S-mode timer.
 *
 * OpenSBI owns mtimecmp in M-mode, so S-mode reads the counter with
 * rdtime and asks for the next interrupt with sbi_set_timer().  The
 * trap arrives as scause = (1 << 63) | 5 once sie.STIE and
 * sstatus.SIE are set.
 *
 * rdtime is only legal in S-mode when mcounteren.TM is set; OpenSBI
 * sets mcounteren for S-mode on QEMU.  The probe below still guards it:
 * if the CSR traps, the trap handler reports the illegal instruction
 * here and we fall back to a counted loop.
 */

static uint64_t timebase = 10000000;
static int time_available = -1;
/*
 * Timer events, shared by every hart's interrupt: this is a count of
 * interrupts, not wall time (with N harts it advances N times per tick
 * period).  Timekeeping anchors on rdtime (time_note_tick_counter), and
 * the scheduler charges tasks per hart; this mirrors i386 SMP.
 */
static uint64_t ticks;

volatile int timer_probe_active;

static uint64_t read_time(void)
{
    uint64_t t = 0;

    asm volatile("rdtime %0" : "=r"(t));
    return t;
}

int timer_handle_illegal(void)
{
    if (!timer_probe_active)
        return 0;
    timer_probe_active = 0;
    time_available = 0;
    return 1;
}

void timer_init(uint64_t timebase_freq)
{
    if (timebase_freq)
        timebase = timebase_freq;

    /*
     * Probe rdtime: if mcounteren.TM is clear this traps, and the trap
     * handler turns it into "unavailable" via timer_handle_illegal().
     */
    timer_probe_active = 1;
    (void)read_time();
    timer_probe_active = 0;
    if (time_available < 0)
        time_available = 1;

    console_puts("[timer] timebase ");
    console_putdec64(timebase);
    console_puts(" Hz, time CSR ");
    if (time_available)
    {
        console_puts("ok, tick ");
    }
    else
        console_puts("unavailable, tick ");
    console_putdec64(TIMER_HZ);
    console_puts(" Hz\n");
}

static void timer_arm(void)
{
    sbi_set_timer(read_time() + timebase / TIMER_HZ);
}

void timer_hart_start(void)
{
    timer_arm();
    asm volatile("csrs sie, %0" : : "r"(1ULL << 5) : "memory");     /* STIE */
}

void timer_enable(void)
{
    int i;

    if (!time_available)
    {
        /* Counted fallback: no interrupts, just terminate in finite time. */
        for (i = 1; i <= TIMER_STOP_TICKS; i++)
        {
            console_puts("[timer] counted tick ");
            console_putdec64((uint64_t)i);
            console_putc('\n');
        }
        sbi_shutdown();
    }

    timer_hart_start();
    asm volatile("csrs sstatus, %0" : : "r"(1ULL << 1) : "memory"); /* SIE  */
}

void timer_tick(void)
{
    __atomic_add_fetch(&ticks, 1, __ATOMIC_RELAXED);
    /* Anchor the monotonic clock's sub-tick fraction to this instant. */
    time_note_tick_counter();

    /*
     * Re-arm (and clear the pending S-mode timer bit) BEFORE handing the
     * tick to the scheduler: sched_tick() may context-switch away, and
     * the tail of this handler would then not run until this task is
     * resumed much later, leaving the timer dead.
     */
    timer_arm();

    /* Charge the running task and preempt it when its slice expires. */
    sched_tick();
}

uint64_t timer_frequency(void)
{
    return timebase;
}

uint64_t timer_ticks(void)
{
    return __atomic_load_n(&ticks, __ATOMIC_RELAXED);
}
