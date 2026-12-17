// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/shell/shell.c - MUPIX interactive shell.
 *
 * The work is split into three pieces:
 *   parse.c  tokenizer (quotes, escapes, $VAR/$?, $(...))
 *   exec.c   executor (lists, && ||, pipelines, redirection, builtins,
 *            PATH lookup, environment, command substitution)
 *   line.c   line editor and TAB completion
 *
 * The prompt shows the current directory: "mupix:/disk$ ".
 */
#include <display.h>
#include <errno.h>
#include <fcntl.h>
#include <block_ipc.h>
#include <fs_ipc.h>
#include <net_ipc.h>
#include <proc_ipc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "exec.h"
#include "line.h"

/*
 * Legacy client-endpoint slots.
 *
 * The shell keeps its own copies of the client ends here so the numbers
 * stay recognizable, but each is marked FD_CLOEXEC as soon as it is
 * installed: children never inherit them.  Clients discover their server
 * through /services/<name> (service_open) instead.  These numbers are
 * shell-private now; they used to be the public *_IPC_SERVER_FD ABI.
 */
#define SHELL_BLOCK_FD 7
#define SHELL_FS_FD    8
#define SHELL_NET_FD   9
#define SHELL_PROC_FD  10

/*
 * Is a service published?  Opens it and closes the probe descriptor.  This
 * works in a nested shell, which no longer inherits any server endpoint,
 * unlike the old fcntl(fixed-fd) recursion guards.
 */
static int service_present(const char *name)
{
    int fd = service_open(name, ACCESS_READ | ACCESS_WRITE);

    if (fd < 0)
        return 0;
    close(fd);
    return 1;
}

/*
 * Direct-console spare.
 *
 * The console server is a separate process: if it cannot be started, or
 * the endpoint is destroyed under us, the shell must still be able to
 * talk to the user.  Before swapping 0/1/2 the shell dups the real
 * console to private descriptors and keeps them for its lifetime.
 * FD_CLOEXEC keeps them out of every program it runs.
 */
static int g_console_in = -1;
static int g_console_out = -1;

static void console_spare_acquire(void)
{
    g_console_in = dup(0);
    g_console_out = dup(1);
    if (g_console_in >= 0)
        fcntl(g_console_in, F_SETFD, FD_CLOEXEC);
    if (g_console_out >= 0)
        fcntl(g_console_out, F_SETFD, FD_CLOEXEC);
}

/* Put the real console back on 0/1/2 and drop the spares. */
static void console_spare_restore(void)
{
    if (g_console_in >= 0) {
        dup2(g_console_in, 0);
        close(g_console_in);
        g_console_in = -1;
    }
    if (g_console_out >= 0) {
        dup2(g_console_out, 1);
        dup2(g_console_out, 2);
        close(g_console_out);
        g_console_out = -1;
    }
}

/* Write to the real console even while 0/1/2 are endpoints. */
static void direct_write(const char *s)
{
    if (g_console_out >= 0)
        write(g_console_out, s, (int)strlen(s));
}

static void write_str(const char *s)
{
    int n = (int)strlen(s);

    while (n > 0) {
        int w = write(1, s, n);

        if (w <= 0) {
            /*
             * The endpoint was destroyed (or fd 1 is otherwise
             * unusable): finish on the direct-console spare instead of
             * dropping the output.  A server that is merely stuck is a
             * different case: a blocking send waits for it, which is the
             * documented price of synchronous IPC.
             */
            direct_write(s);
            break;
        }
        s += w;
        n -= w;
    }
}

/*
 * Server readiness handshake.
 *
 * The CLOEXEC pipes used for consrv only prove that exec succeeded, not
 * that the server can serve: fssrv used to start before blksrv had its
 * endpoint live and mounted nothing ("no block server (errno 19)").
 * Servers that need a device or a mount write one byte 'R' on a ready
 * pipe once their endpoint is served, and the shell waits for it before
 * installing the client fd or starting the next server.
 *
 * BOUNDED: the read end is non-blocking and retried once per tick, so a
 * wedged server costs a timeout instead of hanging the boot.  EOF (the
 * server exited or closed the pipe) fails immediately.  A failed
 * handshake leaves the client fd closed: the in-kernel fallback stays.
 */
#define SERVER_READY_TIMEOUT 500 /* ticks: 5 s at the 100 Hz tick */

