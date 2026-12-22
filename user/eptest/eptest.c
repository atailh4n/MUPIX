// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/eptest/eptest.c - endpoint descriptor & IPC v2 (0.7-A) acceptance suite.
 *
 * Covers both the legacy endpoint read/write path and all MUPIX IPC v2
 * invariants from IPC_V2.md:
 *   1. Legacy endpoint read/write echo round-trip
 *   2. IPC v2 64-byte ABI validation and NONBLOCK semantics
 *   3. Granular rights (CALL/SEND/RECV/TRANSFER) & service_open RECV denial
 *   4. Two concurrent clients with attenuated SHM capability call/reply
 *   5. Closing & reusing a numeric FD while queued (pins original object)
 *   6. Rights escalation and non-transferable capability rejection (-EACCES)
 *   7. Full receiver descriptor table (-EMFILE) without hanging or leaking
 *   8. Bad user output buffer (-EFAULT) rejection
 *   9. Monotonic timeout (-ETIMEDOUT) and late reply (-EPIPE)
 *  10. Explicit cancellation (ipc_cancel -> -ECANCELED) and late reply (-EPIPE)
 *  11. Server death (-EPIPE) and immediate /services republish
 *
 * Prints "eptest: PASS" on success (matched by scripts/test_boot.py).
 */
#include <errno.h>
#include <ipc.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define MSG_LEN 4
#define THREAD_STACK_SIZE 16384

static int g_failures = 0;

static void report(const char *s)
{
    write(1, s, (int)strlen(s));
}

static void check(const char *name, int ok)
{
    if (!ok)
    {
        g_failures++;
        printf("eptest: FAIL [%s] (errno=%d)\n", name, errno);
    }
}

static int spawn_thread(void (*fn)(void *), void *arg, void **stack_out)
{
    void *mem = mmap(0, THREAD_STACK_SIZE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED)
        return -1;

    const uintptr_t top = (uintptr_t)mem + THREAD_STACK_SIZE;
    int tid = mupix_thread_start(fn, arg, top, 0, NULL, NULL, 0);
    if (tid < 0)
    {
        munmap(mem, THREAD_STACK_SIZE);
        return -1;
    }
    *stack_out = mem;
    return tid;
}

static void *map_shm_page(int shm_fd, unsigned int flags)
{
    void *hint = mmap(0, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, 4096) < 0)
        return 0;
    if (shm_map(shm_fd, hint, flags) < 0)
        return 0;
    return hint;
}

/* ------------------------------------------------------------------ */
/* 1. Legacy endpoint read/write echo test                             */
/* ------------------------------------------------------------------ */

static int msg_is(const uintptr_t msg[4], const char *s)
{
    return msg[0] == (uintptr_t)MSG_LEN &&
           memcmp(&msg[1], s, (size_t)MSG_LEN) == 0;
}

static void legacy_serve(int ep)
{
    uintptr_t msg[4];
    uintptr_t rep[4] = { MSG_LEN, 0, 0, 0 };
    int cap = -1;

    memcpy(&rep[1], "pong", MSG_LEN);
    for (;;)
    {
        if (recv(ep, msg, &cap) < 0)
            break;
        if (cap >= 0)
            close(cap);
        if (msg_is(msg, "quit"))
            break;
        if (send(ep, rep[0], rep[1], rep[2], rep[3], -1) < 0)
            break;
    }
    close(ep);
    exit(0);
}

static void test_legacy_echo(void)
{
    char out[MSG_LEN];
    int ep = endpoint_create();
    check("legacy endpoint_create", ep >= 0);
    if (ep < 0)
        return;

    int pid = fork();
    if (pid == 0)
        legacy_serve(ep);
    check("legacy fork", pid > 0);
    if (pid > 0)
    {
        int ok = (write(ep, "ping", MSG_LEN) == MSG_LEN &&
                  read(ep, out, MSG_LEN) == MSG_LEN &&
                  memcmp(out, "pong", MSG_LEN) == 0);
        check("legacy echo round-trip", ok);
        write(ep, "quit", MSG_LEN);
        int st = 0;
        wait(&st);
    }
    close(ep);
}

/* ------------------------------------------------------------------ */
/* 2 & 3. ABI validation, rights separation, service_open RECV denial  */
/* ------------------------------------------------------------------ */

