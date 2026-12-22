// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/consrv/consrv.c - Console & Userspace Input Layout Server.
 *
 * USAGE: consrv <output-endpoint-fd> <input-endpoint-fd> [--forward-fd=N]
 *
 * The console service owns the terminal state (libtty, plan 00 T5):
 *
 *   - consrv is the single consumer of the kernel's unified input queue and
 *     of the kernel console byte stream (fd 0).  Translated key events and
 *     raw serial bytes are fed through the line discipline (tty_input).
 *     Processed input is drained with tty_read() and sent byte by byte on
 *     in_ep, so a client reading fd 0 still sees the same one-byte messages
 *     as before.
 *   - With --forward-fd=N (the display terminal runs), the translated key
 *     bytes and the raw serial bytes are written to N instead: dispsrv owns
 *     the session tty there and feeds them into its own libtty.  consrv is
 *     still the only reader of the hardware queue; /services/input, its
 *     keymap and the control protocol stay here.  N is a non-blocking pipe
 *     write end; full-pipe bytes are dropped and counted on stderr.
 *   - Console output from clients arrives on out_ep and goes through the
 *     output path (OPOST + the ANSI/VT100 screen model) before reaching
 *     fd 1.
 *   - Terminal control (tcgetattr/tcsetattr/TIOCGWINSZ/TIOCSWINSZ from
 *     libc/src/console.c) is an IPC v2 call on either endpoint; the
 *     control handler below maps it onto the tty.  See <console.h>.
 *
 * THREADS:
 *   - Main (output)  :   receives WRITE messages on out_ep (/services/console)
 *                        and writes them through the tty to fd 1.
 *   - Worker 1 (serial):  reads raw serial bytes from fd 0 and feeds the tty
 *                        (or forwards them).
 *   - Worker 2 (input):   reads canonical 32-byte mupix_input_event_t events
 *                        from the kernel via input_read() (PS/2, virtio-input,
 *                        future USB HID), translates them in userspace using
 *                        mupix_keymap_translate(), serves /services/input
 *                        IPC v2 requests for live layout switching (kbdctl)
 *                        and answers terminal control calls.
 *   - Sender          :  drains processed input bytes and performs the
 *                        (blocking) sends on in_ep.  It is the only thread
 *                        that sends there, so byte order is the ring order
 *                        and no worker ever blocks while holding a lock.
 */
#include <console.h>
#include <console_srv.h>
#include <devfs.h>
#include <errno.h>
#include <fcntl.h>
#include <input.h>
#include <ipc.h>
#include <keymap.h>
#include <log.h>
#include <log_service.h>
#include <mupix_ids.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <termios.h>
#include <time.h>
#include <tty.h>
#include <unistd.h>

#define CONS_PAYLOAD_MAX (3 * sizeof(uintptr_t))
#define POINTER_RING_CAP 64u

/* Best-effort mirror of console events into logd (plan 00 L5). */
static log_service_t g_log;

/* Default serial console window (T8): the host terminal is 24x80. */
#define CONS_ROWS 24u
#define CONS_COLS 80u

typedef struct pointer_ring
{
    mupix_input_event_t evs[POINTER_RING_CAP];
    uint32_t            head;
    uint32_t            tail;
    uint32_t            count;
} pointer_ring_t;

/*
 * Processed input bytes leave the tty under the tty lock and must reach
 * in_ep in exactly that order.  send() on the endpoint is synchronous: it
 * blocks until a client receives, so a worker must never send directly.
 * Workers append to this bounded ring under a short lock instead, and one
 * dedicated sender thread performs the blocking sends with no lock held.
 *
 * A full ring drops its oldest item (the same policy as libtty's input
 * queue), counts the loss and the sender reports it on stderr: the byte
 * stream cannot be repaired, but it is never silently corrupted.
 */
#define INPUT_RING_CAP 4096u

typedef struct input_item
{
    unsigned char byte;
    unsigned char eof; /* zero-length VEOF / VMIN=0 record */
} input_item_t;

