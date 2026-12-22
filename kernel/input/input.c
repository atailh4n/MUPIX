// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/input.h>

#include <kernel/errno.h>
#include <kernel/keymap.h>
#include <kernel/sched.h>
#include <kernel/time.h>

#include <arch/spinlock.h>

#include <string.h>

/*
 * Kernel Unified Input Event Queue (MUPIX 0.7-G).
 *
 * LOCKING:
 *   input_lock is an IRQ-safe spinlock protecting the event ring, modifier
 *   state, PS/2 decoder, and fallback console byte ring.  Wait queue order:
 *     input_lock -> sched_state_lock
 *   identical to endpoint_lock and device_lock.
 */

#define INPUT_FALLBACK_BYTES 64u
#define INPUT_USER_GRACE_NS  (500ULL * 1000000ULL)

static spinlock_t input_lock = SPINLOCK_INIT;
static mupix_input_event_t input_ring[MUPIX_INPUT_RING_CAP];
static uint32_t input_head;
static uint32_t input_tail;
static uint32_t input_seq;
static uint16_t input_modifiers;
static wait_queue_t input_waiters = WAIT_QUEUE_INIT;

static ps2_scancode_decoder_t ps2_dec;
static input_poll_fn_t input_poll_cb;

/* Userspace input reader ownership tracking (avoids stealing from consrv). */
static uint32_t input_active_readers;
static uint64_t input_last_user_read_ns;

/* Early-boot / emergency console byte fallback ring (multi-byte ESC seqs). */
static uint8_t fb_ring[INPUT_FALLBACK_BYTES];
static uint32_t fb_head;
static uint32_t fb_tail;

void input_reset(void)
{
    uint32_t irq;
    spin_lock_irqsave(&input_lock, &irq);
    memset(input_ring, 0, sizeof(input_ring));
    input_head = 0;
    input_tail = 0;
    input_seq = 0;
    input_modifiers = 0;
    input_waiters = (wait_queue_t)WAIT_QUEUE_INIT;
    ps2_decoder_reset(&ps2_dec);
    input_poll_cb = NULL;
    input_active_readers = 0;
    input_last_user_read_ns = 0;
    fb_head = 0;
    fb_tail = 0;
    spin_unlock_irqrestore(&input_lock, irq);
}

void input_register_poll(input_poll_fn_t fn)
{
    uint32_t irq;
    spin_lock_irqsave(&input_lock, &irq);
    input_poll_cb = fn;
    spin_unlock_irqrestore(&input_lock, irq);
}

static void update_modifiers_locked(uint16_t code, int32_t value)
{
    const int down = (value != MUPIX_KEY_RELEASE);
    uint16_t bit = 0;

    switch (code)
    {
    case MUPIX_KEY_LEFTSHIFT:  bit = MUPIX_MOD_LSHIFT; break;
    case MUPIX_KEY_RIGHTSHIFT: bit = MUPIX_MOD_RSHIFT; break;
    case MUPIX_KEY_LEFTCTRL:   bit = MUPIX_MOD_LCTRL;  break;
    case MUPIX_KEY_RIGHTCTRL:  bit = MUPIX_MOD_RCTRL;  break;
    case MUPIX_KEY_LEFTALT:    bit = MUPIX_MOD_LALT;   break;
    case MUPIX_KEY_RIGHTALT:   bit = MUPIX_MOD_RALT;   break;
    case MUPIX_KEY_LEFTMETA:   bit = MUPIX_MOD_LMETA;  break;
    case MUPIX_KEY_RIGHTMETA:  bit = MUPIX_MOD_RMETA;  break;
    case MUPIX_KEY_CAPSLOCK:
        if (value == MUPIX_KEY_PRESS)
            input_modifiers ^= MUPIX_MOD_CAPS;
        return;
    default:
        return;
    }

    if (down)
        input_modifiers |= bit;
    else
        input_modifiers &= (uint16_t)~bit;
}

void input_push_event(uint16_t device_id, uint16_t type, uint16_t code,
                      int32_t value)
{
    sched_task_t *to_wake[8];
    uint32_t wake_count = 0;
    uint32_t irq;

    if (type == MUPIX_EV_SYN)
        return;

    const uint64_t ts = time_monotonic_ns();

    spin_lock_irqsave(&input_lock, &irq);
    if (type == MUPIX_EV_KEY)
        update_modifiers_locked(code, value);

    const uint32_t next = (input_head + 1u) % MUPIX_INPUT_RING_CAP;
    if (next == input_tail)
    {
        /* Ring full: drop oldest event so fresh input never stalls. */
        input_tail = (input_tail + 1u) % MUPIX_INPUT_RING_CAP;
    }

    mupix_input_event_t *ev = &input_ring[input_head];
    ev->timestamp_ns = ts;
    ev->seq = ++input_seq;
    ev->device_id = device_id;
    ev->type = type;
    ev->code = code;
    ev->modifiers = input_modifiers;
    ev->value = value;
    ev->flags = 0;
    ev->reserved = 0;
    input_head = next;

    sched_task_t *w;
    while (wake_count < 8u && (w = sched_wq_pop(&input_waiters)) != NULL)
        to_wake[wake_count++] = w;
    spin_unlock_irqrestore(&input_lock, irq);

    for (uint32_t i = 0; i < wake_count; i++)
        sched_wake(to_wake[i], 0);
}

