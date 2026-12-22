// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#define _POSIX_C_SOURCE 200809L

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * Real-code host test suite for MUPIX 0.7-G Unified Input Event Subsystem.
 *
 * Compiles and links the REAL:
 *   - kernel/input/input.c
 *   - kernel/input/ps2_scancode.c
 *   - kernel/input/keymap.c
 *   - kernel/time/time_math.c
 *   - libc/src/keymap.c
 *
 * Proves:
 *   1. PS/2 Set-1 and VirtIO-Input backends emit 100% identical canonical
 *      (type, code, value, modifiers) mupix_input_event_t events.
 *   2. Userspace keyboard layout selection (us, trq, de) translates the exact
 *      same raw event stream into US QWERTY, Turkish Q UTF-8 + AltGr, and
 *      German QWERTZ outputs without touching the kernel.
 *   3. Ring wrap, poll-hook integration, blocking pthread wakeup/timeout, and
 *      emergency kernel fallback vs non-stealing while userspace reader active.
 */

#include <kernel/errno.h>
#include <kernel/input.h>
#include <kernel/keymap.h>
#include <kernel/sched.h>
#include <kernel/time.h>

/* Prevent libc/include/input.h from redeclaring kernel/input.h ABI types. */
#define _MUPIX_INPUT_H
#define INPUT_SERVICE_NAME "input"
#define INPUT_IPC_PROTO    0x494E5001u
#include <keymap.h>

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_BEGIN(name) printf("Testing: %s...\n", name)

