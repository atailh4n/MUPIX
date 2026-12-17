// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/kill/kill.c - send a signal to a process.
 *
 *   kill [-0|-9|-15] pid
 *
 * Goes through the process server when it is reachable by name
 * (/services/proc), otherwise straight to the kernel's kill syscall (the
 * server is policy, the primitive is always there).  The default signal is
 * 15 (TERM).  Exit status: 0 when the request succeeded, 1 when the kernel
 * or server refused it, 2 on a usage error.
 */
#include <errno.h>
#include <proc_ipc.h>
#include <stdio.h>
#include <unistd.h>

static int parse_int(const char *s)
{
    int v = 0;
    int neg = 0;

    if (!s || !*s)
        return 0;
    if (*s == '-') {
        neg = 1;
        s++;
    }
    while (*s >= '0' && *s <= '9')
        v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

static const char *error_text(int err)
{
    switch (err) {
    case ESRCH:  return "no such process";
    case EPERM:  return "operation not permitted";
    case EINVAL: return "invalid signal";
    case ENODEV: return "no process server";
    default:     return "request failed";
    }
}

int main(int argc, char **argv)
{
    int sig = 15;
    int argi = 1;
    int pid;
    int rc;

    if (argi < argc && argv[argi][0] == '-') {
        sig = parse_int(argv[argi] + 1);
        argi++;
    }
    if (argi >= argc) {
        printf("usage: kill [-0|-9|-15] pid\n");
        return 2;
    }
    pid = parse_int(argv[argi]);

    if (proc_ipc_available())
        rc = proc_kill_client(pid, sig);
    else
        rc = kill(pid, sig);

    if (rc < 0) {
        printf("kill: %d: %s\n", pid, error_text(errno));
        return 1;
    }

    if (sig == 0)
        printf("kill: %d: exists\n", pid);
    else
        printf("kill: sent %d to %d\n", sig, pid);
    return 0;
}