static void test_v2_rights_and_abi(void)
{
    int ep = endpoint_create();
    check("v2 endpoint_create", ep >= 0);
    if (ep < 0)
        return;

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, 1);
    m.size = 32;
    errno = 0;
    check("v2 bad size -> EINVAL", ipc_send_v2(ep, &m) < 0 && errno == EINVAL);

    ipc_msg_init(&m, 1);
    m.version = 99;
    errno = 0;
    check("v2 bad version -> EINVAL", ipc_send_v2(ep, &m) < 0 && errno == EINVAL);

    ipc_msg_init(&m, 1);
    m.flags = IPC_FLAG_NONBLOCK;
    errno = 0;
    check("v2 call NONBLOCK -> EINVAL", ipc_call_v2(ep, &m) < 0 && errno == EINVAL);
    errno = 0;
    check("v2 send NONBLOCK empty -> EAGAIN",
          ipc_send_v2(ep, &m) < 0 && errno == EAGAIN);
    errno = 0;
    check("v2 recv NONBLOCK empty -> EAGAIN",
          ipc_recv_v2(ep, &m) < 0 && errno == EAGAIN);

    /* Bad output pointers -> EFAULT */
    errno = 0;
    check("v2 recv bad ptr -> EFAULT",
          ipc_recv_v2(ep, (mupix_ipc_msg_t *)(uintptr_t)0x1000) < 0 &&
          errno == EFAULT);
    errno = 0;
    check("v2 call bad ptr -> EFAULT",
          ipc_call_v2(ep, (mupix_ipc_msg_t *)(uintptr_t)0x1000) < 0 &&
          errno == EFAULT);

    /* Publish & verify service_open refuses RECV and client cannot recv_v2 */
    uint32_t registration = 0;
    check("v2 service_publish", service_publish(ep, "eptest_v2", 1, &registration) == 0);
    errno = 0;
    check("v2 service_open RECV denied",
          service_open("eptest_v2", ACCESS_IPC_RECV) < 0 && errno == EACCES);
    errno = 0;
    check("v2 service_open ALL denied",
          service_open("eptest_v2", ACCESS_ALL) < 0 && errno == EACCES);

    int cli = service_open("eptest_v2", ACCESS_IPC_CALL);
    check("v2 service_open CALL succeeds", cli >= 0);
    if (cli >= 0)
    {
        ipc_msg_init(&m, 1);
        m.flags = IPC_FLAG_NONBLOCK;
        errno = 0;
        check("v2 client recv_v2 -> EACCES",
              ipc_recv_v2(cli, &m) < 0 && errno == EACCES);
        errno = 0;
        check("v2 CALL-only client send_v2 -> EACCES",
              ipc_send_v2(cli, &m) < 0 && errno == EACCES);
        close(cli);
    }

    /* Capability rights escalation & non-transferable rejection */
    int shm = shm_create(4096);
    if (shm >= 0)
    {
        int no_xfer = cap_restrict(shm, ACCESS_READ | ACCESS_WRITE);
        int ro_xfer = cap_restrict(shm, ACCESS_READ | ACCESS_TRANSFER);

        ipc_msg_init(&m, 1);
        m.flags = IPC_FLAG_NONBLOCK;
        m.cap_fd = no_xfer;
        errno = 0;
        check("v2 non-transferable cap -> EACCES",
              ipc_send_v2(ep, &m) < 0 && errno == EACCES);

        ipc_msg_init(&m, 1);
        m.flags = IPC_FLAG_NONBLOCK;
        m.cap_fd = ro_xfer;
        m.cap_rights = ACCESS_READ | ACCESS_WRITE;
        errno = 0;
        check("v2 cap rights escalation -> EACCES",
              ipc_send_v2(ep, &m) < 0 && errno == EACCES);

        if (no_xfer >= 0)
            close(no_xfer);
        if (ro_xfer >= 0)
            close(ro_xfer);
        close(shm);
    }

    service_unpublish("eptest_v2", registration);
    close(ep);
}

/* ------------------------------------------------------------------ */
/* 4. Two concurrent clients with SHM capability transfer              */
/* ------------------------------------------------------------------ */

