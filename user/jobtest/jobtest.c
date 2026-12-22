// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/jobtest/jobtest.c - guest job-control test (plan 00 S3).
 *
 * Standalone on purpose: no shell job table is involved (that is H3).
 * It builds process groups itself with fork/setpgid, hands the console
 * terminal to them with tcsetpgrp, and observes them with waitpid:
 *
 *   - Ctrl-C (VINTR) terminates the foreground child while the parent
 *     survives,
 *   - Ctrl-Z (VSUSP) stops it and SIGCONT (the "fg" equivalent) resumes
 *     it, reported through WUNTRACED/WCONTINUED,
 *   - SIGWINCH arrives only when TIOCSWINSZ really changes the size,
 *   - every member of a foreground group stops together.
 *
 * The terminal characters are typed by the boot test harness through the
 * real console, exactly like a user: the test prints a marker and waits.
 * Between markers the console tty is in raw mode with ISIG enabled, so
 * VINTR/VSUSP are consumed by consrv's line discipline and delivered to
 * the foreground group instead of the byte stream.
 *
 * Every check prints PASS or FAIL; the final line is
 * "JOBTEST RESULT: PASS" or "JOBTEST RESULT: FAIL (n)".
 */
#include <console.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

/* The console tty is reached through fd 0 only: termios, winsize and
 * foreground group all travel over its control protocol. */

static int g_failed;

static void check(const char *name, int ok)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok)
        g_failed++;
}

/* ------------------------------------------------------------------ */
/* --hold: a plain job for the shell job-control test (H3)            */

static volatile int g_hold_cont;

static void hold_on_cont(int sig)
{
    (void)sig;
    g_hold_cont++;
}

/*
 * A foreground job for the boot harness: the first SIGCONT (bg) keeps it
 * running, the second (fg) lets it exit, so ^Z, jobs, bg and fg each have
 * a deterministic effect.  Unlike the S3 half below it never touches the
 * terminal - the shell under test owns that.
 */
static int hold_mode(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = hold_on_cont;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGCONT, &sa, 0) < 0)
        return 1;
    printf("jobtest: hold ready\n");
    while (g_hold_cont < 2)
        sleep(10);
    printf("jobtest: hold done\n");
    return 0;
}

/* A child that never exits on its own: it only reacts to signals. */
static void child_loop(void)
{
    for (;;)
        sleep(100);
}

/*
 * Fork one member of group @pgid (0: a new group led by the child).  Both
 * sides call setpgid so the group exists before either returns; the child
 * keeps looping in the child, the parent gets its pid.
 */
static int spawn_child(int pgid)
{
    const int pid = fork();

    if (pid == 0)
    {
        (void)setpgid(0, pgid == 0 ? 0 : pgid);
        child_loop();
        exit(0); /* not reached */
    }
    if (pid > 0)
        (void)setpgid(pid, pgid == 0 ? pid : pgid);
    return pid;
}

/* Kill and reap a child, ignoring whether it was running or stopped. */
static void reap_child(int pid)
{
    int st = 0;

    if (pid <= 0)
        return;
    (void)kill(pid, SIGKILL);
    (void)waitpid(pid, &st, 0);
}

/* ------------------------------------------------------------------ */
/* Process-group API                                                  */

static void test_pgrp_api(void)
{
    const int me = getpid();

    check("getpgrp() equals getpgid(0)", getpgrp() == getpgid(0));
    check("getpgid(pid) equals getpgrp()", getpgid(me) == getpgrp());

    errno = 0;
    check("getpgid of an unknown pid is ESRCH",
          getpgid(0x3fffffff) < 0 && errno == ESRCH);

    errno = 0;
    check("setpgid rejects a negative group",
          setpgid(0, -1) < 0 && errno == EINVAL);

    errno = 0;
    check("setpgid into an unknown group is refused",
          setpgid(0, 0x3fffffff) < 0 && errno == EPERM);
    check("a refused setpgid did not move us", getpgrp() == getpgid(0));
}

/* ------------------------------------------------------------------ */
/* SIGWINCH                                                           */

static volatile int g_winch;

static void on_winch(int sig)
{
    (void)sig;
    g_winch++;
}

/*
 * The foreground group is the test process itself here: signal delivery
 * happens on the way back from the ioctl syscall, so the handler has run
 * by the time the call returns.  No ISIG character is typed in this
 * window.
 */
static void test_sigwinch(void)
{
    struct winsize ws, changed;
    struct sigaction sa;
    const int saved_fg = tcgetpgrp(0);

    if (ioctl(0, TIOCGWINSZ, &ws) < 0)
    {
        check("TIOCGWINSZ for the SIGWINCH test", 0);
        return;
    }
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_winch;
    sigemptyset(&sa.sa_mask);
    check("install a SIGWINCH handler", sigaction(SIGWINCH, &sa, 0) == 0);

    check("hand the terminal to our own group",
          tcsetpgrp(0, getpgrp()) == 0);

    changed = ws;
    changed.ws_row = (unsigned short)(ws.ws_row + 1);
    g_winch = 0;

    check("TIOCSWINSZ changes the size", ioctl(0, TIOCSWINSZ, &changed) == 0);
    check("SIGWINCH on a real size change", g_winch == 1);

    check("TIOCSWINSZ with the same size succeeds",
          ioctl(0, TIOCSWINSZ, &changed) == 0);
    check("no SIGWINCH without a size change", g_winch == 1);

    check("restore the window size", ioctl(0, TIOCSWINSZ, &ws) == 0);
    check("SIGWINCH on the restore", g_winch == 2);

    if (saved_fg > 0)
        (void)tcsetpgrp(0, saved_fg);
}