static int wait_server_ready(int fd)
{
    char status;
    int fl;

    fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)
        return -1;

    for (int i = 0; i < SERVER_READY_TIMEOUT; i++) {
        int n = read(fd, &status, 1);

        if (n == 1)
            return status == 'R' ? 0 : -1;
        if (n == 0)
            return -1; /* server exited without serving */
        if (errno != EAGAIN)
            return -1;
        sleep(1);
    }
    return -1; /* timeout */
}

/*
 * Console-server startup.
 *
 * At boot init execs the shell with the real console on 0/1/2.  The shell
 * creates two endpoints, runs consrv (user/consrv) as a child with the
 * server ends, and dup2()s the client ends onto 0/1/2: from then on every
 * program talks to the console through IPC, and the real console belongs
 * to consrv.
 *
 * Two endpoints, one per direction (0 = input, 1/2 = output), instead of
 * one shared endpoint: with synchronous rendezvous IPC a single endpoint
 * has two receivers on the server side (the parent and the input child)
 * plus the client, so a KEY can land in the parent and forwarding it can
 * deadlock against the client's own write.  consrv.c documents this.
 *
 * RECURSION GUARD: after the dup2, fd 0 is an endpoint handle granted
 * READ|WRITE, while the direct console at fd 0 is granted READ only.
 * fcntl(F_GETFL) reports the granted access of a non-file object, so the
 * shell can tell "already served" from "still direct" without a new
 * syscall (fstat keeps rejecting non-files).  A nested `shell` therefore
 * skips the server; a shell started with stdin redirected from a regular
 * file also looks non-console and starts one, which is fine: its writes
 * still need a console somewhere.
 */
static const char *consrv_path(void)
{
    /* i386 execve matches the exact MUPIXFS basename; riscv64 resolves a
     * VFS path against the working directory. */
    return sizeof(void *) == 4 ? "consrv" : "/consrv";
}

static int console_is_served(void)
{
    int fl = fcntl(0, F_GETFL, 0);

    return fl >= 0 && (fl & O_RDWR) == O_RDWR;
}

/*
 * Start the console server and move 0/1/2 onto its endpoints.  Returns 0
 * when the shell now talks to the server, -1 to stay on the direct
 * console.
 *
 * ORDERING IS THE CONTRACT: fork/exec happens BEFORE any dup2.  consrv
 * must own the real console on its 0/1/2, and only the shell process gets
 * its own 0/1/2 replaced.  A server that inherited an endpoint as fd 1
 * would write messages to itself - and block, because it is the receiver
 * that is not receiving.  The fork copies the address space and the fd
 * table, so the parent's later dup2 cannot reach the child.
 *
 * exec failure is detected with a CLOEXEC pipe: the write end closes on a
 * successful exec (the parent reads EOF), and on failure the child writes
 * one byte first, so the shell never swaps onto an endpoint nobody serves.
 */
static int start_console_server(void)
{
    struct mupix_stat st;
    int out_ep, in_ep, srv_out, srv_in, pid;
    int fail_pipe[2] = { -1, -1 };
    char out_arg[16];
    char in_arg[16];
    char *args[4];
    int execed;

    /* Do not hand the shell to a server that is not in the image. */
    if (stat(consrv_path(), &st) < 0)
        return -1;

    /* Spare the console before anything can replace it. */
    console_spare_acquire();
    if (g_console_in < 0 || g_console_out < 0) {
        console_spare_restore();
        return -1;
    }

    out_ep = endpoint_create();
    in_ep = out_ep >= 0 ? endpoint_create() : -1;
    srv_out = in_ep >= 0 ? dup(out_ep) : -1;
    srv_in = srv_out >= 0 ? dup(in_ep) : -1;
    if (srv_in < 0 || pipe2(fail_pipe, 0) < 0) {
        if (fail_pipe[0] >= 0) {
            close(fail_pipe[0]);
            close(fail_pipe[1]);
        }
        if (srv_out >= 0)
            close(srv_out);
        if (srv_in >= 0)
            close(srv_in);
        if (out_ep >= 0)
            close(out_ep);
        if (in_ep >= 0)
            close(in_ep);
        console_spare_restore();
        return -1;
    }
    fcntl(fail_pipe[1], F_SETFD, FD_CLOEXEC);

    pid = fork();
    if (pid == 0) {
        /*
         * The server keeps the console 0/1/2 and its endpoint fds: no
         * dup2 has happened yet, here or in the parent.
         */
        close(fail_pipe[0]);
        close(out_ep);
        close(in_ep);
        itoa(srv_out, out_arg);
        itoa(srv_in, in_arg);
        args[0] = (char *)"consrv";
        args[1] = out_arg;
        args[2] = in_arg;
        args[3] = 0;
        execve(consrv_path(), args, 0);
        write(fail_pipe[1], "X", 1); /* exec failed: tell the parent */
        exit(127);
    }
    close(fail_pipe[1]);
    close(srv_out);
    close(srv_in);
    if (pid < 0) {
        close(fail_pipe[0]);
        close(out_ep);
        close(in_ep);
        console_spare_restore();
        return -1;
    }

    /* Bounded by the child's exec: EOF means it succeeded. */
    {
        char b;

        execed = read(fail_pipe[0], &b, 1) <= 0;
    }
    close(fail_pipe[0]);

    if (!execed || dup2(in_ep, 0) < 0 || dup2(out_ep, 1) < 0 ||
        dup2(out_ep, 2) < 0) {
        direct_write("shell: console server failed, direct console kept\n");
        console_spare_restore();
        close(out_ep);
        close(in_ep);
        return -1;
    }

    close(out_ep);
    close(in_ep);
    return 0;
}