typedef struct input_ring
{
    input_item_t items[INPUT_RING_CAP];
    uint32_t     head;
    uint32_t     tail;
    uint32_t     count;
    uint32_t     seq;      /* bumped on every push; futex word for the sender */
    uint32_t     dropped;  /* items lost to a full ring */
    uint32_t     reported; /* dropped at the last stderr report (sender only) */
} input_ring_t;

typedef struct console_srv
{
    tty_t tty;
    int   out_ep; /* console output / control requests (RECV) */
    int   in_ep;  /* console input / control replies (SEND) */
    int   lock;       /* serializes tty access between the input workers */
    int   input_lock; /* serializes the processed-input ring */
    input_ring_t input;
    void *shm_window; /* reserved page for control payloads */
} console_srv_t;

static console_srv_t g_srv;

/*
 * Display input forwarding.  When the display terminal owns the session,
 * init passes the write end of a pipe as --forward-fd=N: translated key
 * bytes and raw serial bytes go there instead of into our own tty, and
 * dispsrv feeds them into the session tty.  consrv stays the only reader of
 * the hardware queue.  The fd is non-blocking: when the display terminal is
 * not draining (restart, dead), bytes are dropped rather than blocking the
 * input worker, and the first loss is reported on stderr.
 */
static int g_forward_fd = -1;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */

static int parse_fd(const char *s)
{
    int v = 0;

    if (!s || !*s)
        return -1;
    for (; *s; s++)
    {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (*s - '0');
    }
    return v;
}

static void pointer_ring_push(pointer_ring_t *r, const mupix_input_event_t *ev)
{
    if (r->count >= POINTER_RING_CAP)
    {
        r->tail = (r->tail + 1u) % POINTER_RING_CAP;
        r->count--;
    }
    r->evs[r->head] = *ev;
    r->head = (r->head + 1u) % POINTER_RING_CAP;
    r->count++;
}