#define TEST_ASSERT(cond, msg) \
    do { \
        if (cond) { \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s (line %d)\n", msg, __LINE__); \
            tests_failed++; \
        } \
    } while (0)

#define TEST_ASSERT_EQ(a, b, msg) \
    do { \
        long long _va = (long long)(a); \
        long long _vb = (long long)(b); \
        if (_va == _vb) { \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s (got %lld, expected %lld, line %d)\n", \
                   msg, _va, _vb, __LINE__); \
            tests_failed++; \
        } \
    } while (0)

/* ------------------------------------------------------------------ */
/* Monotonic clock & pthread wait-queue stubs for kernel/input/input.c */
/* ------------------------------------------------------------------ */

static uint64_t g_fake_now_ns = 1000000000ULL;

uint64_t time_monotonic_ns(void)
{
    return __atomic_load_n(&g_fake_now_ns, __ATOMIC_ACQUIRE);
}

typedef struct host_wait_slot
{
    sched_task_t   *task;
    wait_queue_t   *wq;
    int             woken;
    int             status;
    uint32_t        timeout_ticks;
    int             has_timeout;
    pthread_cond_t  cv;
} host_wait_slot_t;

#define MAX_WAITERS 8
static pthread_mutex_t g_wq_mtx = PTHREAD_MUTEX_INITIALIZER;
static host_wait_slot_t g_waiters[MAX_WAITERS];
static _Thread_local sched_task_t *g_cur_task = NULL;

sched_task_t *sched_get_current(void) { return g_cur_task; }

static host_wait_slot_t *find_slot_locked(sched_task_t *t)
{
    int empty = -1;
    for (int i = 0; i < MAX_WAITERS; i++)
    {
        if (g_waiters[i].task == t)
            return &g_waiters[i];
        if (!g_waiters[i].task && empty < 0)
            empty = i;
    }
    if (empty >= 0)
    {
        g_waiters[empty].task = t;
        pthread_cond_init(&g_waiters[empty].cv, NULL);
        return &g_waiters[empty];
    }
    abort();
}

static void wq_push_locked(wait_queue_t *wq, sched_task_t *t)
{
    t->wait_next = NULL;
    if (!wq->tail)
        wq->head = wq->tail = t;
    else
    {
        wq->tail->wait_next = t;
        wq->tail = t;
    }
}

static void wq_remove_locked(wait_queue_t *wq, sched_task_t *t)
{
    sched_task_t *prev = NULL;
    for (sched_task_t *c = wq->head; c; prev = c, c = c->wait_next)
    {
        if (c == t)
        {
            if (prev)
                prev->wait_next = c->wait_next;
            else
                wq->head = c->wait_next;
            if (wq->tail == c)
                wq->tail = prev;
            c->wait_next = NULL;
            return;
        }
    }
}

void sched_block_prepare(wait_queue_t *wq)
{
    sched_task_t *cur = sched_get_current();
    pthread_mutex_lock(&g_wq_mtx);
    host_wait_slot_t *s = find_slot_locked(cur);
    s->wq = wq;
    s->woken = 0;
    s->status = 0;
    s->has_timeout = 0;
    s->timeout_ticks = 0;
    wq_push_locked(wq, cur);
    pthread_mutex_unlock(&g_wq_mtx);
}

void sched_block_timeout(wait_queue_t *wq, uint32_t ticks)
{
    sched_task_t *cur = sched_get_current();
    pthread_mutex_lock(&g_wq_mtx);
    host_wait_slot_t *s = find_slot_locked(cur);
    s->wq = wq;
    s->woken = 0;
    s->status = 0;
    s->has_timeout = 1;
    s->timeout_ticks = ticks;
    wq_push_locked(wq, cur);
    pthread_mutex_unlock(&g_wq_mtx);
}

sched_task_t *sched_wq_pop(wait_queue_t *wq)
{
    pthread_mutex_lock(&g_wq_mtx);
    sched_task_t *t = wq->head;
    if (t)
    {
        wq->head = t->wait_next;
        if (!wq->head)
            wq->tail = NULL;
        t->wait_next = NULL;
    }
    pthread_mutex_unlock(&g_wq_mtx);
    return t;
}

void sched_wake(sched_task_t *t, int status)
{
    if (!t)
        return;
    pthread_mutex_lock(&g_wq_mtx);
    host_wait_slot_t *s = find_slot_locked(t);
    s->woken = 1;
    s->status = status;
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&g_wq_mtx);
}

int sched_block_finish(void)
{
    sched_task_t *cur = sched_get_current();
    pthread_mutex_lock(&g_wq_mtx);
    host_wait_slot_t *s = find_slot_locked(cur);
    while (!s->woken)
    {
        if (s->has_timeout)
        {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            uint64_t ns = (uint64_t)s->timeout_ticks * 10ULL * 1000000ULL;
            ts.tv_sec += (time_t)(ns / 1000000000ULL);
            ts.tv_nsec += (long)(ns % 1000000000ULL);
            if (ts.tv_nsec >= 1000000000L)
            {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            int rc = pthread_cond_timedwait(&s->cv, &g_wq_mtx, &ts);
            if (rc != 0 && !s->woken)
            {
                wq_remove_locked(s->wq, cur);
                s->woken = 1;
                s->status = -ETIMEDOUT;
                break;
            }
        }
        else
        {
            pthread_cond_wait(&s->cv, &g_wq_mtx);
        }
    }
    int st = s->status;
    s->wq = NULL;
    pthread_mutex_unlock(&g_wq_mtx);
    return st;
}

/* ------------------------------------------------------------------ */
/* Test 1: PS/2 Set-1 and VirtIO-Input produce IDENTICAL key events    */
/* ------------------------------------------------------------------ */

static void test_backend_parity(void)
{
    TEST_BEGIN("PS/2 Set-1 and VirtIO-Input produce identical canonical events");

    TEST_ASSERT_EQ(sizeof(mupix_input_event_t), 32u,
                   "mupix_input_event_t ABI size == 32 bytes");

    /*
     * Feed a rich sequence through PS/2 Set 1 (including 0xE0 extended keys,
     * Right-Alt/AltGr, Right-Ctrl, arrows, Delete, CapsLock, and 0xE1 Pause
     * prefix that must be absorbed cleanly without desyncing).
     */
    static const uint8_t ps2_bytes[] = {
        0x2A,             /* LSHIFT press */
        0x1E, 0x9E,       /* KEY_A press/release */
        0xAA,             /* LSHIFT release */
        0x3A, 0xBA,       /* CAPSLOCK press/release */
        0x17, 0x97,       /* KEY_I press/release */
        0x3A, 0xBA,       /* CAPSLOCK toggle off */
        0xE0, 0x48, 0xE0, 0xC8, /* KEY_UP press/release */
        0xE0, 0x50, 0xE0, 0xD0, /* KEY_DOWN press/release */
        0xE0, 0x4B, 0xE0, 0xCB, /* KEY_LEFT press/release */
        0xE0, 0x4D, 0xE0, 0xCD, /* KEY_RIGHT press/release */
        0xE0, 0x38,       /* RIGHTALT (AltGr) press */
        0x10, 0x90,       /* KEY_Q press/release */
        0xE0, 0xB8,       /* RIGHTALT release */
        0xE0, 0x1D,       /* RIGHTCTRL press */
        0x2E, 0xAE,       /* KEY_C press/release */
        0xE0, 0x9D,       /* RIGHTCTRL release */
        0xE1, 0x1D, 0x45, /* Pause prefix (3 bytes) - absorbed cleanly */
        0xE0, 0x53, 0xE0, 0xD3, /* KEY_DELETE press/release */
    };

    typedef struct { uint16_t code; int32_t val; } v_ev_t;
    static const v_ev_t virtio_seq[] = {
        { MUPIX_KEY_LEFTSHIFT,  1 },
        { MUPIX_KEY_A,          1 }, { MUPIX_KEY_A,          0 },
        { MUPIX_KEY_LEFTSHIFT,  0 },
        { MUPIX_KEY_CAPSLOCK,   1 }, { MUPIX_KEY_CAPSLOCK,   0 },
        { MUPIX_KEY_I,          1 }, { MUPIX_KEY_I,          0 },
        { MUPIX_KEY_CAPSLOCK,   1 }, { MUPIX_KEY_CAPSLOCK,   0 },
        { MUPIX_KEY_UP,         1 }, { MUPIX_KEY_UP,         0 },
        { MUPIX_KEY_DOWN,       1 }, { MUPIX_KEY_DOWN,       0 },
        { MUPIX_KEY_LEFT,       1 }, { MUPIX_KEY_LEFT,       0 },
        { MUPIX_KEY_RIGHT,      1 }, { MUPIX_KEY_RIGHT,      0 },
        { MUPIX_KEY_RIGHTALT,   1 },
        { MUPIX_KEY_Q,          1 }, { MUPIX_KEY_Q,          0 },
        { MUPIX_KEY_RIGHTALT,   0 },
        { MUPIX_KEY_RIGHTCTRL,  1 },
        { MUPIX_KEY_C,          1 }, { MUPIX_KEY_C,          0 },
        { MUPIX_KEY_RIGHTCTRL,  0 },
        { MUPIX_KEY_DELETE,     1 }, { MUPIX_KEY_DELETE,     0 },
    };
    const int expected_n = (int)(sizeof(virtio_seq) / sizeof(virtio_seq[0]));

    mupix_input_event_t ps2_out[64];
    mupix_input_event_t vio_out[64];

    input_reset();
    for (size_t i = 0; i < sizeof(ps2_bytes); i++)
        input_feed_ps2_scancode(MUPIX_INPUT_DEV_PS2, ps2_bytes[i]);
    const int n_ps2 = input_read_events(ps2_out, 64, 0);

    input_reset();
    for (int i = 0; i < expected_n; i++)
        input_push_event(MUPIX_INPUT_DEV_VIRTIO, MUPIX_EV_KEY,
                         virtio_seq[i].code, virtio_seq[i].val);
    const int n_vio = input_read_events(vio_out, 64, 0);

    TEST_ASSERT_EQ(n_ps2, expected_n, "PS/2 emitted exact expected event count");
    TEST_ASSERT_EQ(n_vio, expected_n, "VirtIO-Input emitted exact expected event count");

    int mismatches = 0;
    for (int i = 0; i < expected_n && i < n_ps2 && i < n_vio; i++)
    {
        if (ps2_out[i].type != vio_out[i].type ||
            ps2_out[i].code != vio_out[i].code ||
            ps2_out[i].value != vio_out[i].value ||
            ps2_out[i].modifiers != vio_out[i].modifiers)
            mismatches++;
    }
    TEST_ASSERT_EQ(mismatches, 0,
                   "PS/2 and VirtIO-Input events match 100% in (type, code, value, modifiers)");
    TEST_ASSERT_EQ(ps2_out[0].device_id, MUPIX_INPUT_DEV_PS2, "PS/2 source id tagged");
    TEST_ASSERT_EQ(vio_out[0].device_id, MUPIX_INPUT_DEV_VIRTIO, "VirtIO source id tagged");
}

/* ------------------------------------------------------------------ */
/* Test 2: Userspace layout selection (us, trq UTF-8 + AltGr, de)      */
/* ------------------------------------------------------------------ */

static int feed_key(mupix_keymap_state_t *km, uint16_t code, uint16_t mods,
                    uint8_t out[MUPIX_KEYMAP_OUT_MAX])
{
    mupix_input_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.seq = 1;
    ev.type = MUPIX_EV_KEY;
    ev.code = code;
    ev.value = MUPIX_KEY_PRESS;
    ev.modifiers = mods;
    return mupix_keymap_translate(km, &ev, out);
}

static int eq_bytes(const uint8_t *buf, int len, const char *str)
{
    const size_t slen = strlen(str);
    return len == (int)slen && memcmp(buf, str, slen) == 0;
}

static void test_userspace_layouts(void)
{
    TEST_BEGIN("Userspace keyboard layouts (us, trq Turkish Q UTF-8/AltGr, de QWERTZ)");

    mupix_keymap_state_t km;
    uint8_t out[MUPIX_KEYMAP_OUT_MAX];

    TEST_ASSERT_EQ(mupix_keymap_init(&km, "us"), 0, "init layout 'us'");
    TEST_ASSERT(strcmp(mupix_keymap_get_layout(&km), "us") == 0, "active layout == us");
    TEST_ASSERT_EQ(mupix_keymap_set_layout(&km, "klingon"), -1,
                   "unknown layout rejected cleanly");
    TEST_ASSERT(strcmp(mupix_keymap_get_layout(&km), "us") == 0,
                "failed set preserves active layout");

    /* US QWERTY */
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_I, 0, out), "i"), "us: KEY_I -> 'i'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_2, MUPIX_MOD_LSHIFT, out), "@"),
                "us: Shift+2 -> '@'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_LEFTBRACE, 0, out), "["),
                "us: KEY_LEFTBRACE -> '['");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_Y, 0, out), "y"), "us: KEY_Y -> 'y'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_Z, 0, out), "z"), "us: KEY_Z -> 'z'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_UP, 0, out), "\x1b[A"),
                "us: KEY_UP -> ESC [ A");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_DELETE, 0, out), "\x1b[3~"),
                "us: KEY_DELETE -> ESC [ 3 ~");
    TEST_ASSERT_EQ(feed_key(&km, MUPIX_KEY_C, MUPIX_MOD_LCTRL, out), 1, "us: Ctrl+C len==1");
    TEST_ASSERT_EQ(out[0], 3u, "us: Ctrl+C -> 0x03");

    /* Live switch in userspace to Turkish Q ('trq') -> same keycodes, Turkish Q UTF-8! */
    TEST_ASSERT_EQ(mupix_keymap_set_layout(&km, "trq"), 0, "switch layout -> 'trq'");
    TEST_ASSERT(strcmp(mupix_keymap_get_layout(&km), "trq") == 0, "active layout == trq");

    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_I, 0, out), "\xc4\xb1"),
                "trq: KEY_I -> 'ı' (UTF-8 C4 B1)");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_I, MUPIX_MOD_LSHIFT, out), "I"),
                "trq: Shift+KEY_I -> 'I'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_I, MUPIX_MOD_CAPS, out), "I"),
                "trq: CapsLock+KEY_I -> 'I'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_APOSTROPHE, 0, out), "i"),
                "trq: KEY_APOSTROPHE -> 'i'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_APOSTROPHE, MUPIX_MOD_LSHIFT, out), "\xc4\xb0"),
                "trq: Shift+KEY_APOSTROPHE -> 'İ' (UTF-8 C4 B0)");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_APOSTROPHE, MUPIX_MOD_CAPS, out), "\xc4\xb0"),
                "trq: CapsLock+KEY_APOSTROPHE -> 'İ'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_LEFTBRACE, 0, out), "\xc4\x9f"),
                "trq: KEY_LEFTBRACE -> 'ğ'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_LEFTBRACE, MUPIX_MOD_RSHIFT, out), "\xc4\x9e"),
                "trq: Shift+KEY_LEFTBRACE -> 'Ğ'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_RIGHTBRACE, 0, out), "\xc3\xbc"),
                "trq: KEY_RIGHTBRACE -> 'ü'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_SEMICOLON, 0, out), "\xc5\x9f"),
                "trq: KEY_SEMICOLON -> 'ş'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_COMMA, 0, out), "\xc3\xb6"),
                "trq: KEY_COMMA -> 'ö'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_DOT, 0, out), "\xc3\xa7"),
                "trq: KEY_DOT -> 'ç'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_SLASH, 0, out), "."),
                "trq: KEY_SLASH -> '.'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_Q, MUPIX_MOD_RALT, out), "@"),
                "trq: AltGr+Q -> '@'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_7, MUPIX_MOD_RALT, out), "{"),
                "trq: AltGr+7 -> '{'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_0, MUPIX_MOD_RALT, out), "}"),
                "trq: AltGr+0 -> '}'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_E, MUPIX_MOD_RALT, out), "\xe2\x82\xac"),
                "trq: AltGr+E -> '€' (UTF-8 E2 82 AC)");

    /* Live switch to German QWERTZ ('de') -> Y/Z swap + umlauts. */
    TEST_ASSERT_EQ(mupix_keymap_set_layout(&km, "de"), 0, "switch layout -> 'de'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_Y, 0, out), "z"), "de: KEY_Y -> 'z'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_Z, 0, out), "y"), "de: KEY_Z -> 'y'");
    TEST_ASSERT(eq_bytes(out, feed_key(&km, MUPIX_KEY_MINUS, 0, out), "\xc3\x9f"),
                "de: KEY_MINUS -> 'ß'");

    /* Non-key mouse events produce 0 text bytes without disturbing modifiers. */
    mupix_input_event_t rel;
    memset(&rel, 0, sizeof(rel));
    rel.type = MUPIX_EV_REL;
    rel.code = MUPIX_REL_X;
    rel.value = 12;
    TEST_ASSERT_EQ(mupix_keymap_translate(&km, &rel, out), 0,
                   "MUPIX_EV_REL produces 0 keymap bytes");
}

