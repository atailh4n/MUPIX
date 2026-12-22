// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/dispsrv/dispsrv.c - the MUPIX display server.
 *
 * Two roles share the framebuffer:
 *
 *   Terminal service (with endpoint arguments, the session console):
 *     init creates the console endpoint pair and routes the interactive
 *     shell's fd 0/1/2 here when a display is present.  The server owns a
 *     libtty instance: client output is rendered from its screen model,
 *     input forwarded by consrv (the single hardware-input owner) is fed
 *     into the line discipline and delivered back to the client, the CONS
 *     control protocol is served on both endpoints, and the terminal text
 *     is mirrored to the kernel console on fd 1.
 *
 *   Display demo (no arguments, ENABLE_DISPLAY_DEMO):
 *     owns the display object inherited from init (fd 3), serves window
 *     surfaces to clients over capability-based IPC and composites them
 *     with its own text terminal.  It forks the input forwarder and the
 *     demo client, then composites their messages.
 *
 * The kernel font console detaches on the first display mapping; from then
 * on the kernel console is the serial port (plus VGA text when no
 * framebuffer exists), which is exactly what the mirror writes to.
 */
#include <console.h>
#include <console_srv.h>
#include <devfs.h>
#include <display.h>
#include <errno.h>
#include <fcntl.h>
#include <ipc.h>
#include <mupix_ids.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <termios.h>
#include <time.h>
#include <tty.h>
#include <unistd.h>

#include "disp_draw.h"
#include "disp_protocol.h"
#include "displib.h"

/* Text grid limits: the largest framebuffer in the supported targets is
 * 1280x800, i.e. 160x100 8x8 cells.  The demo session keeps the classic
 * 80x25 window; the terminal session uses the whole framebuffer grid (up to
 * GRID_MAX) and may be resized by its client within it. */
#define GRID_MAX_COLS 160
#define GRID_MAX_ROWS 100
#define DEMO_COLS 80
#define DEMO_ROWS 25
#define SESSION_COLS 80
#define SESSION_ROWS 24
#define CELL_W 8
#define CELL_H 8
#define TEXT_W (DEMO_COLS * CELL_W)
#define TEXT_H (DEMO_ROWS * CELL_H)

/* The client window sits to the right of and below the text grid. */
#define WIN_X 660
#define WIN_Y 300

/* Stop after this many messages even if the client never says EXIT. */
#define MAX_MESSAGES 8

/* Let the host take a screendump of the final frame before powering off. */
#define SHUTDOWN_DELAY_TICKS 1000

#define COL_BG     0x00101018u
#define COL_FG     0x00D0D0D0u
#define COL_TITLE  0x00FFD700u
#define COL_FRAME  0x00808080u
#define COL_SURF   0x00202020u

static int display_fd;
static struct mupix_display_info screen_info;
static disp_surface screen;
static int server_ep;

/*
 * The server's text terminal is a libtty instance (plan 00 T5): the same
 * terminal state machine consrv runs.  Its screen model is the text grid;
 * render_screen() draws the cells that changed to the framebuffer.
 */
static tty_t term_tty;
static tty_cell_t shown[GRID_MAX_ROWS][GRID_MAX_COLS];

static int dmg_x0, dmg_y0, dmg_x1, dmg_y1;
static int dmg_valid;

static int surface_fd = -1;
static uint8_t *surface_pixels;

/*
 * Terminal service mode (argv: <out_ep> <in_ep>).  The same libtty screen
 * model that backs the demo grid is then the session terminal: client
 * output is rendered here and mirrored to the kernel console on fd 1,
 * forwarded input is fed into the line discipline and delivered back to the
 * client, and the CONS control protocol is served on both endpoints.
 */
static int term_out_ep = -1; /* client -> server bytes and control calls */
static int term_in_ep = -1;  /* server -> client bytes and control calls */
static int term_input_fd = -1; /* forwarded input pipe, -1 = hardware */
static int term_lock_word;
static void *term_shm_window;

static void term_lock(void)
{
    while (__atomic_test_and_set(&term_lock_word, __ATOMIC_ACQUIRE))
        ;
}