/*
 * Block-server startup.
 *
 * Same shape as the console server: create an endpoint, fork, exec blksrv
 * with the server end.  The shell keeps its own copy of the client end at
 * SHELL_BLOCK_FD (7) and marks it FD_CLOEXEC: programs discover the server
 * as /services/block instead of inheriting the descriptor.
 *
 * The server owns a data disk and serves the block protocol (see
 * libc/include/block_ipc.h).  It is optional: without it blktest reports
 * the missing server, and /disk keeps being served by the in-kernel driver.
 *
 * READINESS: after opening its device (or deciding it has none) and
 * publishing /services/block, blksrv writes 'R' on the ready pipe.  Only
 * then does the shell start fssrv: the filesystem server's first request
 * (the device QUERY) needs the block service to be live, otherwise it
 * reports errno 19.
 *
 * RECURSION GUARD: a nested shell does not inherit any endpoint, so the
 * guard is a service_open probe (and a second server would only take
 * another device).
 *
 * exec failure is detected with a CLOEXEC pipe exactly like consrv: the
 * write end closes on a successful exec, so EOF means the server is up.
 */
static const char *blksrv_path(void)
{
    return sizeof(void *) == 4 ? "blksrv" : "/blksrv";
}

static int start_block_server(void)
{
    struct mupix_stat st;
    int ep, srv, pid;
    int fail_pipe[2] = { -1, -1 };
    int ready_pipe[2] = { -1, -1 };
    char arg[16];
    char ready_arg[16];
    char *args[4];
    char b;
    int execed;

    if (service_present("block"))
        return 0; /* already served */
    if (stat(blksrv_path(), &st) < 0)
        return -1;

    ep = endpoint_create();
    if (ep < 0)
        return -1;
    srv = dup(ep);
    if (srv < 0 || pipe2(fail_pipe, 0) < 0 || pipe2(ready_pipe, 0) < 0) {
        if (fail_pipe[0] >= 0) {
            close(fail_pipe[0]);
            close(fail_pipe[1]);
        }
        if (ready_pipe[0] >= 0) {
            close(ready_pipe[0]);
            close(ready_pipe[1]);
        }
        if (srv >= 0)
            close(srv);
        close(ep);
        return -1;
    }
    fcntl(fail_pipe[1], F_SETFD, FD_CLOEXEC);

    pid = fork();
    if (pid == 0) {
        close(fail_pipe[0]);
        close(ready_pipe[0]);
        close(ep); /* the client end stays with the shell */
        itoa(srv, arg);
        itoa(ready_pipe[1], ready_arg);
        args[0] = (char *)"blksrv";
        args[1] = arg;
        args[2] = ready_arg;
        args[3] = 0;
        execve(blksrv_path(), args, 0);
        write(fail_pipe[1], "X", 1); /* exec failed: tell the parent */
        exit(127);
    }
    close(fail_pipe[1]);
    close(ready_pipe[1]);
    close(srv);
    if (pid < 0) {
        close(fail_pipe[0]);
        close(ready_pipe[0]);
        close(ep);
        return -1;
    }

    { /* Bounded by the child's exec: EOF means it succeeded. */
        execed = read(fail_pipe[0], &b, 1) <= 0;
    }
    close(fail_pipe[0]);

    if (!execed) {
        close(ready_pipe[0]);
        close(ep);
        return -1;
    }

    /* The endpoint must be served before fssrv talks to it. */
    if (wait_server_ready(ready_pipe[0]) < 0) {
        close(ready_pipe[0]);
        close(ep);
        return -1;
    }
    close(ready_pipe[0]);

    if (dup2(ep, SHELL_BLOCK_FD) < 0) {
        close(ep);
        return -1;
    }
    if (ep != SHELL_BLOCK_FD)
        close(ep);
    /* The shell's copy only: never let a child inherit it. */
    fcntl(SHELL_BLOCK_FD, F_SETFD, FD_CLOEXEC);
    return 0;
}