static int pointer_ring_pop(pointer_ring_t *r, mupix_input_event_t *out)
{
    if (r->count == 0)
        return -EAGAIN;
    *out = r->evs[r->tail];
    r->tail = (r->tail + 1u) % POINTER_RING_CAP;
    r->count--;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Terminal plumbing                                                   */

/*
 * libtty has no internal lock: consrv serializes every access because the
 * serial worker and the input worker both feed the same line discipline.
 *
 * Audit rule for every tty_lock() section: no blocking operation and no
 * synchronous IPC.  While locked, libtty can call out to three sinks:
 *   - output -> console_sink(): a kernel console write (no IPC),
 *   - signal -> console_signal(): a non-blocking kill(2),
 *   - clock  -> console_clock(): clock_gettime(2).
 * Input delivery is not part of that section's blocking work: bytes are
 * only appended to the input ring there, and the sender thread does the
 * blocking send() afterwards.
 */
static void spin_lock(int *lock)
{
    while (__atomic_test_and_set(lock, __ATOMIC_ACQUIRE))
        ;
}

static void spin_unlock(int *lock)
{
    __atomic_clear(lock, __ATOMIC_RELEASE);
}

static void tty_lock(console_srv_t *s)
{
    spin_lock(&s->lock);
}

static void tty_unlock(console_srv_t *s)
{
    spin_unlock(&s->lock);
}

static void input_lock(console_srv_t *s)
{
    spin_lock(&s->input_lock);
}

static void input_unlock(console_srv_t *s)
{
    spin_unlock(&s->input_lock);
}

/* Monotonic clock for the ESC timeout and raw VTIME. */
static uint64_t console_clock(void *ctx)
{
    struct timespec ts;

    (void)ctx;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Output sink: the kernel console object behind fd 1. */
static int console_sink(void *ctx, const void *buf, size_t len)
{
    const char *p = buf;
    size_t      done = 0;

    (void)ctx;
    while (done < len)
    {
        int n = write(1, p + done, len - done);

        if (n <= 0)
            return -EIO;
        done += (size_t)n;
    }
    return (int)len;
}

/*
 * ISIG/SIGWINCH sink (S3): libtty reports the signal it would send, and the
 * console service delivers it to the foreground process group.  The kernel
 * now enforces CAP_KILL (or an identity match) on kill(), so the service
 * credential must carry CAP_KILL; no uid is consulted.
 */
static void console_signal(void *ctx, int sig)
{
    console_srv_t *s = ctx;

    if (s->tty.fg_pgid > 0)
        kill(-s->tty.fg_pgid, sig);
}

/*
 * Raw futex for the ring's sequence word.  WAIT is always called with a seq
 * sampled under input_lock, so a push between the sample and the syscall
 * changes the word and the kernel returns -EAGAIN instead of losing the
 * wakeup.
 */
#define SYS_FUTEX  63
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1

static void input_wait(console_srv_t *s, uint32_t seq)
{
    (void)syscall(SYS_FUTEX, (uintptr_t)&s->input.seq, FUTEX_WAIT, seq);
}

static void input_wake(console_srv_t *s)
{
    (void)syscall(SYS_FUTEX, (uintptr_t)&s->input.seq, FUTEX_WAKE, 1);
}

/* Append one item, dropping the oldest when the ring is full.  Caller
 * holds input_lock. */
static void input_push_item_locked(input_ring_t *r, unsigned char byte,
                                   unsigned char eof)
{
    if (r->count == INPUT_RING_CAP)
    {
        r->tail = (r->tail + 1u) % INPUT_RING_CAP;
        r->count--;
        r->dropped++;
    }
    r->items[r->head].byte = byte;
    r->items[r->head].eof = eof;
    r->head = (r->head + 1u) % INPUT_RING_CAP;
    r->count++;
}

/* Queue processed bytes (and the optional EOF record) in stream order.
 * Caller holds both the tty lock and input_lock; returns 1 if anything was
 * queued so the caller can wake the sender after unlocking. */
static int input_push_locked(console_srv_t *s, const unsigned char *out,
                             size_t out_len, int eof)
{
    input_ring_t *r = &s->input;
    int           queued = 0;

    for (size_t i = 0; i < out_len; i++)
    {
        input_push_item_locked(r, out[i], 0);
        queued = 1;
    }
    /* A canonical VEOF record (or a raw VMIN=0 timeout): read() sees 0. */
    if (eof)
    {
        input_push_item_locked(r, 0, 1);
        queued = 1;
    }
    if (queued)
        r->seq++;
    return queued;
}

/* Report newly dropped items on stderr (the kernel console), outside every
 * lock.  Runs on the sender thread only. */
static void input_report_drops(console_srv_t *s)
{
    static const char prefix[] = "consrv: input ring full, ";
    static const char suffix[] = " item(s) dropped\n";
    const uint32_t dropped =
        __atomic_load_n(&s->input.dropped, __ATOMIC_RELAXED);
    char msg[64];
    char digits[10];
    size_t len = 0;
    int nd = 0;
    uint32_t v;

    if (dropped == s->input.reported)
        return;
    s->input.reported = dropped;

    for (size_t i = 0; i < sizeof(prefix) - 1; i++)
        msg[len++] = prefix[i];
    v = dropped;
    do
    {
        digits[nd++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    while (nd > 0)
        msg[len++] = digits[--nd];
    for (size_t i = 0; i < sizeof(suffix) - 1; i++)
        msg[len++] = suffix[i];
    write(2, msg, len);
    (void)log_service_note(&g_log, LOG_SEV_WARN, 0, 0,
                           "input ring full, %u item(s) dropped",
                           (unsigned)dropped);
}

/*
 * The only thread that sends console input.  It may block in send() for as
 * long as the client is not reading; it never holds a lock across it.
 */
static void input_sender_loop(void *arg)
{
    console_srv_t *s = arg;

    for (;;)
    {
        input_item_t item;
        uint32_t seq;
        int have = 0;

        input_lock(s);
        if (s->input.count)
        {
            item = s->input.items[s->input.tail];
            s->input.tail = (s->input.tail + 1u) % INPUT_RING_CAP;
            s->input.count--;
            have = 1;
        }
        seq = s->input.seq;
        input_unlock(s);

        if (have)
        {
            int rc;

            if (item.eof)
                rc = send(s->in_ep, 0, 0, 0, 0, -1);
            else
                rc = send(s->in_ep, 1, (uintptr_t)item.byte, 0, 0, -1);
            /*
             * A dead endpoint stays dead: retry with a sleep so the thread
             * neither spins nor silently drops bytes.  The supervisor
             * retires this console generation if the service is gone.
             */
            while (rc < 0)
            {
                sleep(1);
                if (item.eof)
                    rc = send(s->in_ep, 0, 0, 0, 0, -1);
                else
                    rc = send(s->in_ep, 1, (uintptr_t)item.byte, 0, 0, -1);
            }
            continue;
        }

        input_report_drops(s);
        input_wait(s, seq);
    }
}

/*
 * Feed raw bytes (if any) and deliver whatever the line discipline
 * completes.  With VMIN/VTIME left alone, tty_read() applies the real raw
 * rule; a periodic call with no bytes lets a VTIME timeout expire.
 */
static void console_feed(console_srv_t *s, const void *buf, size_t n)
{
    unsigned char out[128];
    size_t        out_len = 0;
    int           eof = 0;
    int           r;

    tty_lock(s);
    if (n)
        tty_input(&s->tty, buf, n);
    while (out_len < sizeof out)
    {
        r = tty_read(&s->tty, out + out_len, sizeof out - out_len);
        if (r > 0)
        {
            out_len += (size_t)r;
            continue;
        }
        if (r == 0)
        {
            /* Canonical VEOF means end of file.  In raw mode a 0 is the
             * VMIN=0 poll/timeout result; report it only when there is no
             * data to deliver first. */
            if ((s->tty.tio.c_lflag & ICANON) || out_len == 0)
                eof = 1;
        }
        break;
    }
    tty_drain(&s->tty);
    /*
     * Queue while still holding the tty lock: two workers that drained
     * the tty one after the other must hand their bytes to the ring in
     * that same order.
     */
    input_lock(s);
    const int queued = input_push_locked(s, out, out_len, eof);
    input_unlock(s);
    tty_unlock(s);

    if (queued)
        input_wake(s);
}

/*
 * Write translated input to the display terminal's pipe.  Non-blocking: a
 * full pipe (display terminal not draining) drops the rest of the chunk and
 * counts it.  Never falls back to the local tty mid-stream, so a byte is
 * delivered exactly once, to exactly one terminal.
 */
static void forward_bytes(const void *buf, size_t n)
{
    static int reported;
    const unsigned char *p = buf;
    size_t done = 0;

    while (done < n)
    {
        const int w = write(g_forward_fd, p + done, n - done);

        if (w > 0)
        {
            done += (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR)
            continue;
        if (!reported)
        {
            static const char msg[] =
                "consrv: display input not draining, dropping bytes\n";

            reported = 1;
            write(2, msg, sizeof(msg) - 1);
            (void)log_service_note(&g_log, LOG_SEV_WARN, 0, -EPIPE,
                                   "display input not draining");
        }
        return;
    }
}

/* One input delivery decision: the display terminal when it owns the
 * session, otherwise our own line discipline. */
static void input_deliver(console_srv_t *s, const void *buf, size_t n)
{
    if (g_forward_fd >= 0)
        forward_bytes(buf, n);
    else
        console_feed(s, buf, n);
}

/*
 * Console defaults for this service.  The shell and the other console
 * clients keep their own line editor and echo (plan H), so the tty is
 * handed over in raw mode; canonical mode, echo and the rest are one
 * tcsetattr()/stty command away.  ONLCR keeps the screen model and the
 * kernel console in sync for plain "\n" output.
 */
/* ------------------------------------------------------------------ */
/* Terminal control protocol (<console.h>, shared in libconsole)       */

/*
 * Answer one IPC v2 control call.  The payload is a page of shared memory
 * transferred with the call: a struct termios, a struct winsize or an int
 * process group.
 */
static void handle_ctl(console_srv_t *s, mupix_ipc_msg_t *req)
{
    const uint32_t op = (uint32_t)req->words[0];
    const uint32_t len = (uint32_t)req->words[1];
    const uint32_t action = (uint32_t)req->words[2];
    const int cap = req->cap_fd;
    int32_t status = -EINVAL;
    int mapped = 0;

    if (req->proto == CONSOLE_CTL_PROTO && cap >= 0 && len > 0 &&
        len <= sizeof(struct termios) && s->shm_window &&
        shm_size(cap) >= (int)len)
    {
        if (shm_map(cap, s->shm_window, SHM_WRITABLE) < 0)
        {
            status = -EACCES;
            (void)log_service_event(&g_log, LOG_EVENT_AUTH_DENIED, -EACCES,
                                    "console control mapping denied peer=%u",
                                    (unsigned)ipc_peer_pid(req));
        }
        else
        {
            mapped = 1;
            tty_lock(s);
            status = console_ctl_apply(&s->tty, op, action, s->shm_window, len);
            tty_unlock(s);
        }
    }

    if (mapped)
        shm_unmap(s->shm_window);
    if (cap >= 0)
        close(cap);

    req->cap_fd = -1;
    req->cap_rights = 0;
    req->words[0] = (uint64_t)(int64_t)status;
    req->words[1] = len;
    req->words[2] = 0;
    req->words[3] = 0;
    ipc_reply_v2(req);
}

/* Poll both console endpoints for pending control calls (non-blocking). */
static void poll_ctl(console_srv_t *s)
{
    const int fds[2] = { s->out_ep, s->in_ep };

    for (int i = 0; i < 2; i++)
    {
        mupix_ipc_msg_t req;

        ipc_msg_init(&req, 0);
        req.flags = IPC_FLAG_NONBLOCK;
        if (ipc_recv_v2(fds[i], &req) == 0)
            handle_ctl(s, &req);
    }
}

/* ------------------------------------------------------------------ */
/* Input workers                                                       */

static void dispatch_input_event(mupix_keymap_state_t *km,
                                 pointer_ring_t *pring,
                                 console_srv_t *srv,
                                 const mupix_input_event_t *ev)
{
    if (ev->type == MUPIX_EV_REL ||
        (ev->type == MUPIX_EV_KEY && ev->code >= MUPIX_BTN_LEFT))
    {
        pointer_ring_push(pring, ev);
        return;
    }

    uint8_t out[MUPIX_KEYMAP_OUT_MAX];
    const int len = mupix_keymap_translate(km, ev, out);
    if (len > 0)
        input_deliver(srv, out, (size_t)len);
}

static void handle_input_ctl(mupix_keymap_state_t *km, pointer_ring_t *pring,
                             console_srv_t *srv, const mupix_ipc_msg_t *req)
{
    mupix_ipc_msg_t rep;
    ipc_msg_init(&rep, INPUT_IPC_PROTO);

    if (req->proto != INPUT_IPC_PROTO)
    {
        rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
        if (req->cap_fd >= 0)
            close(req->cap_fd);
        ipc_reply_v2(&rep);
        return;
    }

    const uint32_t op = (uint32_t)req->words[0];
    switch (op)
    {
    case INPUT_OP_GET_LAYOUT:
        rep.words[0] = 0;
        rep.words[1] = input_pack_short(mupix_keymap_get_layout(km));
        break;

    case INPUT_OP_SET_LAYOUT:
    {
        char name[8];
        input_unpack_short(req->words[1], name);
        if (mupix_keymap_set_layout(km, name) == 0)
        {
            rep.words[0] = 0;
            rep.words[1] = input_pack_short(mupix_keymap_get_layout(km));
        }
        else
        {
            rep.words[0] = (uint64_t)(int64_t)(-EINVAL);
        }
        break;
    }

    case INPUT_OP_LIST_LAYOUTS:
    {
        const char *list = mupix_keymap_available_layouts();
        uint8_t buf[24];
        memset(buf, 0, sizeof(buf));
        for (size_t i = 0; i + 1 < sizeof(buf) && list[i]; i++)
            buf[i] = (uint8_t)list[i];
        rep.words[0] = 0;
        for (int w = 0; w < 3; w++)
        {
            uint64_t v = 0;
            for (int b = 0; b < 8; b++)
                v |= ((uint64_t)buf[w * 8 + b]) << (b * 8);
            rep.words[1 + w] = v;
        }
        break;
    }

    case INPUT_OP_INJECT_EVENT:
    {
        mupix_input_event_t ev;
        memset(&ev, 0, sizeof(ev));
        input_unpack_event_meta(req->words[1], &ev.type, &ev.code,
                                &ev.modifiers, &ev.device_id);
        ev.value = (int32_t)(int64_t)req->words[2];
        dispatch_input_event(km, pring, srv, &ev);
        rep.words[0] = 0;
        break;
    }

    case INPUT_OP_POLL_POINTER:
    {
        mupix_input_event_t ev;
        if (pointer_ring_pop(pring, &ev) == 0)
        {
            rep.words[0] = 0;
            rep.words[1] = input_pack_event_meta(ev.type, ev.code,
                                                 ev.modifiers, ev.device_id);
            rep.words[2] = (uint64_t)(int64_t)ev.value;
        }
        else
        {
            rep.words[0] = (uint64_t)(int64_t)(-EAGAIN);
        }
        break;
    }

    default:
        rep.words[0] = (uint64_t)(int64_t)(-ENOSYS);
        break;
    }

    if (req->cap_fd >= 0)
        close(req->cap_fd);
    ipc_reply_v2(&rep);
}

static void serial_input_loop(void *arg)
{
    console_srv_t *s = arg;

    for (;;)
    {
        unsigned char buf[32];
        int n;

        n = read(0, buf, sizeof buf);
        if (n <= 0)
        {
            sleep(1);
            continue;
        }
        input_deliver(s, buf, (size_t)n);
    }
}

static void raw_input_loop(void *arg)
{
    console_srv_t *s = arg;
    mupix_keymap_state_t km;
    pointer_ring_t pring;
    mupix_keymap_init(&km, "us");
    memset(&pring, 0, sizeof(pring));

    int ctl_ep = endpoint_create();
    uint32_t registration = 0;
    if (ctl_ep >= 0)
        (void)service_publish(ctl_ep, INPUT_SERVICE_NAME, 1, &registration);

    for (;;)
    {
        /* Service pending kbdctl & userspace USB HID input messages. */
        if (ctl_ep >= 0)
        {
            mupix_ipc_msg_t req;
            ipc_msg_init(&req, 0);
            req.flags = IPC_FLAG_NONBLOCK;
            while (ipc_recv_v2(ctl_ep, &req) == 0)
            {
                handle_input_ctl(&km, &pring, s, &req);
                ipc_msg_init(&req, 0);
                req.flags = IPC_FLAG_NONBLOCK;
            }
        }

        /* Terminal control calls arriving on either console endpoint. */
        poll_ctl(s);

        /* Let raw VTIME timeouts expire even without new input.  Forwarded
         * bytes are handled by dispsrv's tty, which owns them. */
        if (g_forward_fd < 0)
            console_feed(s, NULL, 0);

        /* Read raw canonical input events (25 ms slice keeps ownership
         * live). */
        mupix_input_event_t evs[8];
        const int n = input_read(evs, 8u, 25u);
        for (int i = 0; i < n; i++)
            dispatch_input_event(&km, &pring, s, &evs[i]);
    }
}

/* ------------------------------------------------------------------ */
/* /dev/tty0 (task 02 V7)                                              */
/* ------------------------------------------------------------------ */

/*
 * The session terminal is published as /dev/tty0 and served from the main
 * loop, the endpoint that already owns console output.  Every operation
 * runs under the same tty_lock as the input workers.
 */
static int dev_tty_open(void *ctx, const devfs_req_t *req, uint32_t *token)
{
    (void)ctx;
    (void)req;
    *token = 0;
    return 0;
}

static int dev_tty_read(void *ctx, uint32_t token, uint64_t off, void *buf,
                        uint32_t len, uint32_t *done)
{
    console_srv_t *s = ctx;
    int rc;

    (void)token;
    (void)off;
    tty_lock(s);
    rc = tty_read(&s->tty, buf, len);
    tty_unlock(s);
    if (rc < 0)
        return rc;
    *done = (uint32_t)rc;
    return 0;
}

static int dev_tty_write(void *ctx, uint32_t token, uint64_t off,
                         const void *buf, uint32_t len, uint32_t *done)
{
    console_srv_t *s = ctx;
    int rc;

    (void)token;
    (void)off;
    tty_lock(s);
    rc = tty_write(&s->tty, buf, len);
    if (rc >= 0)
        (void)tty_drain(&s->tty);
    tty_unlock(s);
    if (rc < 0)
        return rc;
    *done = (uint32_t)rc;
    return 0;
}

static int dev_tty_ctl(void *ctx, uint32_t token, uint32_t cmd, void *arg,
                       uint32_t len, uint32_t *out_len)
{
    console_srv_t *s = ctx;
    int rc;

    (void)token;
    tty_lock(s);
    rc = tty_ioctl(&s->tty, cmd, arg);
    tty_unlock(s);
    if (rc < 0)
        return rc;
    *out_len = len;
    return 0;
}

static int dev_tty_poll(void *ctx, uint32_t token, uint16_t events,
                        uint16_t *revents)
{
    (void)ctx;
    (void)token;
    (void)events;
    *revents = 0;
    return 0;
}

static int dev_tty_close(void *ctx, uint32_t token)
{
    (void)ctx;
    (void)token;
    return 0;
}

static const devfs_server_ops_t g_dev_tty_ops = {
    .open = dev_tty_open,
    .read = dev_tty_read,
    .write = dev_tty_write,
    .ctl = dev_tty_ctl,
    .poll = dev_tty_poll,
    .close = dev_tty_close,
};

/* ------------------------------------------------------------------ */
/* Main                                                                */

int main(int argc, char **argv)
{
    int out_ep;
    int in_ep;

    if (argc < 3)
    {
        write(2, "consrv: usage: consrv <out-fd> <in-fd>\n", 38);
        return 1;
    }
    out_ep = parse_fd(argv[1]);
    in_ep = parse_fd(argv[2]);
    if (out_ep < 0 || in_ep < 0)
    {
        write(2, "consrv: bad endpoint fd\n", 24);
        return 1;
    }

    for (int i = 3; i < argc; i++)
    {
        static const char opt[] = "--forward-fd=";
        const char *arg = argv[i];
        const char *p = opt;

        while (*p && *arg == *p)
        {
            arg++;
            p++;
        }
        if (*p == '\0' && *arg)
        {
            g_forward_fd = parse_fd(arg);
            if (g_forward_fd >= 0)
            {
                /* Never block the input workers on a slow display. */
                const int fl = fcntl(g_forward_fd, F_GETFL, 0);

                if (fl >= 0)
                    (void)fcntl(g_forward_fd, F_SETFL, fl | O_NONBLOCK);
            }
        }
    }

    memset(&g_srv, 0, sizeof(g_srv));
    g_srv.out_ep = out_ep;
    g_srv.in_ep = in_ep;

    (void)log_service_open(&g_log, "consrv");

    if (tty_init(&g_srv.tty, CONS_ROWS, CONS_COLS) < 0)
    {
        static const char msg[] = "consrv: cannot create the terminal\n";
        write(2, msg, sizeof(msg) - 1);
        (void)log_service_note(&g_log, LOG_SEV_ERROR, 0, -ENOMEM,
                               "cannot create the terminal");
        return 1;
    }
    tty_set_output(&g_srv.tty, console_sink, NULL);
    tty_set_clock(&g_srv.tty, console_clock, NULL);
    tty_set_signal(&g_srv.tty, console_signal, &g_srv);
    /*
     * The foreground group starts as the group that owns the console: at
     * boot every process is in PID 1's group, so this is also the session
     * shell's group.  ISIG is off in the handed-over raw mode, so nothing
     * is signalled until a client enables it; job control (H3) will move
     * this per job through TIOCSPGRP.
     */
    (void)tty_set_foreground(&g_srv.tty, getpgrp());
    console_tty_defaults(&g_srv.tty);

    /*
     * Reserve one page for shm_map() of control payloads: it must be an
     * address range that is not mapped yet.
     */
    g_srv.shm_window = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_srv.shm_window != MAP_FAILED)
    {
        void *win = g_srv.shm_window;

        munmap(win, 4096);
        g_srv.shm_window = win;
    }
    else
    {
        g_srv.shm_window = NULL;
    }

    /*
     * Publish the session terminal as /dev/tty0.  A restarted consrv
     * replaces the node of its previous generation (same service uid, so
     * the sticky rule lets it retire the old name).
     */
    {
        mupix_dev_sec_t sec = { MUPIX_UID_CONSOLE, MUPIX_GID_TTY, 0666 };

        (void)dev_unregister("tty0");
        if (dev_register("tty0", out_ep, DEVFS_TYPE_CHR, &sec) < 0)
            (void)log_service_note(&g_log, LOG_SEV_WARN, 0, -errno,
                                   "cannot publish /dev/tty0");
    }

    /* A console generation owns all four loops. Killing the supervised
     * process retires the readers, the sender and the output loop, and
     * closes the shared input endpoint. */
    static unsigned char stacks[3][16384] __attribute__((aligned(16)));
    if (mupix_thread_start(serial_input_loop, &g_srv,
                           (uintptr_t)stacks[0] + sizeof(stacks[0]),
                           0, NULL, NULL, 0) <= 0 ||
        mupix_thread_start(raw_input_loop, &g_srv,
                           (uintptr_t)stacks[1] + sizeof(stacks[1]),
                           0, NULL, NULL, 0) <= 0 ||
        mupix_thread_start(input_sender_loop, &g_srv,
                           (uintptr_t)stacks[2] + sizeof(stacks[2]),
                           0, NULL, NULL, 0) <= 0)
    {
        static const char msg[] = "consrv: cannot start console threads\n";
        write(2, msg, sizeof(msg) - 1);
        (void)log_service_note(&g_log, LOG_SEV_ERROR, 0, -ENOMEM,
                               "cannot start console threads");
        exit_group(1);
        return 1;
    }

    for (;;)
    {
        uintptr_t msg[4];
        int cap = -1;

        if (recv(out_ep, msg, &cap) < 0)
            continue;
        if (cap >= 0 && msg[0] == DEVFS_MSG_REQ)
        {
            const int st = devfs_server_handle(cap, &g_dev_tty_ops, &g_srv);

            close(cap);
            (void)reply((uintptr_t)st, 0, 0, 0);
            continue;
        }
        if (cap >= 0)
            close(cap);

        if (msg[0] > (uintptr_t)CONS_PAYLOAD_MAX)
            continue;

        tty_lock(&g_srv);
        tty_write(&g_srv.tty, &msg[1], (size_t)msg[0]);
        tty_drain(&g_srv.tty);
        tty_unlock(&g_srv);
    }

    return 0;
}