/* ------------------------------------------------------------------ */
/* Ctrl-C                                                             */

static void test_intr(void)
{
    const int parent = getpid();
    const int child = spawn_child(0);
    int st = -1;

    if (child <= 0)
    {
        check("fork a foreground child", 0);
        return;
    }
    check("hand the terminal to the child group",
          tcsetpgrp(0, child) == 0);
    check("tcgetpgrp reports the child group", tcgetpgrp(0) == child);

    printf("jobtest: send ^C\n");
    check("waitpid observes the child",
          waitpid(child, &st, WUNTRACED) == child);
    check("^C terminates the child with SIGINT",
          WIFSIGNALED(st) && WTERMSIG(st) == SIGINT);
    check("the parent survived ^C", getpid() == parent);
}

/* ------------------------------------------------------------------ */
/* Ctrl-Z and SIGCONT                                                 */

static void test_suspend(void)
{
    const int child = spawn_child(0);
    int st = -1;

    if (child <= 0)
    {
        check("fork a foreground child for ^Z", 0);
        return;
    }
    check("hand the terminal to the ^Z child group",
          tcsetpgrp(0, child) == 0);

    printf("jobtest: send ^Z (one child)\n");
    check("waitpid observes the stop",
          waitpid(child, &st, WUNTRACED) == child && WIFSTOPPED(st) &&
              WSTOPSIG(st) == SIGTSTP);

    check("fg equivalent: SIGCONT to the group", kill(-child, SIGCONT) == 0);
    st = -1;
    check("WCONTINUED reports the resume",
          waitpid(child, &st, WCONTINUED) == child && WIFCONTINUED(st));

    reap_child(child);
}

/* ------------------------------------------------------------------ */
/* Whole group stops together                                         */

static void test_group_stop(void)
{
    const int leader = spawn_child(0);
    const int member = spawn_child(leader);
    int st = 0;
    int stopped = 0;
    int continued = 0;

    if (leader <= 0 || member <= 0)
    {
        check("fork the two group members", 0);
        reap_child(leader);
        reap_child(member);
        return;
    }
    check("hand the terminal to the shared group",
          tcsetpgrp(0, leader) == 0);

    printf("jobtest: send ^Z (group)\n");
    for (int i = 0; i < 2; i++)
    {
        const int pid = waitpid(-1, &st, WUNTRACED);

        stopped += pid == leader || pid == member ? 1 : 0;
        if (pid > 0 && (!WIFSTOPPED(st) || WSTOPSIG(st) != SIGTSTP))
            stopped = -100;
    }
    check("both group members stopped on one ^Z", stopped == 2);

    check("SIGCONT to the whole group", kill(-leader, SIGCONT) == 0);
    for (int i = 0; i < 2; i++)
    {
        const int pid = waitpid(-1, &st, WCONTINUED);

        continued += pid == leader || pid == member ? 1 : 0;
        if (pid > 0 && !WIFCONTINUED(st))
            continued = -100;
    }
    check("both group members continued", continued == 2);

    reap_child(leader);
    reap_child(member);
}

/* ------------------------------------------------------------------ */
/* Main                                                               */

int main(int argc, char **argv)
{
    struct termios saved, raw;
    const int saved_fg = tcgetpgrp(0);

    if (argc > 1 && strcmp(argv[1], "--hold") == 0)
        return hold_mode();

    printf("jobtest: terminal signals and process groups\n");

    if (tcgetattr(0, &saved) < 0)
    {
        printf("FAIL: no console terminal on fd 0\n");
        printf("JOBTEST RESULT: FAIL (1)\n");
        return 1;
    }

    raw = saved;
    raw.c_lflag &= ~(ICANON | ECHO | ECHOE | ECHOK | ECHONL | ECHOCTL |
                    ECHOKE | IEXTEN);
    raw.c_lflag |= ISIG; /* VINTR/VQUIT/VSUSP go to the foreground group */
    raw.c_iflag &= ~(IXON | IXOFF);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;

    test_pgrp_api();
    test_sigwinch();

    /*
     * From here on ISIG is on: the foreground group is always a live group
     * before a marker is printed, so a typed ^C/^Z can never reach the
     * shell or the test process itself.
     */
    if (tcsetattr(0, TCSADRAIN, &raw) == 0)
        check("enable ISIG on the console tty", 1);
    else
        check("enable ISIG on the console tty", 0);

    test_intr();
    test_suspend();
    test_group_stop();

    /* ISIG off first, then give the terminal back. */
    (void)tcsetattr(0, TCSANOW, &saved);
    if (saved_fg > 0)
        (void)tcsetpgrp(0, saved_fg);

    if (g_failed == 0)
    {
        printf("JOBTEST RESULT: PASS\n");
        return 0;
    }
    printf("JOBTEST RESULT: FAIL (%d)\n", g_failed);
    return 1;
}
