// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/stty/stty.c - inspect and change terminal settings (plan 00 T10).
 *
 * The terminal belongs to the console service, so every operation is a
 * tcgetattr()/tcsetattr()/ioctl() request on a console descriptor
 * (libc/src/console.c).  By default fd 0 is used, like POSIX stty;
 * `-F fd` selects another descriptor.
 *
 *   stty -a              all flags, control characters, rows/cols
 *   stty                 the flags that differ from the "sane" set
 *   stty raw             cfmakeraw()-style raw mode
 *   stty sane            cooked defaults
 *   stty rows N cols M   set the window size (either one alone works)
 *   stty [-]flag ...     set/clear a named flag (e.g. stty -echo icanon)
 */
#include <console.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

/* libc has no stderr stream or strerror(): name the errors stty can see. */
static const char *err_name(int err)
{
    switch (err)
    {
    case ENOTTY:
        return "not a terminal";
    case EINVAL:
        return "invalid argument";
    case EACCES:
        return "permission denied";
    case EBADF:
        return "bad file descriptor";
    case EPIPE:
        return "console service is not running";
    case ENOMEM:
        return "out of memory";
    default:
        return "I/O error";
    }
}

static void report(int fd, int err)
{
    char num[12];
    int n = 0;

    printf("stty: fd %d: %s (errno ", fd, err_name(err));
    if (err == 0)
        num[n++] = '0';
    while (err > 0 && n < (int)sizeof(num)) {
        num[n++] = (char)('0' + err % 10);
        err /= 10;
    }
    while (n > 0)
        putchar(num[--n]);
    printf(")\n");
}

typedef struct flag_desc
{
    const char *name;
    size_t      offset; /* offsetof(struct termios, field) is not in libc */
    tcflag_t    mask;
} flag_desc_t;

#define FLAG(name, field, bit) \
    { name, __builtin_offsetof(struct termios, field), bit }

static const flag_desc_t g_iflags[] = {
    FLAG("ignbrk", c_iflag, IGNBRK), FLAG("brkint", c_iflag, BRKINT),
    FLAG("ignpar", c_iflag, IGNPAR), FLAG("parmrk", c_iflag, PARMRK),
    FLAG("inpck", c_iflag, INPCK),   FLAG("istrip", c_iflag, ISTRIP),
    FLAG("inlcr", c_iflag, INLCR),   FLAG("igncr", c_iflag, IGNCR),
    FLAG("icrnl", c_iflag, ICRNL),   FLAG("ixon", c_iflag, IXON),
    FLAG("ixany", c_iflag, IXANY),   FLAG("ixoff", c_iflag, IXOFF),
    FLAG("imaxbel", c_iflag, IMAXBEL),
};

static const flag_desc_t g_oflags[] = {
    FLAG("opost", c_oflag, OPOST), FLAG("onlcr", c_oflag, ONLCR),
    FLAG("ocrnl", c_oflag, OCRNL), FLAG("onocr", c_oflag, ONOCR),
    FLAG("onlret", c_oflag, ONLRET),
};

static const flag_desc_t g_cflags[] = {
    FLAG("parenb", c_cflag, PARENB), FLAG("parodd", c_cflag, PARODD),
    FLAG("cstopb", c_cflag, CSTOPB), FLAG("cread", c_cflag, CREAD),
    FLAG("clocal", c_cflag, CLOCAL), FLAG("hupcl", c_cflag, HUPCL),
};

static const flag_desc_t g_lflags[] = {
    FLAG("isig", c_lflag, ISIG),       FLAG("icanon", c_lflag, ICANON),
    FLAG("echo", c_lflag, ECHO),       FLAG("echoe", c_lflag, ECHOE),
    FLAG("echok", c_lflag, ECHOK),     FLAG("echonl", c_lflag, ECHONL),
    FLAG("echoctl", c_lflag, ECHOCTL), FLAG("echoke", c_lflag, ECHOKE),
    FLAG("iexten", c_lflag, IEXTEN),   FLAG("noflsh", c_lflag, NOFLSH),
    FLAG("tostop", c_lflag, TOSTOP),
};

typedef struct flag_group
{
    const char       *name;
    const flag_desc_t *flags;
    size_t            count;
} flag_group_t;

#define GROUP(name, table) { name, table, sizeof(table) / sizeof(table[0]) }

