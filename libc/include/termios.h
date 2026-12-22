// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef _TERMIOS_H
#define _TERMIOS_H

/*
 * Terminal attributes (plan 00 T1-T3).
 *
 * The layout follows Linux asm-generic: the four flag words, c_line, c_cc
 * and the two speed fields.  c_cc has 32 slots and the indexes are Linux's
 * (VINTR=0 ... VEOL2=16).  The ABI is identical on i386, amd64 and riscv64.
 *
 * Supported flags are the ones libtty implements (T3): see the "supported"
 * groups below.  Anything else is rejected by tcsetattr() with EINVAL; it is
 * never silently ignored, and tcgetattr() never returns it.
 *
 * Speed values are stored and returned but have no physical effect: the
 * terminal is virtual (T11).
 *
 * tcgetattr()/tcsetattr()/ioctl() speak to the console service that owns
 * the terminal (see <console.h>): the fd must be one of the console
 * endpoint descriptors, normally 0, 1 or 2.  libtty's tty_getattr()/
 * tty_setattr() remain the in-process API.
 */

typedef unsigned char cc_t;
typedef unsigned int speed_t;
typedef unsigned int tcflag_t;

#define NCCS 32

/* c_cc indexes (Linux asm-generic values; T2). */
#define VINTR    0
#define VQUIT    1
#define VERASE   2
#define VKILL    3
#define VEOF     4
#define VTIME    5
#define VMIN     6
#define VSWTC    7
#define VSTART   8
#define VSTOP    9
#define VSUSP    10
#define VEOL     11
#define VREPRINT 12
#define VDISCARD 13
#define VWERASE  14
#define VLNEXT   15
#define VEOL2    16

/*
 * Input flags.  Supported (T3): IGNBRK BRKINT IGNPAR PARMRK INPCK ISTRIP
 * INLCR IGNCR ICRNL IXON IXANY IXOFF IMAXBEL.  IUCLC and IUTF8 are defined
 * for ABI completeness and rejected.
 */
#define IGNBRK  0x0001
#define BRKINT  0x0002
#define IGNPAR  0x0004
#define PARMRK  0x0008
#define INPCK   0x0010
#define ISTRIP  0x0020
#define INLCR   0x0040
#define IGNCR   0x0080
#define ICRNL   0x0100
#define IUCLC   0x0200
#define IXON    0x0400
#define IXANY   0x0800
#define IXOFF   0x1000
#define IMAXBEL 0x2000
#define IUTF8   0x4000

/*
 * Output flags.  Supported (T3): OPOST ONLCR OCRNL ONOCR ONLRET.
 * OLCUC, OFILL and OFDEL are rejected.
 */
#define OPOST 0x01
#define OLCUC 0x02
#define ONLCR 0x04
#define OCRNL 0x08
#define ONOCR 0x10
#define ONLRET 0x20
#define OFILL 0x40
#define OFDEL 0x80

/*
 * Control flags.  Supported (T3): CSIZE with CS8 as the only accepted
 * character size, PARENB PARODD CSTOPB CREAD CLOCAL HUPCL.  The baud bits
 * (CBAUD and Bxxx) are rejected in c_cflag: MUPIX keeps the speed in
 * c_ispeed/c_ospeed (cfsetispeed/cfsetospeed).
 */
#define CSIZE  0x30
#define CS5    0x00
#define CS6    0x10
#define CS7    0x20
#define CS8    0x30
#define CSTOPB 0x40
#define CREAD  0x80
#define PARENB 0x100
#define PARODD 0x200
#define HUPCL  0x400
#define CLOCAL 0x800

/* Baud-rate encodings (Linux asm-generic; stored, no physical effect). */
#define CBAUD 0x100F
#define B0       0x0000
#define B50      0x0001
#define B75      0x0002
#define B110     0x0003
#define B134     0x0004
#define B150     0x0005
#define B200     0x0006
#define B300     0x0007
#define B600     0x0008
#define B1200    0x0009
#define B1800    0x000A
#define B2400    0x000B
#define B4800    0x000C
#define B9600    0x000D
#define B19200   0x000E
#define B38400   0x000F
#define EXTA     B19200
#define EXTB     B38400
#define CBAUDEX  0x1000
#define B57600   0x1001
#define B115200  0x1002
#define B230400  0x1003
#define B460800  0x1004
#define B500000  0x1005
#define B576000  0x1006
#define B921600  0x1007
#define B1000000 0x1008
#define B1152000 0x1009
#define B1500000 0x100A
#define B2000000 0x100B
#define B2500000 0x100C
#define B3000000 0x100D
#define B3500000 0x100E
#define B4000000 0x100F
#define CIBAUD   0x100F0000
#define CMSPAR   0x40000000
#define CRTSCTS  0x80000000