static void run_shm_client(uint32_t cid)
{
    int cli = service_open("eptest_two", ACCESS_IPC_CALL);
    if (cli < 0)
        exit(1);

    int shm = shm_create(4096);
    if (shm < 0)
        exit(2);

    uint32_t *pg = (uint32_t *)map_shm_page(shm, SHM_WRITABLE);
    if (!pg)
        exit(3);
    pg[0] = 0xCAFE0000u | cid;
    shm_unmap(pg);

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, 0x10u);
    m.words[0] = (uint64_t)cid;
    m.words[1] = 0x1122334455667700ULL | cid;
    m.cap_fd = shm;
    m.cap_rights = ACCESS_READ; /* attenuate: server gets RO, non-transferable */

    if (ipc_call_v2(cli, &m) < 0)
        exit(4);
    if (m.words[0] != (0xBEEF0000ULL | cid) || m.cap_fd < 0)
        exit(5);

    /* Reply cap was attenuated to ACCESS_READ: writable map must fail! */
    void *rw = map_shm_page(m.cap_fd, SHM_WRITABLE);
    if (rw != 0)
        exit(6);
    uint32_t *ro = (uint32_t *)map_shm_page(m.cap_fd, 0);
    if (!ro || ro[0] != (0x55550000u | cid))
        exit(7);
    shm_unmap(ro);
    close(m.cap_fd);
    close(shm);
    close(cli);
    exit(0);
}

static void test_two_clients_with_caps(void)
{
    int ep = endpoint_create();
    uint32_t registration = 0;
    if (ep < 0 || service_publish(ep, "eptest_two", 1, &registration) < 0)
    {
        check("v2 two-client setup", 0);
        if (ep >= 0)
            close(ep);
        return;
    }

    int p1 = fork();
    if (p1 == 0)
        run_shm_client(1);
    int p2 = fork();
    if (p2 == 0)
        run_shm_client(2);

    int served = 0;
    for (int i = 0; i < 2; i++)
    {
        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0);
        if (ipc_recv_v2(ep, &req) < 0)
            break;

        uint32_t cid = (uint32_t)req.words[0];
        if (req.cap_fd < 0)
            break;
        /* Server must not be able to map client's RO-attenuated cap writable! */
        if (map_shm_page(req.cap_fd, SHM_WRITABLE) != 0)
            break;
        uint32_t *ro = (uint32_t *)map_shm_page(req.cap_fd, 0);
        if (!ro || ro[0] != (0xCAFE0000u | cid))
            break;
        shm_unmap(ro);
        close(req.cap_fd);

        int rshm = shm_create(4096);
        uint32_t *rpg = (uint32_t *)map_shm_page(rshm, SHM_WRITABLE);
        if (!rpg)
            break;
        rpg[0] = 0x55550000u | cid;
        shm_unmap(rpg);

        mupix_ipc_msg_t rep;
        ipc_msg_init(&rep, 0x20u);
        rep.words[0] = 0xBEEF0000ULL | cid;
        rep.cap_fd = rshm;
        rep.cap_rights = ACCESS_READ;
        if (ipc_reply_v2(&rep) == 0)
            served++;
        close(rshm);
    }

    int st1 = -1, st2 = -1;
    if (p1 > 0)
        wait(&st1);
    if (p2 > 0)
        wait(&st2);

    check("v2 two concurrent clients cap transfer",
          served == 2 && st1 == 0 && st2 == 0);
    service_unpublish("eptest_two", registration);
    close(ep);
}

/* ------------------------------------------------------------------ */
/* 5. Close & reuse numeric FD while queued (shared FD table thread)   */
/* ------------------------------------------------------------------ */

struct reuse_arg
{
    int ep;
    int cap_fd;
    volatile int started;
    volatile int done;
    int rc;
};

static void reuse_thread_fn(void *arg)
{
    struct reuse_arg *a = (struct reuse_arg *)arg;
    mupix_ipc_msg_t m;
    ipc_msg_init(&m, 0x30u);
    m.cap_fd = a->cap_fd;
    m.cap_rights = ACCESS_READ;
    __atomic_store_n(&a->started, 1, __ATOMIC_RELEASE);
    a->rc = ipc_call_v2(a->ep, &m);
    __atomic_store_n(&a->done, 1, __ATOMIC_RELEASE);
    exit(0);
}