/* ------------------------------------------------------------------ */
/* Test 3: Blocking pthread read, timeout, poll hook, console fallback */
/* ------------------------------------------------------------------ */

static int g_poll_fired = 0;
static void test_poll_backend(void)
{
    if (!g_poll_fired)
    {
        g_poll_fired = 1;
        input_push_event(MUPIX_INPUT_DEV_VIRTIO, MUPIX_EV_KEY, MUPIX_KEY_Z, 1);
    }
}

typedef struct reader_arg
{
    mupix_input_event_t ev;
    int                 rc;
} reader_arg_t;

static void *blocking_reader_worker(void *arg)
{
    reader_arg_t *ra = arg;
    sched_task_t t;
    memset(&t, 0, sizeof(t));
    t.pid = 77;
    g_cur_task = &t;
    ra->rc = input_read_events(&ra->ev, 1, MUPIX_INPUT_WAIT_INFINITE);
    g_cur_task = NULL;
    return NULL;
}

static void test_blocking_poll_and_fallback(void)
{
    TEST_BEGIN("Blocking pthread read, -ETIMEDOUT, poll hook, ring wrap & fallback");

    input_reset();
    __atomic_store_n(&g_fake_now_ns, 1000000000ULL, __ATOMIC_RELEASE);

    /* 1. Without any userspace reader, emergency input_console_getc() translates PS/2! */
    input_feed_ps2_scancode(MUPIX_INPUT_DEV_PS2, 0x2A); /* LSHIFT press */
    input_feed_ps2_scancode(MUPIX_INPUT_DEV_PS2, 0x1E); /* A press -> 'A' */
    input_feed_ps2_scancode(MUPIX_INPUT_DEV_PS2, 0xAA); /* LSHIFT release */
    input_feed_ps2_scancode(MUPIX_INPUT_DEV_PS2, 0xE0); /* UP arrow -> ESC [ A */
    input_feed_ps2_scancode(MUPIX_INPUT_DEV_PS2, 0x48);
    TEST_ASSERT_EQ(input_console_getc(), 'A', "fallback console gets shifted 'A'");
    TEST_ASSERT_EQ(input_console_getc(), 0x1B, "fallback console gets ESC");
    TEST_ASSERT_EQ(input_console_getc(), '[', "fallback console gets '['");
    TEST_ASSERT_EQ(input_console_getc(), 'A', "fallback console gets 'A'");
    TEST_ASSERT_EQ(input_console_getc(), 0, "fallback console empty afterwards");

    /* 2. Blocking pthread input_read_events wakes immediately on PS/2 push. */
    reader_arg_t ra;
    memset(&ra, 0, sizeof(ra));
    ra.rc = -999;
    pthread_t th;
    pthread_create(&th, NULL, blocking_reader_worker, &ra);
    struct timespec nap = { .tv_sec = 0, .tv_nsec = 15 * 1000000L };
    nanosleep(&nap, NULL);

    /* While userspace reader is active, kernel fallback MUST NOT steal events! */
    TEST_ASSERT_EQ(input_console_getc(), 0,
                   "fallback returns 0 while userspace reader is active");

    input_feed_ps2_scancode(MUPIX_INPUT_DEV_PS2, 0x23); /* KEY_H press */
    pthread_join(th, NULL);
    TEST_ASSERT_EQ(ra.rc, 1, "blocking pthread wakes with 1 event");
    TEST_ASSERT_EQ(ra.ev.code, MUPIX_KEY_H, "blocking pthread receives KEY_H");
    TEST_ASSERT_EQ(ra.ev.value, MUPIX_KEY_PRESS, "blocking pthread receives PRESS");

    /* Within 500ms grace window after user read, fallback still refuses to steal. */
    input_feed_ps2_scancode(MUPIX_INPUT_DEV_PS2, 0x1F); /* KEY_S */
    TEST_ASSERT_EQ(input_console_getc(), 0,
                   "fallback yields to userspace during grace window");
    mupix_input_event_t ev;
    TEST_ASSERT_EQ(input_read_events(&ev, 1, 0), 1, "userspace receives intact KEY_S");
    TEST_ASSERT_EQ(ev.code, MUPIX_KEY_S, "KEY_S preserved for userspace");

    /* After grace window expires (userspace reader died), fallback auto-recovers! */
    __atomic_store_n(&g_fake_now_ns, 2000000000ULL, __ATOMIC_RELEASE);
    input_feed_ps2_scancode(MUPIX_INPUT_DEV_PS2, 0x1F); /* KEY_S */
    TEST_ASSERT_EQ(input_console_getc(), 's',
                   "fallback recovers cleanly once userspace reader exits");

    /* 3. Finite timeout with empty queue returns -ETIMEDOUT. */
    sched_task_t main_t;
    memset(&main_t, 0, sizeof(main_t));
    main_t.pid = 78;
    g_cur_task = &main_t;
    TEST_ASSERT_EQ(input_read_events(&ev, 1, 30), -ETIMEDOUT,
                   "finite timeout returns -ETIMEDOUT on empty ring");
    g_cur_task = NULL;

    /* 4. Poll hook (riscv64 virtio-input model) feeds events on read. */
    g_poll_fired = 0;
    input_register_poll(test_poll_backend);
    TEST_ASSERT_EQ(input_read_events(&ev, 1, 0), 1, "poll hook delivers event on read");
    TEST_ASSERT_EQ(ev.code, MUPIX_KEY_Z, "polled KEY_Z delivered");
    input_register_poll(NULL);

    /* 5. Ring overflow drops oldest events and preserves newest seq order. */
    input_reset();
    for (uint32_t i = 0; i < MUPIX_INPUT_RING_CAP + 20u; i++)
        input_push_event(MUPIX_INPUT_DEV_VIRTIO, MUPIX_EV_REL, MUPIX_REL_X, (int32_t)i);
    mupix_input_event_t burst[MUPIX_INPUT_RING_CAP];
    const int got = input_read_events(burst, MUPIX_INPUT_RING_CAP, 0);
    TEST_ASSERT_EQ(got, (int)(MUPIX_INPUT_RING_CAP - 1u),
                   "ring holds CAP-1 newest events on overflow");
    TEST_ASSERT_EQ(burst[got - 1].value, (int32_t)(MUPIX_INPUT_RING_CAP + 19u),
                   "newest event preserved at ring head");
}

int main(void)
{
    test_backend_parity();
    test_userspace_layouts();
    test_blocking_poll_and_fallback();

    printf("\nUnified Input Event host tests: %d passed, %d failed\n",
           tests_passed, tests_failed);
    return tests_failed ? 1 : 0;
}