/*
 * Local flags.  Supported (T3): ISIG ICANON ECHO ECHOE ECHOK ECHONL
 * ECHOCTL ECHOKE IEXTEN NOFLSH TOSTOP.  XCASE, ECHOPRT, FLUSHO, PENDIN and
 * EXTPROC are rejected.
 */
#define ISIG    0x00001
#define ICANON  0x00002
#define XCASE   0x00004
#define ECHO    0x00008
#define ECHOE   0x00010
#define ECHOK   0x00020
#define ECHONL  0x00040
#define NOFLSH  0x00080
#define TOSTOP  0x00100
#define ECHOCTL 0x00200
#define ECHOPRT 0x00400
#define ECHOKE  0x00800
#define FLUSHO  0x01000
#define PENDIN  0x04000
#define IEXTEN  0x08000
#define EXTPROC 0x10000

struct termios
{
    tcflag_t c_iflag;
    tcflag_t c_oflag;
    tcflag_t c_cflag;
    tcflag_t c_lflag;
    cc_t     c_line;
    cc_t     c_cc[NCCS];
    speed_t  c_ispeed;
    speed_t  c_ospeed;
};

/* tcsetattr() actions. */
#define TCSANOW   0
#define TCSADRAIN 1
#define TCSAFLUSH 2

/*
 * Terminal ioctls (Linux values).  TCGETS/TCSETS carry struct termios;
 * TCSETSW and TCSETSF are TCSETS with TCSADRAIN/TCSAFLUSH semantics.
 * TIOCGWINSZ/TIOCSWINSZ carry struct winsize (POSIX puts it in
 * <sys/ioctl.h>; MUPIX has no such header yet, so it lives here).
 */
#define TCGETS     0x5401
#define TCSETS     0x5402
#define TCSETSW    0x5403
#define TCSETSF    0x5404
/*
 * Foreground process group (S3): the payload is an int (pid_t) naming the
 * group.  TIOCSPGRP rejects a group that does not exist (see console.h
 * for the temporary no-session rule).  TIOCGWINSZ/TIOCSWINSZ carry
 * struct winsize.
 */
#define TIOCGPGRP  0x540F
#define TIOCSPGRP  0x5410
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414

/*
 * Window size of a terminal (T8).  A terminal driver may expose more
 * instances, so the guard keeps the name shareable with libtty's
 * <tty.h>, which includes this header.
 */
#ifndef MUPIX_WINSIZE_DEFINED
#define MUPIX_WINSIZE_DEFINED
struct winsize
{
    unsigned short ws_row;
    unsigned short ws_col;
    unsigned short ws_xpixel;
    unsigned short ws_ypixel;
};
#endif

/*
 * Speed accessors.  MUPIX stores the speed only in c_ispeed/c_ospeed and
 * never mirrors it into c_cflag, so a struct termios returned by
 * tcgetattr() can be passed straight back to tcsetattr().  Every speed
 * value is accepted: there is no physical line rate to validate against.
 */
static inline speed_t cfgetispeed(const struct termios *tio)
{
    return tio ? tio->c_ispeed : B0;
}

static inline speed_t cfgetospeed(const struct termios *tio)
{
    return tio ? tio->c_ospeed : B0;
}

static inline int cfsetispeed(struct termios *tio, speed_t speed)
{
    if (!tio)
        return -1;
    tio->c_ispeed = speed;
    return 0;
}

static inline int cfsetospeed(struct termios *tio, speed_t speed)
{
    if (!tio)
        return -1;
    tio->c_ospeed = speed;
    return 0;
}

#endif /* _TERMIOS_H */