static const flag_group_t g_groups[] = {
    GROUP("iflag", g_iflags), GROUP("oflag", g_oflags),
    GROUP("cflag", g_cflags), GROUP("lflag", g_lflags),
};

static tcflag_t *flag_field(struct termios *tio, const flag_desc_t *f)
{
    return (tcflag_t *)((char *)tio + f->offset);
}

/* Print one control character: ^X, <undef> or a decimal value. */
static void print_cc(const struct termios *tio, int idx, const char *name,
                     int last)
{
    const unsigned char c = tio->c_cc[idx];

    printf("%s = ", name);
    if (c == 0)
        printf("<undef>");
    else if (c == 0x7f)
        printf("^?");
    else if (c < 0x20)
        printf("^%c", c + '@');
    else
        printf("%c", c);
    if (!last)
        printf("; ");
}

/* speed_t is the Bxxx encoding; print the baud number like a real stty. */
static unsigned speed_baud(speed_t speed)
{
    switch (speed)
    {
    case B0: return 0;
    case B50: return 50;
    case B75: return 75;
    case B110: return 110;
    case B134: return 134;
    case B150: return 150;
    case B200: return 200;
    case B300: return 300;
    case B600: return 600;
    case B1200: return 1200;
    case B1800: return 1800;
    case B2400: return 2400;
    case B4800: return 4800;
    case B9600: return 9600;
    case B19200: return 19200;
    case B38400: return 38400;
    case B57600: return 57600;
    case B115200: return 115200;
    case B230400: return 230400;
    default: return (unsigned)speed;
    }
}

static int print_all(int fd, int verbose)
{
    struct termios tio;
    struct winsize ws;

    if (tcgetattr(fd, &tio) < 0)
    {
        report(fd, errno);
        return 1;
    }
    memset(&ws, 0, sizeof ws);
    (void)ioctl(fd, TIOCGWINSZ, &ws);

    printf("speed %u baud; rows %u; columns %u;\n",
           speed_baud(cfgetospeed(&tio)), (unsigned)ws.ws_row,
           (unsigned)ws.ws_col);

    print_cc(&tio, VINTR, "intr", 0);
    print_cc(&tio, VQUIT, "quit", 0);
    print_cc(&tio, VERASE, "erase", 0);
    print_cc(&tio, VKILL, "kill", 0);
    print_cc(&tio, VEOF, "eof", 0);
    print_cc(&tio, VEOL, "eol", 0);
    print_cc(&tio, VEOL2, "eol2", 0);
    print_cc(&tio, VSTART, "start", 0);
    print_cc(&tio, VSTOP, "stop", 0);
    print_cc(&tio, VSUSP, "susp", 0);
    print_cc(&tio, VREPRINT, "rprnt", 0);
    print_cc(&tio, VWERASE, "werase", 0);
    print_cc(&tio, VLNEXT, "lnext", 0);
    print_cc(&tio, VDISCARD, "discard", 0);
    printf("min = %u; time = %u;\n", tio.c_cc[VMIN], tio.c_cc[VTIME]);

    for (size_t g = 0; g < sizeof g_groups / sizeof g_groups[0]; g++)
    {
        const flag_group_t *grp = &g_groups[g];

        if (verbose)
            printf("%s: ", grp->name);
        for (size_t i = 0; i < grp->count; i++)
        {
            const flag_desc_t *f = &grp->flags[i];
            const tcflag_t v = *flag_field(&tio, f);

            printf("%s%s", (v & f->mask) ? "" : "-", f->name);
            printf(" ");
        }
        printf("\n");
    }
    return 0;
}

/* Find a flag by name; returns the group or NULL. */
static const flag_desc_t *find_flag(const char *name)
{
    for (size_t g = 0; g < sizeof g_groups / sizeof g_groups[0]; g++)
        for (size_t i = 0; i < g_groups[g].count; i++)
            if (strcmp(g_groups[g].flags[i].name, name) == 0)
                return &g_groups[g].flags[i];
    return NULL;
}