void input_feed_ps2_scancode(uint16_t device_id, uint8_t scancode)
{
    uint16_t code = 0;
    int32_t value = 0;
    uint32_t irq;
    int ready;

    spin_lock_irqsave(&input_lock, &irq);
    ready = ps2_decoder_feed(&ps2_dec, scancode, &code, &value);
    spin_unlock_irqrestore(&input_lock, irq);

    if (ready)
        input_push_event(device_id, MUPIX_EV_KEY, code, value);
}

static void invoke_poll_hook(void)
{
    input_poll_fn_t fn;
    uint32_t irq;

    spin_lock_irqsave(&input_lock, &irq);
    fn = input_poll_cb;
    spin_unlock_irqrestore(&input_lock, irq);

    if (fn)
        fn();
}

int input_read_events(mupix_input_event_t *out, uint32_t max,
                      uint32_t timeout_ms)
{
    uint32_t wait_ticks = 0;
    uint32_t irq;

    if (!out || max == 0)
        return -EINVAL;

    if (timeout_ms != 0 && timeout_ms != MUPIX_INPUT_WAIT_INFINITE)
    {
        const uint32_t sec = timeout_ms / 1000u;
        const uint32_t rem_ms = timeout_ms % 1000u;
        uint64_t ticks = 0;
        if (time_timespec_to_ticks((int64_t)sec,
                                   (int64_t)(rem_ms * 1000000u), &ticks) != 0)
            return -EINVAL;
        wait_ticks = ticks == 0 ? 1u : (uint32_t)ticks;
    }

    spin_lock_irqsave(&input_lock, &irq);
    input_active_readers++;
    input_last_user_read_ns = time_monotonic_ns();
    spin_unlock_irqrestore(&input_lock, irq);

    int rc = 0;
    for (;;)
    {
        invoke_poll_hook();

        spin_lock_irqsave(&input_lock, &irq);
        input_last_user_read_ns = time_monotonic_ns();

        uint32_t count = 0;
        while (count < max && input_tail != input_head)
        {
            out[count++] = input_ring[input_tail];
            input_tail = (input_tail + 1u) % MUPIX_INPUT_RING_CAP;
        }

        if (count > 0)
        {
            spin_unlock_irqrestore(&input_lock, irq);
            rc = (int)count;
            break;
        }

        if (timeout_ms == 0)
        {
            spin_unlock_irqrestore(&input_lock, irq);
            rc = -EAGAIN;
            break;
        }

        if (timeout_ms == MUPIX_INPUT_WAIT_INFINITE)
        {
            /* If a polled backend is registered, wake periodically to poll. */
            if (input_poll_cb)
                sched_block_timeout(&input_waiters, 2u);
            else
                sched_block_prepare(&input_waiters);
        }
        else
        {
            sched_block_timeout(&input_waiters, wait_ticks);
        }
        spin_unlock_irqrestore(&input_lock, irq);

        const int wst = sched_block_finish();
        if (wst == -ETIMEDOUT &&
            !(timeout_ms == MUPIX_INPUT_WAIT_INFINITE && input_poll_cb))
        {
            rc = -ETIMEDOUT;
            break;
        }
    }

    spin_lock_irqsave(&input_lock, &irq);
    if (input_active_readers > 0)
        input_active_readers--;
    input_last_user_read_ns = time_monotonic_ns();
    spin_unlock_irqrestore(&input_lock, irq);

    return rc;
}

/* Push translated fallback bytes into the emergency console ring. */
static void fb_push_locked(const uint8_t *bytes, int n)
{
    if (n <= 0)
        return;
    const uint32_t used = (fb_head + INPUT_FALLBACK_BYTES - fb_tail) %
                          INPUT_FALLBACK_BYTES;
    const uint32_t free_sp = INPUT_FALLBACK_BYTES - 1u - used;
    if ((uint32_t)n > free_sp)
        return;
    for (int i = 0; i < n; i++)
    {
        fb_ring[fb_head] = bytes[i];
        fb_head = (fb_head + 1u) % INPUT_FALLBACK_BYTES;
    }
}

char input_console_getc(void)
{
    uint32_t irq;
    char ch = 0;

    invoke_poll_hook();

    const uint64_t now = time_monotonic_ns();

    spin_lock_irqsave(&input_lock, &irq);

    /*
     * When a userspace input consumer (consrv/inputsrv) is active, never steal
     * hardware key events into the kernel fallback byte path.
     */
    if (input_active_readers > 0 ||
        (input_last_user_read_ns != 0 && now >= input_last_user_read_ns &&
         (now - input_last_user_read_ns) < INPUT_USER_GRACE_NS))
    {
        spin_unlock_irqrestore(&input_lock, irq);
        return 0;
    }

    while (fb_tail == fb_head && input_tail != input_head)
    {
        const mupix_input_event_t ev = input_ring[input_tail];
        input_tail = (input_tail + 1u) % MUPIX_INPUT_RING_CAP;

        uint8_t bytes[INPUT_KEY_MAX];
        int n = input_event_to_bytes_mod(ev.type, ev.code,
                                         (uint32_t)ev.value, ev.modifiers,
                                         bytes);
        if (n > 0)
            fb_push_locked(bytes, n);
    }

    if (fb_tail != fb_head)
    {
        ch = (char)fb_ring[fb_tail];
        fb_tail = (fb_tail + 1u) % INPUT_FALLBACK_BYTES;
    }
    spin_unlock_irqrestore(&input_lock, irq);
    return ch;
}

uint16_t input_get_modifiers(void)
{
    uint32_t irq;
    spin_lock_irqsave(&input_lock, &irq);
    const uint16_t m = input_modifiers;
    spin_unlock_irqrestore(&input_lock, irq);
    return m;
}