static void term_unlock(void)
{
    __atomic_clear(&term_lock_word, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------------ */
/* Damage tracking                                                     */
/* ------------------------------------------------------------------ */

static void mark_damage(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0)
        return;

    if (x < 0)
    {
        w += x;
        x = 0;
    }
    if (y < 0)
    {
        h += y;
        y = 0;
    }
    if (w <= 0 || h <= 0)
        return;

    if (!dmg_valid)
    {
        dmg_x0 = x;
        dmg_y0 = y;
        dmg_x1 = x + w;
        dmg_y1 = y + h;
        dmg_valid = 1;
        return;
    }

    if (x < dmg_x0)
        dmg_x0 = x;
    if (y < dmg_y0)
        dmg_y0 = y;
    if (x + w > dmg_x1)
        dmg_x1 = x + w;
    if (y + h > dmg_y1)
        dmg_y1 = y + h;
}

static void flush_damage(void)
{
    if (!dmg_valid)
        return;

    display_flush(display_fd, dmg_x0, dmg_y0, dmg_x1 - dmg_x0,
                  dmg_y1 - dmg_y0);
    dmg_valid = 0;
}

/* ------------------------------------------------------------------ */
/* The server's text terminal (libtty)                                  */
/* ------------------------------------------------------------------ */

/* 16 ANSI colours as 0xRRGGBB. */
static const uint32_t ansi_color[16] = {
    0x000000u, 0xAA0000u, 0x00AA00u, 0xAA5500u,
    0x0000AAu, 0xAA00AAu, 0x00AAAAu, 0xAAAAAAu,
    0x555555u, 0xFF5555u, 0x55FF55u, 0xFFFF55u,
    0x5555FFu, 0xFF55FFu, 0x55FFFFu, 0xFFFFFFu,
};

/* SGR attributes of one cell -> foreground and background colours. */
static void cell_colors(const tty_cell_t *cell, uint32_t *fg, uint32_t *bg)
{
    unsigned f = (cell->attr & TTY_ATTR_FG_MASK) >> TTY_ATTR_FG_SHIFT;
    unsigned b = (cell->attr & TTY_ATTR_BG_MASK) >> TTY_ATTR_BG_SHIFT;

    *fg = f ? ansi_color[(f - 1) & 15] : COL_FG;
    *bg = b ? ansi_color[(b - 1) & 15] : COL_BG;

    if ((cell->attr & TTY_ATTR_BOLD) && f && f < 9)
        *fg = ansi_color[(f - 1) + 8];
    if (cell->attr & TTY_ATTR_REVERSE)
    {
        uint32_t tmp = *fg;
        *fg = *bg;
        *bg = tmp;
    }
}

/* Draw every cell of the screen model that changed since the last pass. */
static void render_screen(void)
{
    const tty_screen_t *scr = tty_get_screen(&term_tty);

    if (!scr || !scr->cells)
        return;
    for (unsigned r = 0; r < scr->rows && r < GRID_MAX_ROWS; r++)
    {
        for (unsigned c = 0; c < scr->cols && c < GRID_MAX_COLS; c++)
        {
            tty_cell_t cell;
            uint32_t fg, bg;

            if (tty_get_cell(&term_tty, r, c, &cell) < 0)
                continue;
            if (cell.ch == shown[r][c].ch && cell.attr == shown[r][c].attr)
                continue;
            shown[r][c] = cell;
            cell_colors(&cell, &fg, &bg);
            disp_draw_char(&screen, (int)c * CELL_W, (int)r * CELL_H,
                           (char)(cell.ch & 0xff), fg, bg);
            mark_damage((int)c * CELL_W, (int)r * CELL_H, CELL_W, CELL_H);
        }
    }
    flush_damage();
}

/* The terminal's byte sink: the screen model already holds the text. */
static int tty_sink(void *ctx, const void *buf, size_t len)
{
    (void)ctx;
    (void)buf;
    return (int)len;
}

static uint64_t tty_clock(void *ctx)
{
    struct timespec ts;

    (void)ctx;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Write to the terminal: output path, then the changed cells. */
static void grid_write(const char *s, int n)
{
    if (n <= 0)
        return;
    (void)tty_write(&term_tty, s, (size_t)n);
    (void)tty_drain(&term_tty);
    render_screen();
}

static void grid_clear(void)
{
    static const char clear[] = "\x1b[2J\x1b[H";

    grid_write(clear, (int)sizeof(clear) - 1);
    for (int r = 0; r < GRID_MAX_ROWS; r++)
        for (int c = 0; c < GRID_MAX_COLS; c++)
            shown[r][c].ch = 0xffff, shown[r][c].attr = 0xffff;
    render_screen();
}

static void grid_putc(char ch)
{
    grid_write(&ch, 1);
}

static void grid_puts(const char *s)
{
    if (s)
        grid_write(s, (int)strlen(s));
}

static void grid_putdec(uint32_t value)
{
    char buf[12];
    int i = 0;

    if (value == 0)
    {
        grid_putc('0');
        return;
    }
    while (value > 0 && i < (int)sizeof(buf))
    {
        buf[i++] = (char)('0' + value % 10);
        value /= 10;
    }
    while (i > 0)
        grid_putc(buf[--i]);
}

/* ------------------------------------------------------------------ */
/* Terminal service mode                                               */
/* ------------------------------------------------------------------ */

/*
 * The kernel console mirror: client output is also written to fd 1, so the
 * serial console stays observable and usable when the session runs on the
 * display.  It is a plain byte sink; rendering reads the libtty screen
 * model afterwards, so the mirror can never re-enter the terminal.
 */
static int mirror_sink(void *ctx, const void *buf, size_t len)
{
    const char *p = buf;
    size_t done = 0;

    (void)ctx;
    while (done < len)
    {
        const int n = write(1, p + done, len - done);

        if (n <= 0)
            return -EIO;
        done += (size_t)n;
    }
    return (int)len;
}

/* ISIG/SIGWINCH sink: deliver to the tty's foreground process group. */
static void term_signal(void *ctx, int sig)
{
    (void)ctx;
    if (term_tty.fg_pgid > 0)
        kill(-term_tty.fg_pgid, sig);
}

/* Repaint every cell on the next pass (after a resize or a clear). */
static void term_invalidate(void)
{
    for (unsigned r = 0; r < GRID_MAX_ROWS; r++)
        for (unsigned c = 0; c < GRID_MAX_COLS; c++)
            shown[r][c].ch = 0xffff, shown[r][c].attr = 0xffff;
}

/* Deliver one processed input byte (or a zero-length EOF record) to the
 * client.  There is exactly one producer, so order is preserved without a
 * ring; a dead endpoint is retried instead of losing bytes. */
static void term_send_input(unsigned char byte, int eof)
{
    for (;;)
    {
        const int rc = eof ? send(term_in_ep, 0, 0, 0, 0, -1)
                           : send(term_in_ep, 1, byte, 0, 0, -1);

        if (rc >= 0)
            return;
        sleep(1);
    }
}

/*
 * Feed raw input bytes into the line discipline and deliver whatever became
 * readable.  Sending happens outside the tty lock: send() may block until
 * the client reads.
 */
static void term_feed(const void *buf, size_t n)
{
    unsigned char out[128];
    size_t out_len = 0;
    int eof = 0;

    term_lock();
    if (n)
        tty_input(&term_tty, buf, n);
    while (out_len < sizeof out)
    {
        const int r = tty_read(&term_tty, out + out_len, sizeof out - out_len);

        if (r > 0)
        {
            out_len += (size_t)r;
            continue;
        }
        if (r == 0 && ((term_tty.tio.c_lflag & ICANON) || out_len == 0))
            eof = 1;
        break;
    }
    (void)tty_drain(&term_tty);
    render_screen();
    term_unlock();

    for (size_t i = 0; i < out_len; i++)
        term_send_input(out[i], 0);
    if (eof)
        term_send_input(0, 1);
}

static void term_input_loop(void *arg)
{
    (void)arg;

    for (;;)
    {
        char c;
        const int n = display_read_input(display_fd, &c, 1);

        if (n == 1)
            term_feed(&c, 1);
        else
            sleep(1); /* no input source (or a transient error) */
    }
}

/*
 * Forwarded input: consrv owns the hardware queue, translates with its live
 * keymap and writes the bytes into the pipe init wired.  This thread is the
 * only reader of that pipe and feeds them into our line discipline, so the
 * session tty keeps owning termios, signals and the foreground group.
 */
static void term_forward_loop(void *arg)
{
    (void)arg;

    for (;;)
    {
        unsigned char buf[64];
        const int n = read(term_input_fd, buf, sizeof buf);

        if (n > 0)
        {
            term_feed(buf, (size_t)n);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        sleep(1); /* writer gone (service restart): keep the process shape */
    }
}

/* Drop bytes queued while no display terminal was reading (a restart gap).
 * init keeps both pipe ends, so EOF never tells us; stale keystrokes must
 * not land in the new session's shell. */
static void term_drain_forward(int fd)
{
    const int fl = fcntl(fd, F_GETFL, 0);
    char sink[64];

    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)
        return;
    while (read(fd, sink, sizeof sink) > 0)
        ;
    (void)fcntl(fd, F_SETFL, fl);
}

/* Answer one CONS control call on the terminal's page window. */
static void term_handle_ctl(mupix_ipc_msg_t *req)
{
    const uint32_t op = (uint32_t)req->words[0];
    const uint32_t len = (uint32_t)req->words[1];
    const uint32_t action = (uint32_t)req->words[2];
    const int cap = req->cap_fd;
    int32_t status = -EINVAL;
    int mapped = 0;

    if (req->proto == CONSOLE_CTL_PROTO && cap >= 0 && len > 0 &&
        len <= CONSOLE_CTL_PAYLOAD_MAX && term_shm_window &&
        shm_size(cap) >= (int)len)
    {
        if (shm_map(cap, term_shm_window, SHM_WRITABLE) < 0)
        {
            status = -EACCES;
        }
        else
        {
            mapped = 1;
            /* Keep a client from asking for a window larger than the
             * display grid the renderer can show. */
            if (op == CONSOLE_OP_SETWINSZ)
            {
                struct winsize *ws = term_shm_window;
                const unsigned max_rows =
                    screen_info.height / CELL_H < GRID_MAX_ROWS
                        ? screen_info.height / CELL_H : GRID_MAX_ROWS;
                const unsigned max_cols =
                    screen_info.width / CELL_W < GRID_MAX_COLS
                        ? screen_info.width / CELL_W : GRID_MAX_COLS;

                if (ws->ws_row > max_rows)
                    ws->ws_row = (unsigned short)max_rows;
                if (ws->ws_col > max_cols)
                    ws->ws_col = (unsigned short)max_cols;
            }
            term_lock();
            status = console_ctl_apply(&term_tty, op, action, term_shm_window,
                                       len);
            if (status == 0 && op == CONSOLE_OP_SETWINSZ)
            {
                term_invalidate();
                render_screen();
            }
            term_unlock();
        }
    }

    if (mapped)
        shm_unmap(term_shm_window);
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

/* Serve pending control calls on one endpoint (non-blocking). */
static void term_poll_ctl(int ep)
{
    for (;;)
    {
        mupix_ipc_msg_t req;

        ipc_msg_init(&req, 0);
        req.flags = IPC_FLAG_NONBLOCK;
        if (ipc_recv_v2(ep, &req) < 0)
            return;
        if (req.proto == CONSOLE_CTL_PROTO)
            term_handle_ctl(&req);
        else if (req.cap_fd >= 0)
            close(req.cap_fd);
    }
}

/* Control calls arrive on both endpoints; polling keeps them independent of
 * the blocking data receive and of the display input wait. */
static void term_ctl_loop(void *arg)
{
    (void)arg;

    for (;;)
    {
        term_poll_ctl(term_out_ep);
        term_poll_ctl(term_in_ep);
        {
            const struct timespec ts = { 0, 10 * 1000 * 1000 };

            (void)nanosleep(&ts, NULL);
        }
    }
}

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

/* Reserve one page for shm_map() of control payloads. */
static void *reserve_page(void)
{
    void *hint = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return NULL;
    if (munmap(hint, 4096) < 0)
        return NULL;
    return hint;
}

/* Terminal service: the session's fd 0/1/2 speak to this process.  When
 * @input_fd is valid it is the pipe read end carrying consrv's translated
 * input; otherwise this process reads the kernel console input itself. */
/* ------------------------------------------------------------------ */
/* /dev/tty1 (task 02 V7)                                              */
/* ------------------------------------------------------------------ */

/* The display terminal is published as /dev/tty1 and served from the
 * output endpoint loop, under term_lock like every other tty user. */
static int dev_term_open(void *ctx, const devfs_req_t *req, uint32_t *token)
{
    (void)ctx;
    (void)req;
    *token = 0;
    return 0;
}

static int dev_term_read(void *ctx, uint32_t token, uint64_t off, void *buf,
                         uint32_t len, uint32_t *done)
{
    int rc;

    (void)ctx;
    (void)token;
    (void)off;
    term_lock();
    rc = tty_read(&term_tty, buf, len);
    term_unlock();
    if (rc < 0)
        return rc;
    *done = (uint32_t)rc;
    return 0;
}

static int dev_term_write(void *ctx, uint32_t token, uint64_t off,
                          const void *buf, uint32_t len, uint32_t *done)
{
    int rc;

    (void)ctx;
    (void)token;
    (void)off;
    term_lock();
    rc = tty_write(&term_tty, buf, len);
    if (rc >= 0)
        (void)tty_drain(&term_tty);
    render_screen();
    term_unlock();
    if (rc < 0)
        return rc;
    *done = (uint32_t)rc;
    return 0;
}

static int dev_term_ctl(void *ctx, uint32_t token, uint32_t cmd, void *arg,
                        uint32_t len, uint32_t *out_len)
{
    int rc;

    (void)ctx;
    (void)token;
    term_lock();
    rc = tty_ioctl(&term_tty, cmd, arg);
    term_unlock();
    if (rc < 0)
        return rc;
    *out_len = len;
    return 0;
}

static int dev_term_close(void *ctx, uint32_t token)
{
    (void)ctx;
    (void)token;
    return 0;
}

static const devfs_server_ops_t g_dev_term_ops = {
    .open = dev_term_open,
    .read = dev_term_read,
    .write = dev_term_write,
    .ctl = dev_term_ctl,
    .close = dev_term_close,
};

static int term_service_main(int out_ep, int in_ep, int input_fd)
{
    struct winsize ws;

    term_out_ep = out_ep;
    term_in_ep = in_ep;
    if (input_fd >= 0)
    {
        term_input_fd = input_fd;
        term_drain_forward(input_fd);
    }

    if (display_info(display_fd, &screen_info) < 0)
    {
        printf("dispsrv: no display capability on fd %d\n", display_fd);
        return 1;
    }
    if (display_map(display_fd, DISP_FB_VA, 1) < 0)
    {
        printf("dispsrv: display_map failed\n");
        return 1;
    }

    screen.pixels = (uint8_t *)DISP_FB_VA;
    screen.width = screen_info.width;
    screen.height = screen_info.height;
    screen.pitch = screen_info.pitch;
    screen.bpp = screen_info.bpp;

    disp_fill_rect(&screen, 0, 0, (int)screen_info.width,
                   (int)screen_info.height, COL_BG);
    display_flush(display_fd, 0, 0, (int)screen_info.width,
                  (int)screen_info.height);

    /* The terminal owns the whole framebuffer, not a small corner of it. */
    unsigned sess_rows = screen_info.height / CELL_H;
    unsigned sess_cols = screen_info.width / CELL_W;
    if (sess_rows > GRID_MAX_ROWS)
        sess_rows = GRID_MAX_ROWS;
    if (sess_cols > GRID_MAX_COLS)
        sess_cols = GRID_MAX_COLS;
    if (sess_rows == 0)
        sess_rows = SESSION_ROWS;
    if (sess_cols == 0)
        sess_cols = SESSION_COLS;

    if (tty_init(&term_tty, sess_rows, sess_cols) < 0)
    {
        printf("dispsrv: cannot create the terminal\n");
        return 1;
    }
    tty_set_output(&term_tty, mirror_sink, NULL);
    tty_set_clock(&term_tty, tty_clock, NULL);
    tty_set_signal(&term_tty, term_signal, NULL);
    (void)tty_set_foreground(&term_tty, getpgrp());
    console_tty_defaults(&term_tty);

    /* Publish the display terminal as /dev/tty1 (a restart replaces its
     * previous generation; the service uid owns the old node). */
    {
        mupix_dev_sec_t sec = { MUPIX_UID_DISPLAY, MUPIX_GID_TTY, 0666 };

        (void)dev_unregister("tty1");
        if (dev_register("tty1", out_ep, DEVFS_TYPE_CHR, &sec) < 0)
            printf("dispsrv: cannot publish /dev/tty1\n");
    }

    memset(&ws, 0, sizeof ws);
    ws.ws_row = (unsigned short)sess_rows;
    ws.ws_col = (unsigned short)sess_cols;
    ws.ws_xpixel = (unsigned short)screen_info.width;
    ws.ws_ypixel = (unsigned short)screen_info.height;
    (void)tty_ioctl(&term_tty, TIOCSWINSZ, &ws);

    term_invalidate();
    render_screen();

    term_shm_window = reserve_page();

    static unsigned char stacks[2][16384] __attribute__((aligned(16)));
    if (mupix_thread_start(term_input_fd >= 0 ? term_forward_loop
                                              : term_input_loop,
                           NULL,
                           (uintptr_t)stacks[0] + sizeof(stacks[0]),
                           0, NULL, NULL, 0) <= 0 ||
        mupix_thread_start(term_ctl_loop, NULL,
                           (uintptr_t)stacks[1] + sizeof(stacks[1]),
                           0, NULL, NULL, 0) <= 0)
    {
        static const char msg[] = "dispsrv: cannot start terminal threads\n";

        write(2, msg, sizeof(msg) - 1);
        return 1;
    }

    for (;;)
    {
        uintptr_t msg[4];
        int cap = -1;

        if (recv(out_ep, msg, &cap) < 0)
        {
            sleep(1);
            continue;
        }
        if (cap >= 0 && msg[0] == DEVFS_MSG_REQ)
        {
            const int st = devfs_server_handle(cap, &g_dev_term_ops, NULL);

            close(cap);
            (void)reply((uintptr_t)st, 0, 0, 0);
            continue;
        }
        if (cap >= 0)
            close(cap);
        if (msg[0] == 0 || msg[0] > 3 * sizeof(uintptr_t))
            continue;

        term_lock();
        (void)tty_write(&term_tty, &msg[1], msg[0]);
        (void)tty_drain(&term_tty);
        render_screen();
        term_unlock();
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Window compositing                                                  */
/* ------------------------------------------------------------------ */

static void draw_window_frame(void)
{
    disp_fill_rect(&screen, WIN_X - 4, WIN_Y - 4,
                   (int)DISP_SURFACE_WIDTH + 8, 4, COL_FRAME);
    disp_fill_rect(&screen, WIN_X - 4, WIN_Y + (int)DISP_SURFACE_HEIGHT,
                   (int)DISP_SURFACE_WIDTH + 8, 4, COL_FRAME);
    disp_fill_rect(&screen, WIN_X - 4, WIN_Y, 4, (int)DISP_SURFACE_HEIGHT,
                   COL_FRAME);
    disp_fill_rect(&screen, WIN_X + (int)DISP_SURFACE_WIDTH, WIN_Y, 4,
                   (int)DISP_SURFACE_HEIGHT, COL_FRAME);

    disp_fill_rect(&screen, WIN_X, WIN_Y, (int)DISP_SURFACE_WIDTH,
                   (int)DISP_SURFACE_HEIGHT, COL_SURF);
    disp_draw_text(&screen, WIN_X, WIN_Y - 14, "term client", COL_TITLE,
                   COL_BG);
    mark_damage(WIN_X - 4, WIN_Y - 14, (int)DISP_SURFACE_WIDTH + 8,
                (int)DISP_SURFACE_HEIGHT + 18);
}

static void handle_connect(int client_ep)
{
    if (client_ep < 0)
    {
        grid_puts("connect: no capability in the message\n");
        flush_damage();
        return;
    }

    surface_fd = shm_create(DISP_SURFACE_STRIDE * DISP_SURFACE_HEIGHT);
    if (surface_fd < 0 ||
        shm_map(surface_fd, DISP_SURFACE_VA, SHM_WRITABLE) < 0)
    {
        grid_puts("connect: cannot create/map the surface\n");
        send(client_ep, DISP_MSG_SURFACE, 0, 0, 0, -1);
        close(client_ep);
        flush_damage();
        return;
    }

    surface_pixels = (uint8_t *)DISP_SURFACE_VA;

    if (send(client_ep, DISP_MSG_SURFACE, DISP_SURFACE_WIDTH,
             DISP_SURFACE_HEIGHT, DISP_SURFACE_STRIDE, surface_fd) < 0)
        grid_puts("connect: surface capability transfer failed\n");
    else
        grid_puts("client connected: 320x200 surface granted\n");

    /* The client endpoint is one-shot: the answer above is all it gets. */
    close(client_ep);

    draw_window_frame();
    flush_damage();
}

static void handle_damage(const uintptr_t *msg)
{
    int x = (int)msg[1];
    int y = (int)msg[2];
    uint32_t w = disp_unpack_w(msg[3]);
    uint32_t h = disp_unpack_h(msg[3]);
    disp_surface src;

    if (!surface_pixels)
        return;

    /* Clamp the client rectangle to the surface. */
    if (x < 0)
    {
        w = (uint32_t)((int)w + x);
        x = 0;
    }
    if (y < 0)
    {
        h = (uint32_t)((int)h + y);
        y = 0;
    }
    if (x >= (int)DISP_SURFACE_WIDTH || y >= (int)DISP_SURFACE_HEIGHT)
        return;
    if (w > DISP_SURFACE_WIDTH - (uint32_t)x)
        w = DISP_SURFACE_WIDTH - (uint32_t)x;
    if (h > DISP_SURFACE_HEIGHT - (uint32_t)y)
        h = DISP_SURFACE_HEIGHT - (uint32_t)y;
    if (w == 0 || h == 0)
        return;

    src.pixels = surface_pixels;
    src.width = DISP_SURFACE_WIDTH;
    src.height = DISP_SURFACE_HEIGHT;
    src.pitch = DISP_SURFACE_STRIDE;
    src.bpp = DISP_SURFACE_BPP;

    /* The surface is 32 bpp and the window is fixed: blit it whole, then
     * flush exactly the rectangle the client reported. */
    disp_blit(&screen, &src, WIN_X, WIN_Y);
    mark_damage(WIN_X + x, WIN_Y + y, (int)w, (int)h);
    flush_damage();

    grid_puts("damage ");
    grid_putdec((uint32_t)x);
    grid_putc(',');
    grid_putdec((uint32_t)y);
    grid_putc(' ');
    grid_putdec(w);
    grid_putc('x');
    grid_putdec(h);
    grid_putc('\n');
    flush_damage();
}

/* Feed one byte from the input forwarder into the terminal.  The terminal
 * echoes and line-edits on its own screen model; a completed line is drained
 * (it is already displayed).  Returns 1 when the user asked to quit with q. */
static int handle_key(char c)
{
    unsigned char ch = (unsigned char)c;
    unsigned char out[64];
    const int saved = term_tty.nonblock;

    (void)tty_input(&term_tty, &ch, 1);
    tty_set_nonblock(&term_tty, 1);
    while (tty_read(&term_tty, out, sizeof out) > 0)
        ;
    tty_set_nonblock(&term_tty, saved);
    (void)tty_drain(&term_tty);
    render_screen();
    return c == 'q';
}

/* ------------------------------------------------------------------ */
/* Input forwarder                                                     */
/* ------------------------------------------------------------------ */

static void input_loop(int disp_fd, int ep)
{
    for (;;)
    {
        char c;
        int n = display_read_input(disp_fd, &c, 1);

        if (n == 1)
        {
            if (send(ep, DISP_MSG_KEY, (uintptr_t)(unsigned char)c, 0, 0,
                     -1) < 0)
                break;
        }
        else
        {
            /* No input source (or a transient error): don't spin. */
            sleep(1);
        }
    }

    exit(0);
}

static void decimal_arg(int value, char *buf, int cap)
{
    char tmp[12];
    int n = 0;
    int i = 0;

    if (value == 0)
        tmp[n++] = '0';
    while (value > 0 && n < (int)sizeof(tmp))
    {
        tmp[n++] = (char)('0' + value % 10);
        value /= 10;
    }
    while (n > 0 && i < cap - 1)
        buf[i++] = tmp[--n];
    buf[i] = '\0';
}

/* ------------------------------------------------------------------ */
/* Demo session (no endpoint arguments): composite a term client       */
/* ------------------------------------------------------------------ */

static int demo_main(void)
{
    int input_pid;
    int client_pid;
    int messages = 0;
    int quit = 0;
    int quit_by_key = 0;

    if (display_info(display_fd, &screen_info) < 0)
    {
        printf("dispsrv: no display capability on fd %d\n", display_fd);
        return 1;
    }


    server_ep = endpoint_create();
    if (server_ep < 0)
    {
        printf("dispsrv: endpoint_create failed\n");
        return 1;
    }

    /*
     * Fork the children before mapping the framebuffer: a fork eagerly
     * copies the parent's user pages, and the framebuffer mapping belongs
     * to this address space only (shm mappings are not inherited).
     */
    input_pid = fork();
    if (input_pid == 0)
        input_loop(display_fd, server_ep);

    client_pid = fork();
    if (client_pid == 0)
    {
        char ep_arg[16];
        char *args[3];

        decimal_arg(server_ep, ep_arg, sizeof(ep_arg));
        args[0] = (char *)"term";
        args[1] = ep_arg;
        args[2] = NULL;
        execve("term", args, NULL);
        printf("dispsrv: cannot exec term\n");
        exit(1);
    }

    /* Now own the pixels: map the framebuffer writable. */
    if (display_map(display_fd, DISP_FB_VA, 1) < 0)
    {
        printf("dispsrv: display_map failed\n");
        return 1;
    }

    screen.pixels = (uint8_t *)DISP_FB_VA;
    screen.width = screen_info.width;
    screen.height = screen_info.height;
    screen.pitch = screen_info.pitch;
    screen.bpp = screen_info.bpp;

    /* Take the screen over from the kernel text console. */
    disp_fill_rect(&screen, 0, 0, (int)screen_info.width,
                   (int)screen_info.height, COL_BG);
    display_flush(display_fd, 0, 0, (int)screen_info.width,
                  (int)screen_info.height);

    /* The text terminal runs the shared libtty state machine; its window is
     * the text grid, with the real surface size kept in the pixel fields.
     * The display tty has no fd-based control path yet (the console
     * protocol belongs to consrv), so no ISIG/SIGWINCH hook is installed
     * and its foreground process group stays 0. */
    if (tty_init(&term_tty, DEMO_ROWS, DEMO_COLS) < 0)
    {
        printf("dispsrv: cannot create the terminal\\n");
        return 1;
    }
    tty_set_output(&term_tty, tty_sink, NULL);
    tty_set_clock(&term_tty, tty_clock, NULL);
    {
        struct winsize ws;

        memset(&ws, 0, sizeof ws);
        ws.ws_row = DEMO_ROWS;
        ws.ws_col = DEMO_COLS;
        ws.ws_xpixel = (unsigned short)screen_info.width;
        ws.ws_ypixel = (unsigned short)screen_info.height;
        (void)tty_ioctl(&term_tty, TIOCSWINSZ, &ws);
    }

    grid_clear();
    grid_puts("MUPIX DISPLAY SERVER\n");
    grid_puts("fb ");
    grid_putdec(screen_info.width);
    grid_putc('x');
    grid_putdec(screen_info.height);
    grid_puts(" pitch ");
    grid_putdec(screen_info.pitch);
    grid_puts(" bpp ");
    grid_putdec(screen_info.bpp);
    grid_puts("\nendpoint fd ");
    grid_putdec((uint32_t)server_ep);
    grid_puts("\nwaiting for clients...\n");
    flush_damage();

    while (!quit)
    {
        uintptr_t msg[4];
        int cap = -1;

        if (recv(server_ep, msg, &cap) < 0)
        {
            printf("dispsrv: recv failed\n");
            break;
        }
        messages++;

        switch (msg[0])
        {
        case DISP_MSG_CONNECT:
            handle_connect(cap);
            break;

        case DISP_MSG_DAMAGE:
            handle_damage(msg);
            break;

        case DISP_MSG_KEY:
            if (handle_key((char)msg[1]))
            {
                quit = 1;
                quit_by_key = 1;
            }
            break;

        case DISP_MSG_EXIT:
            grid_puts("client exit\n");
            flush_damage();
            quit = 1;
            break;

        default:
            printf("dispsrv: unknown message %d\n", (int)msg[0]);
            break;
        }

        if (messages >= MAX_MESSAGES)
        {
            quit = 1;
        }
    }

    grid_puts("shutdown\n");
    flush_damage();

    /*
     * Keep the final frame on screen long enough for the host to dump it.
     * Power management belongs to the PID 1 shutdown coordinator (plan
     * 0.10-03 §3.8), so the display server only exits; the 'q' key means
     * the user asked to quit: no delay.
     */
    if (!quit_by_key)
        sleep(SHUTDOWN_DELAY_TICKS);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Entry                                                               */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    display_fd = MUPIX_DISPLAY_FD;

    /*
     * With endpoint arguments init spawned this as the session terminal
     * service; without them it is the standalone display demo.  The
     * optional third argument is the forwarded-input pipe from consrv.
     */
    if (argc >= 3)
    {
        const int out_ep = parse_fd(argv[1]);
        const int in_ep = parse_fd(argv[2]);
        int input_fd = -1;

        if (out_ep < 0 || in_ep < 0)
        {
            static const char msg[] = "dispsrv: bad endpoint fd\n";

            write(2, msg, sizeof(msg) - 1);
            return 1;
        }
        if (argc >= 4)
        {
            input_fd = parse_fd(argv[3]);
            if (input_fd < 0)
            {
                static const char msg[] = "dispsrv: bad input fd\n";

                write(2, msg, sizeof(msg) - 1);
                return 1;
            }
        }
        return term_service_main(out_ep, in_ep, input_fd);
    }

    return demo_main();
}