/*
 * Filesystem-server startup.
 *
 * Same shape again: fssrv mounts the disk the block server owns and serves
 * VFS operations over one endpoint, which it publishes as /services/fs.
 * The shell keeps its own client-end copy at SHELL_FS_FD (8), marked
 * FD_CLOEXEC.  fssrv discovers the block server by name, so it runs only
 * after the block server signalled ready.
 *
 * READINESS: fssrv writes 'R' on its ready pipe once the volume is mounted
 * (or mounting failed and it serves errors) and the endpoint loop starts.
 * The shell waits for it before moving on, so fstest never races the mount.
 *
 * Optional like the block server: without it, programs that speak the fs
 * protocol report the missing server and /disk keeps working through the
 * in-kernel mount.
 */
static const char *fssrv_path(void)
{
    return sizeof(void *) == 4 ? "fssrv" : "/fssrv";
}

static int start_fs_server(void)
{
    struct mupix_stat st;
    int ep, srv, pid;
    int fail_pipe[2] = { -1, -1 };
    int ready_pipe[2] = { -1, -1 };
    char arg[16];
    char ready_arg[16];
    char *args[4];
    char b;
    int execed;

    if (service_present("fs"))
        return 0; /* already served */
    if (stat(fssrv_path(), &st) < 0)
        return -1;

    ep = endpoint_create();
    if (ep < 0)
        return -1;
    srv = dup(ep);
    if (srv < 0 || pipe2(fail_pipe, 0) < 0 || pipe2(ready_pipe, 0) < 0) {
        if (fail_pipe[0] >= 0) {
            close(fail_pipe[0]);
            close(fail_pipe[1]);
        }
        if (ready_pipe[0] >= 0) {
            close(ready_pipe[0]);
            close(ready_pipe[1]);
        }
        if (srv >= 0)
            close(srv);
        close(ep);
        return -1;
    }
    fcntl(fail_pipe[1], F_SETFD, FD_CLOEXEC);

    pid = fork();
    if (pid == 0) {
        close(fail_pipe[0]);
        close(ready_pipe[0]);
        close(ep); /* the client end stays with the shell */
        itoa(srv, arg);
        itoa(ready_pipe[1], ready_arg);
        args[0] = (char *)"fssrv";
        args[1] = arg;
        args[2] = ready_arg;
        args[3] = 0;
        execve(fssrv_path(), args, 0);
        write(fail_pipe[1], "X", 1); /* exec failed: tell the parent */
        exit(127);
    }
    close(fail_pipe[1]);
    close(ready_pipe[1]);
    close(srv);
    if (pid < 0) {
        close(fail_pipe[0]);
        close(ready_pipe[0]);
        close(ep);
        return -1;
    }

    { /* Bounded by the child's exec: EOF means it succeeded. */
        execed = read(fail_pipe[0], &b, 1) <= 0;
    }
    close(fail_pipe[0]);

    if (!execed) {
        close(ready_pipe[0]);
        close(ep);
        return -1;
    }

    /* Wait for the mount (or its clean failure) before going on. */
    if (wait_server_ready(ready_pipe[0]) < 0) {
        close(ready_pipe[0]);
        close(ep);
        return -1;
    }
    close(ready_pipe[0]);

    if (dup2(ep, SHELL_FS_FD) < 0) {
        close(ep);
        return -1;
    }
    if (ep != SHELL_FS_FD)
        close(ep);
    fcntl(SHELL_FS_FD, F_SETFD, FD_CLOEXEC);
    return 0;
}

