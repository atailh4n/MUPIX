/*
 * user/dispsrv/dispsrv.c - the MUPIX display server.
 *
 * Owns the framebuffer through the display capability inherited from init
 * (fd 3), serves window surfaces to clients over capability-based IPC and
 * composites them with its own text terminal.
 *
 * Processes:
 *   dispsrv   this program: maps the framebuffer, creates the endpoint,
 *             forks the input forwarder and the demo client, then serves
 *             messages and composites.
 *   forwarder a forked child looping display_read_input() -> KEY message.
 *   term      the forked/exec'd demo client (user/term): CONNECT, draws
 *             into the surface it receives, sends DAMAGE/KEY/EXIT.
 *
 * The server shuts the machine down cleanly after the client exits (with a
 * delay so a screendump can be taken), after a defined number of messages,
 * or immediately on the 'q' key.
 */
#include <display.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "disp_draw.h"
#include "disp_protocol.h"
#include "displib.h"

#define GRID_COLS 80
#define GRID_ROWS 25
#define CELL_W 8
#define CELL_H 8
#define TEXT_W (GRID_COLS * CELL_W)
#define TEXT_H (GRID_ROWS * CELL_H)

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

static char grid[GRID_ROWS][GRID_COLS];
static int grid_row;
static int grid_col;

static int dmg_x0, dmg_y0, dmg_x1, dmg_y1;
static int dmg_valid;

static int surface_fd = -1;
static uint8_t *surface_pixels;

static char line[64];
static int line_len;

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
/* The server's own 80x25 text grid                                    */
/* ------------------------------------------------------------------ */

static void render_cell(int row, int col)
{
    disp_draw_char(&screen, col * CELL_W, row * CELL_H, grid[row][col],
                   COL_FG, COL_BG);
    mark_damage(col * CELL_W, row * CELL_H, CELL_W, CELL_H);
}

static void grid_clear(void)
{
    for (int r = 0; r < GRID_ROWS; r++)
        for (int c = 0; c < GRID_COLS; c++)
            grid[r][c] = ' ';
    grid_row = 0;
    grid_col = 0;
}

static void grid_putc(char ch)
{
    if (ch == '\n')
    {
        grid_col = 0;
        grid_row++;
    }
    else if (ch == '\r')
    {
        grid_col = 0;
    }
    else if (ch == '\b')
    {
        if (grid_col > 0)
        {
            grid_col--;
            grid[grid_row][grid_col] = ' ';
            render_cell(grid_row, grid_col);
        }
    }
    else if (ch >= 32 && ch < 127)
    {
        if (grid_row >= GRID_ROWS)
            grid_row = 0;
        grid[grid_row][grid_col] = ch;
        render_cell(grid_row, grid_col);
        grid_col++;
        if (grid_col >= GRID_COLS)
        {
            grid_col = 0;
            grid_row++;
        }
    }

    if (grid_row >= GRID_ROWS)
        grid_row = 0;
}

static void grid_puts(const char *s)
{
    while (s && *s)
        grid_putc(*s++);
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

static void handle_key(char c)
{
    grid_puts("key ");
    grid_putc((c >= 32 && c < 127) ? c : '?');
    grid_puts("\n");

    if (c == '\n' || c == '\r')
    {
        /* Echo the completed line, then start a new one. */
        grid_puts("> ");
        grid_puts(line);
        grid_puts("\n");
        line_len = 0;
        line[0] = '\0';
    }
    else
    {
        if (c == '\b')
        {
            if (line_len > 0)
                line_len--;
        }
        else if (c >= 32 && c < 127 && line_len < (int)sizeof(line) - 1)
        {
            line[line_len++] = c;
        }
        line[line_len] = '\0';

        /* Current line with the cursor at the end. */
        grid_puts("> ");
        grid_puts(line);
        grid_puts("_\n");
    }

    flush_damage();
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
/* Main                                                                */
/* ------------------------------------------------------------------ */

int main(void)
{
    int input_pid;
    int client_pid;
    int messages = 0;
    int quit = 0;
    int quit_by_key = 0;

    display_fd = MUPIX_DISPLAY_FD;

    if (display_info(display_fd, &screen_info) < 0)
    {
        printf("dispsrv: no display capability on fd %d\n", display_fd);
        return 1;
    }

    printf("dispsrv: display %dx%d pitch %d bpp %d\n",
           (int)screen_info.width, (int)screen_info.height,
           (int)screen_info.pitch, (int)screen_info.bpp);

    server_ep = endpoint_create();
    if (server_ep < 0)
    {
        printf("dispsrv: endpoint_create failed\n");
        return 1;
    }
    printf("dispsrv: endpoint fd %d\n", server_ep);

    /*
     * Fork the children before mapping the framebuffer: a fork eagerly
     * copies the parent's user pages, and the framebuffer mapping belongs
     * to this address space only (shm mappings are not inherited).
     */
    input_pid = fork();
    if (input_pid == 0)
        input_loop(display_fd, server_ep);
    printf("dispsrv: input forwarder pid %d\n", input_pid);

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
    printf("dispsrv: client pid %d\n", client_pid);

    /* Now own the pixels: map the framebuffer writable. */
    printf("dispsrv: mapping the framebuffer\n");
    if (display_map(display_fd, DISP_FB_VA, 1) < 0)
    {
        printf("dispsrv: display_map failed\n");
        return 1;
    }
    printf("dispsrv: framebuffer mapped, the kernel text console detached\n");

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
            printf("dispsrv: CONNECT (cap fd %d)\n", cap);
            handle_connect(cap);
            break;

        case DISP_MSG_DAMAGE:
            printf("dispsrv: DAMAGE %d,%d %dx%d\n", (int)msg[1], (int)msg[2],
                   (int)disp_unpack_w(msg[3]), (int)disp_unpack_h(msg[3]));
            handle_damage(msg);
            break;

        case DISP_MSG_KEY:
            printf("dispsrv: KEY %d\n", (int)(unsigned char)msg[1]);
            handle_key((char)msg[1]);
            if ((char)msg[1] == 'q')
            {
                quit = 1;
                quit_by_key = 1;
            }
            break;

        case DISP_MSG_EXIT:
            printf("dispsrv: EXIT from client\n");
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
            printf("dispsrv: message limit reached (%d)\n", messages);
            quit = 1;
        }
    }

    grid_puts("shutdown\n");
    flush_damage();

    /*
     * Keep the final frame on screen long enough for the host to dump it,
     * then power off so the QEMU test terminates by itself.  The 'q' key
     * means the user asked to quit: no delay.
     */
    if (!quit_by_key)
        sleep(SHUTDOWN_DELAY_TICKS);

    printf("dispsrv: shutting down\n");
    shutdown();
    return 0;
}