static void test_close_and_reuse_fd_while_queued(void)
{
    int ep = endpoint_create();
    int shm1 = shm_create(4096);
    if (ep < 0 || shm1 < 0)
    {
        check("v2 fd-reuse setup", 0);
        return;
    }

    uint32_t *p1 = (uint32_t *)map_shm_page(shm1, SHM_WRITABLE);
    p1[0] = 0x11111111u;
    shm_unmap(p1);

    struct reuse_arg a = { ep, shm1, 0, 0, -1 };
    void *stk = 0;
    int tid = spawn_thread(reuse_thread_fn, &a, &stk);
    check("v2 fd-reuse thread spawn", tid > 0);
    if (tid > 0)
    {
        while (!__atomic_load_n(&a.started, __ATOMIC_ACQUIRE))
            sleep(1);
        sleep(3); /* allow worker to pin shm1 and block on v2_senders */

        /* Close shm1 and reuse the EXACT same numeric fd with shm2! */
        close(shm1);
        int shm2 = shm_create(4096);
        check("v2 numeric fd reused", shm2 == shm1);
        uint32_t *p2 = (uint32_t *)map_shm_page(shm2, SHM_WRITABLE);
        if (p2)
        {
            p2[0] = 0x22222222u;
            shm_unmap(p2);
        }

        /* Now receive: MUST observe original shm1 (0x11111111)! */
        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0);
        int rrc = ipc_recv_v2(ep, &req);
        uint32_t seen = 0;
        if (rrc == 0 && req.cap_fd >= 0)
        {
            uint32_t *ro = (uint32_t *)map_shm_page(req.cap_fd, 0);
            if (ro)
            {
                seen = ro[0];
                shm_unmap(ro);
            }
            close(req.cap_fd);
        }
        mupix_ipc_msg_t rep;
        ipc_msg_init(&rep, 0);
        ipc_reply_v2(&rep);

        while (!__atomic_load_n(&a.done, __ATOMIC_ACQUIRE))
            sleep(1);

        check("v2 close+reuse fd preserved original pinned object",
              rrc == 0 && seen == 0x11111111u && a.rc == 0);
        if (shm2 >= 0)
            close(shm2);
        munmap(stk, THREAD_STACK_SIZE);
    }
    close(ep);
}

/* ------------------------------------------------------------------ */
/* 7. Full receiver table (-EMFILE)                                    */
/* ------------------------------------------------------------------ */

static void test_emfile(void)
{
    int ep = endpoint_create();
    int shm = shm_create(4096);
    if (ep < 0 || shm < 0)
    {
        check("v2 emfile setup", 0);
        return;
    }

    int pid = fork();
    if (pid == 0)
    {
        close(shm);
        /* Fill every remaining descriptor/handle slot. */
        while (dup(ep) >= 0)
            ;
        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0);
        errno = 0;
        int rc = ipc_recv_v2(ep, &req);
        exit((rc < 0 && errno == EMFILE) ? 0 : 1);
    }

    sleep(3);
    mupix_ipc_msg_t m;
    ipc_msg_init(&m, 1);
    m.cap_fd = shm;
    m.cap_rights = ACCESS_READ;
    errno = 0;
    int crc = ipc_call_v2(ep, &m);
    int c_err = errno;
    int st = -1;
    if (pid > 0)
        wait(&st);

    check("v2 full receiver table -> EMFILE",
          crc < 0 && c_err == EMFILE && st == 0);
    close(shm);
    close(ep);
}

/* ------------------------------------------------------------------ */
/* 9 & 10. Timeout (-ETIMEDOUT), ipc_cancel (-ECANCELED) & late reply  */
/* ------------------------------------------------------------------ */

struct cancel_arg
{
    int ep;
    volatile int tid;
    volatile int done;
    int rc;
    int err;
};

static void cancel_worker_fn(void *arg)
{
    struct cancel_arg *a = (struct cancel_arg *)arg;
    __atomic_store_n(&a->tid, gettid(), __ATOMIC_RELEASE);
    mupix_ipc_msg_t m;
    ipc_msg_init(&m, 0x44u);
    errno = 0;
    a->rc = ipc_call_v2(a->ep, &m);
    a->err = errno;
    __atomic_store_n(&a->done, 1, __ATOMIC_RELEASE);
    exit(0);
}