static void sane(struct termios *tio)
{
    tio->c_iflag = ICRNL | IXON;
    tio->c_oflag = OPOST | ONLCR;
    tio->c_cflag = CS8 | CREAD | HUPCL;
    tio->c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL |
                   ECHOKE | IEXTEN;
    tio->c_cc[VINTR] = 0x03;    /* ^C */
    tio->c_cc[VQUIT] = 0x1c;    /* ^\ */
    tio->c_cc[VERASE] = 0x7f;   /* DEL */
    tio->c_cc[VKILL] = 0x15;    /* ^U */
    tio->c_cc[VEOF] = 0x04;     /* ^D */
    tio->c_cc[VEOL] = 0;
    tio->c_cc[VEOL2] = 0;
    tio->c_cc[VSTART] = 0x11;   /* ^Q */
    tio->c_cc[VSTOP] = 0x13;    /* ^S */
    tio->c_cc[VSUSP] = 0x1a;    /* ^Z */
    tio->c_cc[VREPRINT] = 0x12; /* ^R */
    tio->c_cc[VWERASE] = 0x17;  /* ^W */
    tio->c_cc[VLNEXT] = 0x16;   /* ^V */
    tio->c_cc[VDISCARD] = 0x0f; /* ^O */
    tio->c_cc[VMIN] = 1;
    tio->c_cc[VTIME] = 0;
}

static void make_raw(struct termios *tio)
{
    tio->c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR |
                      ICRNL | IXON);
    tio->c_oflag &= ~OPOST;
    tio->c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    tio->c_cflag &= ~CSIZE;
    tio->c_cflag |= CS8;
    tio->c_cc[VMIN] = 1;
    tio->c_cc[VTIME] = 0;
}

static int parse_uint(const char *s, unsigned *out)
{
    unsigned v = 0;

    if (!s || !*s)
        return -1;
    while (*s)
    {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (unsigned)(*s - '0');
        s++;
    }
    *out = v;
    return 0;
}

int main(int argc, char **argv)
{
    int fd = 0;
    int i = 1;
    int verbose = 0;

    if (i < argc && strcmp(argv[i], "-F") == 0 && i + 1 < argc)
    {
        unsigned v;
        if (parse_uint(argv[i + 1], &v) < 0)
        {
            printf("stty: bad fd\n");
            return 1;
        }
        fd = (int)v;
        i += 2;
    }
    if (i < argc && strcmp(argv[i], "-a") == 0)
    {
        verbose = 1;
        i++;
    }
    if (i >= argc)
        return print_all(fd, verbose);

    /* Changes are applied to one working copy and written back once. */
    struct termios tio;
    struct winsize ws;
    int attr_dirty = 0;
    int size_dirty = 0;
    int have_attr = 0;
    int have_size = 0;

    for (; i < argc; i++)
    {
        const char *arg = argv[i];

        if (strcmp(arg, "raw") == 0 || strcmp(arg, "sane") == 0)
        {
            if (!have_attr)
            {
                if (tcgetattr(fd, &tio) < 0)
                {
                    report(fd, errno);
                    return 1;
                }
                have_attr = 1;
            }
            if (arg[0] == 'r')
                make_raw(&tio);
            else
                sane(&tio);
            attr_dirty = 1;
            continue;
        }

        if (strcmp(arg, "rows") == 0 || strcmp(arg, "cols") == 0)
        {
            unsigned v;

            if (i + 1 >= argc || parse_uint(argv[i + 1], &v) < 0 || v == 0)
            {
                printf("stty: %s needs a positive number\n", arg);
                return 1;
            }
            if (!have_size)
            {
                memset(&ws, 0, sizeof ws);
                (void)ioctl(fd, TIOCGWINSZ, &ws);
                have_size = 1;
            }
            if (arg[0] == 'r')
                ws.ws_row = (unsigned short)v;
            else
                ws.ws_col = (unsigned short)v;
            size_dirty = 1;
            i++;
            continue;
        }

        {
            int clear = 0;
            const char *name = arg;

            if (*name == '-')
            {
                clear = 1;
                name++;
            }
            const flag_desc_t *f = find_flag(name);

            if (!f)
            {
                printf("stty: unknown option %s\n", arg);
                return 1;
            }
            if (!have_attr)
            {
                if (tcgetattr(fd, &tio) < 0)
                {
                    report(fd, errno);
                    return 1;
                }
                have_attr = 1;
            }
            if (clear)
                *flag_field(&tio, f) &= ~f->mask;
            else
                *flag_field(&tio, f) |= f->mask;
            attr_dirty = 1;
        }
    }

    if (size_dirty && ioctl(fd, TIOCSWINSZ, &ws) < 0)
    {
        report(fd, errno);
        return 1;
    }
    if (attr_dirty && tcsetattr(fd, TCSADRAIN, &tio) < 0)
    {
        report(fd, errno);
        return 1;
    }
    return 0;
}
