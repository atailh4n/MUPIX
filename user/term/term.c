// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/term/term.c - the display server's demo client.
 *
 * Connects to the display server endpoint inherited from the server (its
 * descriptor number is argv[1]), receives a shared-memory surface by
 * capability transfer, draws a recognizable pattern into it, reports
 * damage a few times, sends one key message and exits.
 */
#include <display.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "disp_draw.h"
#include "disp_protocol.h"
#include "displib.h"

#define TERM_BG     0x00102040u
#define TERM_FRAME  0x00FF3030u
#define TERM_TEXT   0x0000FF00u
#define TERM_MARK   0x00FFD700u
#define TERM_LINE   0x0000FFFFu

static int parse_dec(const char *s)
{
    int value = 0;

    while (*s >= '0' && *s <= '9')
        value = value * 10 + (*s++ - '0');
    return value;
}

static void out(const char *s)
{
    size_t n = strlen(s);

    while (n > 0)
    {
        int w = write(1, s, n);

        if (w <= 0)
            break;
        s += w;
        n -= (size_t)w;
    }
}

int main(int argc, char *argv[])
{
    disp_surface surface;
    int surface_fd = -1;
    int srv_fd;

    if (argc < 2)
    {
        out("term: usage: term <display-server-endpoint-fd>\n");
        return 1;
    }
    srv_fd = parse_dec(argv[1]);

    if (disp_connect(srv_fd, &surface_fd) < 0)
    {
        printf("term: connect failed (srv fd %d, errno %d)\n", srv_fd, errno);
        return 1;
    }

    out("term: connected, surface fd received by capability transfer\n");

    if (shm_map(surface_fd, DISP_SURFACE_VA, SHM_WRITABLE) < 0)
    {
        out("term: cannot map the surface\n");
        return 1;
    }

    surface.pixels = (uint8_t *)DISP_SURFACE_VA;
    surface.width = DISP_SURFACE_WIDTH;
    surface.height = DISP_SURFACE_HEIGHT;
    surface.pitch = DISP_SURFACE_STRIDE;
    surface.bpp = DISP_SURFACE_BPP;

    /* Background, then a red frame, then text and two colour markers. */
    disp_fill_rect(&surface, 0, 0, (int)surface.width, (int)surface.height,
                   TERM_BG);
    disp_damage(srv_fd, 0, 0, (int)surface.width, (int)surface.height);

    disp_fill_rect(&surface, 4, 4, (int)surface.width - 8, 4, TERM_FRAME);
    disp_fill_rect(&surface, 4, (int)surface.height - 8,
                   (int)surface.width - 8, 4, TERM_FRAME);
    disp_fill_rect(&surface, 4, 4, 4, (int)surface.height - 8, TERM_FRAME);
    disp_fill_rect(&surface, (int)surface.width - 8, 4, 4,
                   (int)surface.height - 8, TERM_FRAME);
    /* The whole frame changed, not just its top edge. */
    disp_damage(srv_fd, 4, 4, (int)surface.width - 8,
                (int)surface.height - 8);

    disp_fill_rect(&surface, 20, 30, 48, 48, TERM_MARK);
    disp_fill_rect(&surface, 30, 120, 260, 3, TERM_LINE);
    disp_draw_text(&surface, 132, 90, "TERM OK", TERM_TEXT, TERM_BG);
    /* Union of the marker, the line and the text. */
    disp_damage(srv_fd, 20, 30, 272, 93);

    out("term: three damage messages sent\n");

    /* Exercise the KEY path too (the server echoes it in its terminal). */
    if (send(srv_fd, DISP_MSG_KEY, (uintptr_t)'k', 0, 0, -1) < 0)
        out("term: key send failed\n");

    disp_exit(srv_fd);
    out("term: exit message sent\n");
    return 0;
}