/*
 * Network-server startup.
 *
 * Same fork/exec shape, with one difference: the server decides whether it
 * can serve at all (i386 cannot drive virtio-pci from ring 3, and a boot
 * without a NIC has nothing to serve), so the parent waits for a one-byte
 * readiness handshake on a pipe before keeping its client-end copy at
 * SHELL_NET_FD (9, FD_CLOEXEC).  The server writes 'R' when it is ready and
 * just exits otherwise: EOF tells the shell to leave the slot closed and
 * the kernel stack as the fallback.  A CLOEXEC pipe could not report this -
 * it closes on exec, before the server has decided anything.
 */
static const char *netsrv_path(void)
{
    return sizeof(void *) == 4 ? "netsrv" : "/netsrv";
}

static int start_net_server(void)
{
    struct mupix_stat st;
    int ep, srv, pid;
    int ready_pipe[2] = { -1, -1 };
    char ep_arg[16];
    char ready_arg[16];
    char *args[4];

    if (service_present("net"))
        return 0; /* already served */
    if (stat(netsrv_path(), &st) < 0)
        return -1;

    ep = endpoint_create();
    if (ep < 0)
        return -1;
    srv = dup(ep);
    if (srv < 0 || pipe2(ready_pipe, 0) < 0) {
        if (ready_pipe[0] >= 0) {
            close(ready_pipe[0]);
            close(ready_pipe[1]);
        }
        if (srv >= 0)
            close(srv);
        close(ep);
        return -1;
    }

    pid = fork();
    if (pid == 0) {
        close(ready_pipe[0]);
        close(ep); /* the client end stays with the shell */
        itoa(srv, ep_arg);
        itoa(ready_pipe[1], ready_arg);
        args[0] = (char *)"netsrv";
        args[1] = ep_arg;
        args[2] = ready_arg;
        args[3] = 0;
        execve(netsrv_path(), args, 0);
        exit(127);
    }
    close(ready_pipe[1]);
    close(srv);
    if (pid < 0) {
        close(ready_pipe[0]);
        close(ep);
        return -1;
    }

    /* Bounded by the server's decision: 'R', or EOF when it exited. */
    if (wait_server_ready(ready_pipe[0]) < 0) {
        close(ready_pipe[0]);
        close(ep);
        return -1;
    }
    close(ready_pipe[0]);
    if (dup2(ep, SHELL_NET_FD) < 0) {
        close(ep);
        return -1;
    }
    if (ep != SHELL_NET_FD)
        close(ep);
    fcntl(SHELL_NET_FD, F_SETFD, FD_CLOEXEC);
    return 0;
}

/*
 * Process-server startup.
 *
 * Same shape again: ps and kill talk to procsrv, which publishes its
 * endpoint as /services/proc.  The shell keeps its own client-end copy at
 * SHELL_PROC_FD (10, FD_CLOEXEC).  The server is policy (it calls the
 * kernel's kill/proc_list primitives for its clients); the primitives stay
 * available, so ps and kill fall back to them when the service is absent.
 *
 * READINESS: procsrv writes 'R' once its endpoint loop starts.  The shell
 * keeps the slot only after that, so no client sends into an unserved
 * endpoint.
 *
 * RECURSION GUARD: a nested shell does not inherit the endpoint, so the
 * guard is a service_open probe and a second server would only be dead
 * weight.
 */
static const char *procsrv_path(void)
{
    return sizeof(void *) == 4 ? "procsrv" : "/procsrv";
}