static void test_timeout_and_cancel(void)
{
    int ep = endpoint_create();
    if (ep < 0)
    {
        check("v2 timeout/cancel setup", 0);
        return;
    }

    /* Pre-delivery timeout (30 ms) -> ETIMEDOUT, never delivered */
    mupix_ipc_msg_t m;
    ipc_msg_init(&m, 1);
    m.deadline_ns = 30ULL * 1000000ULL;
    errno = 0;
    check("v2 pre-delivery timeout -> ETIMEDOUT",
          ipc_call_v2(ep, &m) < 0 && errno == ETIMEDOUT);

    ipc_msg_init(&m, 0);
    m.flags = IPC_FLAG_NONBLOCK;
    errno = 0;
    check("v2 timed-out request did not reach server",
          ipc_recv_v2(ep, &m) < 0 && errno == EAGAIN);

    /* Post-delivery cancel -> ECANCELED, late reply -> EPIPE */
    struct cancel_arg a = { ep, 0, 0, 0, 0 };
    void *stk = 0;
    int tid = spawn_thread(cancel_worker_fn, &a, &stk);
    check("v2 cancel worker spawn", tid > 0);
    if (tid > 0)
    {
        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0);
        int rrc = ipc_recv_v2(ep, &req);
        while (__atomic_load_n(&a.tid, __ATOMIC_ACQUIRE) == 0)
            sleep(1);

        int can_rc = ipc_cancel(a.tid);
        while (!__atomic_load_n(&a.done, __ATOMIC_ACQUIRE))
            sleep(1);

        mupix_ipc_msg_t rep;
        ipc_msg_init(&rep, 0);
        errno = 0;
        int rep_rc = ipc_reply_v2(&rep);
        int rep_err = errno;

        check("v2 ipc_cancel -> ECANCELED and late reply -> EPIPE",
              rrc == 0 && can_rc == 0 && a.rc < 0 && a.err == ECANCELED &&
              rep_rc < 0 && rep_err == EPIPE);
        munmap(stk, THREAD_STACK_SIZE);
    }

    close(ep);
}

/* ------------------------------------------------------------------ */
/* 11. Server death (-EPIPE) & immediate /services republish           */
/* ------------------------------------------------------------------ */

static void test_server_death_and_republish(void)
{
    int ready_pipe[2];
    if (pipe2(ready_pipe, 0) < 0)
    {
        check("v2 death pipe", 0);
        return;
    }

    int srv1 = fork();
    if (srv1 == 0)
    {
        close(ready_pipe[0]);
        int ep = endpoint_create();
        uint32_t registration = 0;
        if (ep < 0 || service_publish(ep, "eptest_srv", 1, &registration) < 0)
            exit(1);
        write(ready_pipe[1], "R", 1);
        close(ready_pipe[1]);

        mupix_ipc_msg_t req;
        ipc_msg_init(&req, 0);
        /* Take one call, then die WITHOUT replying (closes RECV handle!). */
        if (ipc_recv_v2(ep, &req) == 0)
        {
            close(ep);
            exit(0);
        }
        exit(2);
    }

    close(ready_pipe[1]);
    char ch = 0;
    read(ready_pipe[0], &ch, 1);
    close(ready_pipe[0]);

    int cli1 = service_open("eptest_srv", ACCESS_IPC_CALL);
    check("v2 death client opened gen1 service", cli1 >= 0);

    mupix_ipc_msg_t m;
    ipc_msg_init(&m, 1);
    errno = 0;
    int rc1 = (cli1 >= 0) ? ipc_call_v2(cli1, &m) : -1;
    int err1 = errno;

    int st = -1;
    if (srv1 > 0)
        wait(&st);

    check("v2 server death woke caller with EPIPE",
          rc1 < 0 && err1 == EPIPE && st == 0);

    /* Stale handle keeps returning EPIPE while a new server republishes! */
    int ep2 = endpoint_create();
    uint32_t registration = 0;
    int pub2 = (ep2 >= 0) ? service_publish(ep2, "eptest_srv", 1, &registration) : -1;
    check("v2 immediate republish while stale client fd stays open", pub2 == 0);

    ipc_msg_init(&m, 1);
    errno = 0;
    check("v2 stale gen1 handle still returns EPIPE",
          cli1 >= 0 && ipc_call_v2(cli1, &m) < 0 && errno == EPIPE);

    int cli2 = service_open("eptest_srv", ACCESS_IPC_CALL);
    check("v2 fresh client opens gen2 service", cli2 >= 0);

    if (cli2 >= 0)
        close(cli2);
    if (cli1 >= 0)
        close(cli1);
    if (ep2 >= 0)
    {
        service_unpublish("eptest_srv", registration);
        close(ep2);
    }
}

int main(void)
{
    test_legacy_echo();
    test_v2_rights_and_abi();
    test_two_clients_with_caps();
    test_close_and_reuse_fd_while_queued();
    test_emfile();
    test_timeout_and_cancel();
    test_server_death_and_republish();

    report(g_failures == 0 ? "eptest: PASS\n" : "eptest: FAIL\n");
    return g_failures == 0 ? 0 : 1;
}