static int start_process_server(void)
{
    struct mupix_stat st;
    int ep, srv, pid;
    int fail_pipe[2] = { -1, -1 };
    int ready_pipe[2] = { -1, -1 };
    char arg[16];
    char ready_arg[16];
    char *args[4];
    char b;
    int execed;

    if (service_present("proc"))
        return 0; /* already served */
    if (stat(procsrv_path(), &st) < 0)
        return -1;

    ep = endpoint_create();
    if (ep < 0)
        return -1;
    srv = dup(ep);
    if (srv < 0 || pipe2(fail_pipe, 0) < 0 || pipe2(ready_pipe, 0) < 0) {
        if (fail_pipe[0] >= 0) {
            close(fail_pipe[0]);
            close(fail_pipe[1]);
        }
        if (ready_pipe[0] >= 0) {
            close(ready_pipe[0]);
            close(ready_pipe[1]);
        }
        if (srv >= 0)
            close(srv);
        close(ep);
        return -1;
    }
    fcntl(fail_pipe[1], F_SETFD, FD_CLOEXEC);

    pid = fork();
    if (pid == 0) {
        close(fail_pipe[0]);
        close(ready_pipe[0]);
        close(ep); /* the client end stays with the shell */
        itoa(srv, arg);
        itoa(ready_pipe[1], ready_arg);
        args[0] = (char *)"procsrv";
        args[1] = arg;
        args[2] = ready_arg;
        args[3] = 0;
        execve(procsrv_path(), args, 0);
        write(fail_pipe[1], "X", 1); /* exec failed: tell the parent */
        exit(127);
    }
    close(fail_pipe[1]);
    close(ready_pipe[1]);
    close(srv);
    if (pid < 0) {
        close(fail_pipe[0]);
        close(ready_pipe[0]);
        close(ep);
        return -1;
    }

    { /* Bounded by the child's exec: EOF means it succeeded. */
        execed = read(fail_pipe[0], &b, 1) <= 0;
    }
    close(fail_pipe[0]);

    if (!execed) {
        close(ready_pipe[0]);
        close(ep);
        return -1;
    }

    /* The endpoint must be served before a client can use fd 10. */
    if (wait_server_ready(ready_pipe[0]) < 0) {
        close(ready_pipe[0]);
        close(ep);
        return -1;
    }
    close(ready_pipe[0]);

    if (dup2(ep, SHELL_PROC_FD) < 0) {
        close(ep);
        return -1;
    }
    if (ep != SHELL_PROC_FD)
        close(ep);
    fcntl(SHELL_PROC_FD, F_SETFD, FD_CLOEXEC);
    return 0;
}

static const char *build_prompt(char *buf, int cap){
    char cwd[512];
    const char *prefix = "mupix:";
    const char *suffix = "$ ";
    int k = 0;

    if (!getcwd(cwd, sizeof(cwd))) {
        cwd[0] = '/';
        cwd[1] = '\0';
    }

    for (const char *p = prefix; *p && k < cap - 1; p++)
        buf[k++] = *p;
    for (const char *p = cwd; *p && k < cap - 1; p++)
        buf[k++] = *p;
    for (const char *p = suffix; *p && k < cap - 1; p++)
        buf[k++] = *p;
    buf[k] = '\0';
    return buf;
}

int main(int argc, char *argv[])
{
    static char line[1024];
    static char prompt[600];

    (void)argc;
    (void)argv;

    /*
     * Display boot: init inherited the display capability from the kernel
     * and exec'd this shell, so fd 3 is a display object.  Hand the session
     * to the display server; a normal boot has no such descriptor and stays
     * in the shell.  (user/init/init.c is deliberately unchanged: the
     * decision lives here because init always execs the shell.)
     */
#if CONFIG_DISPLAY_DEMO
    /*
     * The display session is a demo: it takes over the shell and powers
     * the machine off when its client exits.  Off by default;
     * `make ENABLE_DISPLAY_DEMO=1` enables it.
     */
    struct mupix_display_info dinfo;
    if (display_info(MUPIX_DISPLAY_FD, &dinfo) == 0) {
        char *args[] = { "dispsrv", NULL };

        execve("dispsrv", args, NULL);
        write_str("shell: cannot exec dispsrv, continuing\n");
    }
#else
    (void)0;
#endif

    /* Move the session behind the user-space console server.  On failure
     * the shell stays on the direct console it was started with. */
    if (!console_is_served())
        start_console_server();

    /* The block server runs beside it; without one blktest says so and the
     * in-kernel /disk driver keeps working.  The filesystem server needs a
     * block server to mount its volume, so it starts only after one. */
    if (start_block_server() == 0)
        start_fs_server();
    start_net_server();
    start_process_server();

    write_str("MUPIX Shell v0.2\n");
    write_str("Type 'help' for commands.\n");

    for (;;) {
        int n;

        build_prompt(prompt, sizeof(prompt));
        write_str(prompt);

        n = sh_line_read(line, sizeof(line), prompt, 0);
        if (n < 0) { /* Ctrl-D on an empty line */
            write_str("\n");
            break;
        }
        if (n == 0)
            continue;

        sh_exec_line(line);
        if (sh_should_exit())
            break;
    }

    return 0;
}
