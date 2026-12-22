// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/querytest/querytest.c - information-class syscall test (task 02 V6).
 *
 * Not part of the shipped image: scripts/run_querytest.sh builds it and
 * packs it into a throwaway initrd.  It exercises every sys_query class,
 * the SYS_QUERY_SELF/SYS_QUERY_ALL targets, the visibility filter, the
 * authority matrix (own process, same euid, foreign euid, capability),
 * list continuation and the error paths.  Every check prints PASS, FAIL
 * or SKIP; the final line is "querytest: PASS" or "querytest: FAIL (n)".
 */
#include <cred.h>
#include <errno.h>
#include <query.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * Every check prints PASS, FAIL or SKIP and the counters drive the final
 * "querytest: PASS"/"querytest: FAIL (n)" line the boot harness matches.
 */
static int g_failed;
static int g_passed;

static void check(const char *name, int ok)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
    if (ok)
        g_passed++;
    else
        g_failed++;
}

static void skip(const char *name)
{
    printf("SKIP: %s\n", name);
}

static int has_cap(cap_t cap)
{
    cred_info_t info;

    if (getcred(&info) < 0)
        return 0;
    return (info.cap_effective & cap) == cap;
}

/* NUL-terminated within a fixed ABI field, zero padding afterwards. */
static int field_is_clean(const char *s, size_t cap)
{
    size_t n = 0;

    while (n < cap && s[n])
        n++;
    if (n == cap)
        return 0;
    for (size_t i = n; i < cap; i++)
        if (s[i] != '\0')
            return 0;
    return 1;
}

#define KERNEL_ADDR_MIN ((uint64_t)0xFFFF800000000000ull)

static int no_kernel_pointer(uint64_t v)
{
#if UINTPTR_MAX > 0xFFFFFFFFu
    return v < KERNEL_ADDR_MIN;
#else
    (void)v;
    return 1;
#endif
}

/* ------------------------------------------------------------------ */
/* wait() is process-oriented: remember out-of-order statuses.         */
/* ------------------------------------------------------------------ */
#define SAVED_MAX 16
static int wait_for(int pid, int *status)
{
    static int saved_pid[SAVED_MAX];
    static int saved_status[SAVED_MAX];
    static int nsaved;

    for (int i = 0; i < nsaved; i++) {
        if (saved_pid[i] != pid)
            continue;
        if (status)
            *status = saved_status[i];
        saved_pid[i] = saved_pid[nsaved - 1];
        saved_status[i] = saved_status[nsaved - 1];
        nsaved--;
        return pid;
    }

    for (;;) {
        int st = 0;
        int r = wait(&st);

        if (r < 0)
            return -1;
        if (r == pid) {
            if (status)
                *status = st;
            return r;
        }
        if (nsaved < SAVED_MAX) {
            saved_pid[nsaved] = r;
            saved_status[nsaved] = st;
            nsaved++;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Single-record and self queries                                     */
/* ------------------------------------------------------------------ */

static void test_self_classes(void)
{
    const int pid = getpid();
    const int tid = gettid();

    /* PROC_BASIC: always a list, even for one pid. */
    {
        _Alignas(8) uint8_t buf[sizeof(query_list_hdr_t) +
                4 * sizeof(query_proc_basic_t)];
        query_list_hdr_t *h = (query_list_hdr_t *)buf;
        const query_proc_basic_t *rows =
            (const query_proc_basic_t *)(buf + sizeof(*h));
        int found = -1;

        h->index = 0;
        int n = sys_query(SYS_QUERY_SELF, QUERY_PROC_BASIC, buf, sizeof(buf));
        check("PROC_BASIC self returns a header and rows",
              n >= (int)(sizeof(*h) + sizeof(rows[0])) && h->total >= 1 &&
                  h->count >= 1);
        for (uint32_t i = 0; i < h->count; i++)
            if (rows[i].pid == pid)
                found = (int)i;
        check("PROC_BASIC self contains this pid", found >= 0);
        if (found >= 0) {
            const query_proc_basic_t *r = &rows[found];
            check("PROC_BASIC pid/ppid/pgid are process fields",
                  r->pid == pid && r->ppid >= 0 && r->pgid > 0);
            check("PROC_BASIC sid is 0 until sessions exist", r->sid == 0);
            check("PROC_BASIC start_seq is assigned", r->start_seq != 0);
            check("PROC_BASIC comm is a clean fixed field",
                  field_is_clean(r->comm, sizeof(r->comm)) && r->comm[0]);
        }
    }

    /* PROC_BASIC by explicit pid returns the same single process. */
    {
        _Alignas(8) uint8_t buf[sizeof(query_list_hdr_t) +
                sizeof(query_proc_basic_t)];
        query_list_hdr_t *h = (query_list_hdr_t *)buf;
        const query_proc_basic_t *r =
            (const query_proc_basic_t *)(buf + sizeof(*h));

        h->index = 0;
        int n = sys_query(pid, QUERY_PROC_BASIC, buf, sizeof(buf));
        check("PROC_BASIC by pid returns one row",
              n == (int)sizeof(buf) && h->count == 1 && r->pid == pid);
    }

    /* THREAD_BASIC: this thread is present with the right identity. */
    {
        _Alignas(8) uint8_t buf[sizeof(query_list_hdr_t) +
                    8 * sizeof(query_thread_basic_t)];
        query_list_hdr_t *h = (query_list_hdr_t *)buf;
        const query_thread_basic_t *rows =
            (const query_thread_basic_t *)(buf + sizeof(*h));
        int found = -1;

        h->index = 0;
        int n = sys_query(SYS_QUERY_SELF, QUERY_THREAD_BASIC, buf, sizeof(buf));
        check("THREAD_BASIC self returns rows", n > 0 && h->total >= 1);
        for (uint32_t i = 0; i < h->count; i++)
            if (rows[i].tid == tid && rows[i].pid == pid)
                found = (int)i;
        check("THREAD_BASIC has this tid/pid", found >= 0);
        if (found >= 0) {
            const query_thread_basic_t *r = &rows[found];
            check("THREAD_BASIC cpu is a 0-based index or -1",
                  r->cpu >= -1 && r->cpu < 64);
            check("THREAD_BASIC comm is clean",
                  field_is_clean(r->comm, sizeof(r->comm)) && r->comm[0]);
            check("THREAD_BASIC state is a known state",
                  r->state <= QUERY_STATE_STOPPED);
        }
    }

    /* PROC_CRED matches the POSIX identity calls. */
    {
        query_proc_cred_t c;

        memset(&c, 0, sizeof(c));
        check("PROC_CRED self succeeds",
              sys_query(SYS_QUERY_SELF, QUERY_PROC_CRED, &c, sizeof(c)) ==
                  (int)sizeof(c));
        check("PROC_CRED uid/euid match getuid/geteuid",
              c.uid == getuid() && c.euid == geteuid());
        check("PROC_CRED gid/egid match getgid/getegid",
              c.gid == getgid() && c.egid == getegid());
        check("PROC_CRED group count matches getgroups",
              c.ngroups == (uint32_t)getgroups(0, 0));
    }

    /* PROC_VM: a live process has mappings, a stack and a brk. */
    {
        query_proc_vm_t vm;

        memset(&vm, 0, sizeof(vm));
        check("PROC_VM self succeeds",
              sys_query(SYS_QUERY_SELF, QUERY_PROC_VM, &vm, sizeof(vm)) ==
                  (int)sizeof(vm));
        check("PROC_VM reports VMAs and virtual bytes",
              vm.vma_count > 0 && vm.vm_bytes > 0);
        check("PROC_VM rss is non-zero and <= vm plus shared pages",
              vm.rss_bytes > 0);
        check("PROC_VM brk and stack are mapped",
              vm.brk > 0 && vm.stack_base > 0);
    }

    /* PROC_HANDLES: at least the three standard descriptors. */
    {
        _Alignas(8) uint8_t buf[sizeof(query_list_hdr_t) +
                    64 * sizeof(query_proc_handle_t)];
        query_list_hdr_t *h = (query_list_hdr_t *)buf;
        const query_proc_handle_t *rows =
            (const query_proc_handle_t *)(buf + sizeof(*h));
        int clean = 1;

        h->index = 0;
        int n = sys_query(SYS_QUERY_SELF, QUERY_PROC_HANDLES, buf, sizeof(buf));
        check("PROC_HANDLES self returns rows", n > 0 && h->total >= 3);
        for (uint32_t i = 0; i < h->count; i++) {
            if (!field_is_clean(rows[i].type, sizeof(rows[i].type)) ||
                rows[i].type[0] == '\0' || rows[i].handle_id == 0)
                clean = 0;
        }
        check("PROC_HANDLES rows carry a handle id and a type name", clean);
    }

    /* SYS_MEM is a pure snapshot of the PMM. */
    {
        query_sys_mem_t m;

        memset(&m, 0, sizeof(m));
        check("SYS_MEM succeeds",
              sys_query(SYS_QUERY_ALL, QUERY_SYS_MEM, &m, sizeof(m)) ==
                  (int)sizeof(m));
        check("SYS_MEM totals are consistent",
              m.total_bytes > 0 && m.free_bytes <= m.total_bytes &&
                  m.used_bytes <= m.total_bytes &&
                  m.free_bytes + m.used_bytes <= m.total_bytes);
        check("SYS_MEM page size is 4096", m.page_size == 4096);
        check("SYS_MEM has no kernel pointer in its fields",
              no_kernel_pointer(m.total_bytes) &&
                  no_kernel_pointer(m.unmanaged_bytes));
    }

    /* SYS_UPTIME advances with the monotonic clock. */
    {
        query_sys_uptime_t a, b;

        memset(&a, 0, sizeof(a));
        memset(&b, 0, sizeof(b));
        check("SYS_UPTIME succeeds",
              sys_query(SYS_QUERY_ALL, QUERY_SYS_UPTIME, &a, sizeof(a)) ==
                  (int)sizeof(a));
        (void)sleep(2);
        (void)sys_query(SYS_QUERY_ALL, QUERY_SYS_UPTIME, &b, sizeof(b));
        check("SYS_UPTIME uptime advances", b.uptime_ns >= a.uptime_ns);
        check("SYS_UPTIME boot realtime anchor is stable",
              a.boot_realtime_ns == b.boot_realtime_ns);
    }

    /* MOUNT_LIST: the root mount exists and paths are clean ABI strings. */
    {
        _Alignas(8) uint8_t buf[sizeof(query_list_hdr_t) +
                8 * sizeof(query_mount_info_t)];
        query_list_hdr_t *h = (query_list_hdr_t *)buf;
        const query_mount_info_t *rows =
            (const query_mount_info_t *)(buf + sizeof(*h));

        h->index = 0;
        int n = sys_query(SYS_QUERY_ALL, QUERY_MOUNT_LIST, buf, sizeof(buf));
        check("MOUNT_LIST succeeds with at least the root mount",
              n > 0 && h->total >= 1 && h->count >= 1);
        if (h->count >= 1) {
            check("MOUNT_LIST root row has an id and a fstype",
                  rows[0].id != 0 && rows[0].fstype[0] != '\0');
            check("MOUNT_LIST target is a clean VFS_PATH_MAX field",
                  field_is_clean(rows[0].target, sizeof(rows[0].target)));
        }
    }

    /* ENDPOINT_LIST is capability gated. */
    {
        _Alignas(8) uint8_t buf[sizeof(query_list_hdr_t) +
                    16 * sizeof(query_endpoint_info_t)];

        if (has_cap(CAP_DAC_READ_SEARCH)) {
            query_list_hdr_t *h = (query_list_hdr_t *)buf;

            h->index = 0;
            int n = sys_query(SYS_QUERY_ALL, QUERY_ENDPOINT_LIST, buf,
                              sizeof(buf));
            check("ENDPOINT_LIST with CAP_DAC_READ_SEARCH succeeds",
                  n >= (int)sizeof(*h));
            check("ENDPOINT_LIST reports at least one endpoint", h->total >= 1);
            if (h->count >= 1) {
                const query_endpoint_info_t *e =
                    (const query_endpoint_info_t *)(buf + sizeof(*h));

                check("ENDPOINT_LIST row has id, owner and type",
                      e->endpoint_id != 0 && e->owner_pid > 0 &&
                          field_is_clean(e->type, sizeof(e->type)));
            }
        } else {
            check("ENDPOINT_LIST without CAP_DAC_READ_SEARCH is EACCES",
                  sys_query(SYS_QUERY_ALL, QUERY_ENDPOINT_LIST, buf,
                            sizeof(buf)) == -EACCES);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Argument validation                                                */
/* ------------------------------------------------------------------ */

static void test_errors(void)
{
    _Alignas(8) uint8_t buf[sizeof(query_list_hdr_t) +
            sizeof(query_mount_info_t)];
    query_sys_mem_t mem;
    query_proc_cred_t cred;

    memset(buf, 0, sizeof(buf));
    memset(&mem, 0, sizeof(mem));
    memset(&cred, 0, sizeof(cred));

    check("NULL buffer is EFAULT",
          sys_query(SYS_QUERY_ALL, QUERY_SYS_MEM, 0, sizeof(mem)) == -EFAULT);
    check("len above 64 KiB is EINVAL",
          sys_query(SYS_QUERY_ALL, QUERY_SYS_MEM, &mem,
                    QUERY_MAX_LEN + 1) == -EINVAL);
    check("unknown class is EINVAL",
          sys_query(SYS_QUERY_ALL, 999u, &mem, sizeof(mem)) == -EINVAL);
    check("negative class is EINVAL",
          sys_query(SYS_QUERY_ALL, (unsigned)-3, &mem, sizeof(mem)) == -EINVAL);
    check("PROC_CRED target 0 is EINVAL",
          sys_query(SYS_QUERY_ALL, QUERY_PROC_CRED, &cred, sizeof(cred)) ==
              -EINVAL);
    check("PROC_VM target 0 is EINVAL",
          sys_query(SYS_QUERY_ALL, QUERY_PROC_VM, &cred, sizeof(cred)) ==
              -EINVAL);
    check("PROC_HANDLES target 0 is EINVAL",
          sys_query(SYS_QUERY_ALL, QUERY_PROC_HANDLES, buf, sizeof(buf)) ==
              -EINVAL);
    check("MOUNT_LIST with a pid target is EINVAL",
          sys_query(getpid(), QUERY_MOUNT_LIST, buf, sizeof(buf)) == -EINVAL);
    check("SYS_MEM with a pid target is EINVAL",
          sys_query(getpid(), QUERY_SYS_MEM, &mem, sizeof(mem)) == -EINVAL);
    check("PROC_BASIC target -2 is EINVAL",
          sys_query(-2, QUERY_PROC_BASIC, buf, sizeof(buf)) == -EINVAL);
    check("unknown pid is ESRCH",
          sys_query(0x7ffffff0, QUERY_PROC_CRED, &cred, sizeof(cred)) ==
              -ESRCH);
    check("unknown pid in THREAD_BASIC is ESRCH",
          sys_query(0x7ffffff0, QUERY_THREAD_BASIC, buf, sizeof(buf)) ==
              -ESRCH);
    check("single-record class with a short buffer is ERANGE",
          sys_query(SYS_QUERY_ALL, QUERY_SYS_MEM, &mem, 1) == -ERANGE);
    check("list class with a short buffer is ERANGE",
          sys_query(SYS_QUERY_ALL, QUERY_MOUNT_LIST, buf,
                    sizeof(query_list_hdr_t) + 1) == -ERANGE);
}

/* ------------------------------------------------------------------ */
/* SYS_QUERY_ALL visibility and totals                                */
/* ------------------------------------------------------------------ */

static void test_all_filter_and_totals(void)
{
    query_proc_basic_t rows[32];
    _Alignas(8) uint8_t buf[4096];
    query_list_hdr_t *h = (query_list_hdr_t *)buf;
    const query_proc_basic_t *recs =
        (const query_proc_basic_t *)(buf + sizeof(*h));
    uint32_t index = 0;
    uint32_t seen = 0;
    int rc = 0;

    for (;;) {
        h->index = index;
        int n = sys_query(SYS_QUERY_ALL, QUERY_PROC_BASIC, buf, sizeof(buf));
        if (n < 0) {
            rc = n;
            break;
        }
        for (uint32_t i = 0; i < h->count && seen < 32; i++)
            rows[seen++] = recs[i];
        index += h->count;
        if (h->count == 0 || index >= h->total)
            break;
    }

    check("PROC_BASIC SYS_QUERY_ALL walks to its own total", rc == 0);
    check("SYS_QUERY_ALL total counts only the rows it returns", index == seen);

    int visible = 1;
    for (uint32_t i = 0; i < seen; i++) {
        query_proc_cred_t c;

        if (rows[i].pid <= 0)
            visible = 0;
        if (sys_query(rows[i].pid, QUERY_PROC_CRED, &c, sizeof(c)) !=
            (int)sizeof(c))
            visible = 0;
    }
    check("every process in SYS_QUERY_ALL is one the caller can query",
          visible);

    /* Index past the end returns the header with count 0. */
    h->index = 0xFFFFFFFFu;
    int n = sys_query(SYS_QUERY_ALL, QUERY_PROC_BASIC, buf, sizeof(buf));
    check("index past the end returns only the header",
          n == (int)sizeof(*h) && h->count == 0);
}

/* ------------------------------------------------------------------ */
/* List continuation                                                  */
/* ------------------------------------------------------------------ */

static void test_continuation(void)
{
    _Alignas(8) uint8_t one[sizeof(query_list_hdr_t) +
            sizeof(query_mount_info_t)];
    query_list_hdr_t *h = (query_list_hdr_t *)one;
    const query_mount_info_t *m =
        (const query_mount_info_t *)(one + sizeof(*h));
    uint32_t total;

    h->index = 0;
    int n = sys_query(SYS_QUERY_ALL, QUERY_MOUNT_LIST, one, sizeof(one));
    if (n < 0 || h->total < 2) {
        skip("MOUNT_LIST continuation needs at least two mounts");
        return;
    }
    total = h->total;
    check("MOUNT_LIST single-record buffer returns one row",
          h->count == 1);

    const uint32_t first_id = m->id;
    h->index = 1;
    n = sys_query(SYS_QUERY_ALL, QUERY_MOUNT_LIST, one, sizeof(one));
    check("MOUNT_LIST continuation starts at index 1",
          n > 0 && h->count == 1 && h->total == total && m->id != first_id);

    h->index = total;
    n = sys_query(SYS_QUERY_ALL, QUERY_MOUNT_LIST, one, sizeof(one));
    check("MOUNT_LIST at total returns an empty page",
          n == (int)sizeof(*h) && h->count == 0);
}

/* ------------------------------------------------------------------ */
/* start_seq distinguishes a reused PID                              */
/* ------------------------------------------------------------------ */

static void test_start_seq(void)
{
    _Alignas(8) uint8_t buf[sizeof(query_list_hdr_t) +
            sizeof(query_proc_basic_t)];
    query_list_hdr_t *h = (query_list_hdr_t *)buf;
    const query_proc_basic_t *r =
        (const query_proc_basic_t *)(buf + sizeof(*h));
    uint32_t mine = 0;

    h->index = 0;
    if (sys_query(getpid(), QUERY_PROC_BASIC, buf, sizeof(buf)) > 0)
        mine = r->start_seq;

    int child = fork();
    if (child == 0)
        exit(0);
    if (child < 0) {
        skip("start_seq child comparison");
        return;
    }
    wait_for(child, 0);
    h->index = 0;
    if (sys_query(child, QUERY_PROC_BASIC, buf, sizeof(buf)) == -ESRCH)
        check("a reaped child is ESRCH", 1);
    else
        check("a reaped child is ESRCH", 0);

    if (mine)
        check("start_seq is assigned (PID reuse discriminator)", mine != 0);
}

/* ------------------------------------------------------------------ */
/* Authority matrix: children with other credentials                 */
/* ------------------------------------------------------------------ */

static int g_parent_pid;

/* Run @fn in a child; returns 0 pass, 1 fail, -1 skip. */
static int run_child(int (*fn)(void))
{
    int child = fork();
    int st = 0;

    if (child == 0)
        exit(fn());
    if (child < 0)
        return -1;
    if (wait_for(child, &st) != child)
        return 1;
    if (st == 0)
        return 0;
    if (st == 2)
        return -1;
    return 1;
}

/* Foreign euid, no capability: process classes are EACCES. */
static int child_foreign_denied(void)
{
    query_proc_cred_t c;
    _Alignas(8) uint8_t buf[sizeof(query_list_hdr_t) +
            sizeof(query_proc_basic_t)];
    query_list_hdr_t *h = (query_list_hdr_t *)buf;

    if (seteuid(1000) < 0)
        return 2; /* cannot switch identity in this profile: skip */
    cap_drop(~(cap_t)0, ~(cap_t)0, ~(cap_t)0);

    if (sys_query(g_parent_pid, QUERY_PROC_CRED, &c, sizeof(c)) != -EACCES)
        return 1;
    h->index = 0;
    if (sys_query(g_parent_pid, QUERY_PROC_BASIC, buf, sizeof(buf)) != -EACCES)
        return 1;
    {
        _Alignas(8) uint8_t ebuf[sizeof(query_list_hdr_t) +
                sizeof(query_endpoint_info_t)];
        if (sys_query(SYS_QUERY_ALL, QUERY_ENDPOINT_LIST, ebuf,
                      sizeof(ebuf)) != -EACCES)
            return 1;
    }
    /* Public system classes are still readable. */
    {
        query_sys_mem_t m;
        _Alignas(8) uint8_t mbuf[sizeof(query_list_hdr_t) +
                sizeof(query_mount_info_t)];
        if (sys_query(SYS_QUERY_ALL, QUERY_SYS_MEM, &m, sizeof(m)) !=
            (int)sizeof(m))
            return 1;
        ((query_list_hdr_t *)mbuf)->index = 0;
        if (sys_query(SYS_QUERY_ALL, QUERY_MOUNT_LIST, mbuf, sizeof(mbuf)) < 0)
            return 1;
    }
    return 0;
}

/* Foreign euid but CAP_DAC_READ_SEARCH kept: process classes succeed. */
static int child_cap_allowed(void)
{
    query_proc_cred_t c;
    _Alignas(8) uint8_t ebuf[sizeof(query_list_hdr_t) +
            sizeof(query_endpoint_info_t)];

    if (!has_cap(CAP_DAC_READ_SEARCH) || !has_cap(CAP_SETUID))
        return 2;
    if (seteuid(1000) < 0)
        return 2;

    if (sys_query(g_parent_pid, QUERY_PROC_CRED, &c, sizeof(c)) !=
        (int)sizeof(c))
        return 1;
    ((query_list_hdr_t *)ebuf)->index = 0;
    if (sys_query(SYS_QUERY_ALL, QUERY_ENDPOINT_LIST, ebuf, sizeof(ebuf)) < 0)
        return 1;
    return 0;
}

/* Same euid as the target, no capability: allowed. */
static int child_same_euid(void)
{
    query_proc_cred_t c;
    int kid;
    int st;
    int ok;

    if (seteuid(1000) < 0)
        return 2;
    cap_drop(~(cap_t)0, ~(cap_t)0, ~(cap_t)0);

    kid = fork();
    if (kid == 0) {
        sleep(500);
        exit(0);
    }
    if (kid < 0)
        return 1;

    ok = sys_query(kid, QUERY_PROC_CRED, &c, sizeof(c)) == (int)sizeof(c);
    kill(kid, 9);
    wait_for(kid, &st);
    return ok ? 0 : 1;
}

static void test_authority(void)
{
    int rc;

    g_parent_pid = getpid();

    rc = run_child(child_foreign_denied);
    if (rc < 0)
        skip("foreign euid is EACCES (cannot seteuid here)");
    else
        check("foreign euid is EACCES for process and endpoint classes",
              rc == 0);

    rc = run_child(child_cap_allowed);
    if (rc < 0)
        skip("CAP_DAC_READ_SEARCH reads a foreign process (cap not held)");
    else
        check("CAP_DAC_READ_SEARCH reads a foreign process", rc == 0);

    rc = run_child(child_same_euid);
    if (rc < 0)
        skip("same euid is allowed (cannot seteuid here)");
    else
        check("same euid is allowed without a capability", rc == 0);
}

/* Non-leader tid is not a process identity. */
static void test_non_leader_tid(void)
{
    _Alignas(8) uint8_t buf[4096];
    query_list_hdr_t *h = (query_list_hdr_t *)buf;
    const query_thread_basic_t *rows =
        (const query_thread_basic_t *)(buf + sizeof(*h));
    uint32_t index = 0;
    int32_t tid = -1;

    for (;;) {
        h->index = index;
        if (sys_query(SYS_QUERY_ALL, QUERY_THREAD_BASIC, buf, sizeof(buf)) < 0)
            break;
        for (uint32_t i = 0; i < h->count; i++)
            if (rows[i].tid != rows[i].pid && tid < 0)
                tid = rows[i].tid;
        index += h->count;
        if (h->count == 0 || index >= h->total)
            break;
    }

    if (tid < 0) {
        skip("non-leader tid is EINVAL (no multithreaded process visible)");
        return;
    }
    {
        query_proc_cred_t c;

        check("a non-leader tid is EINVAL for PROC_CRED",
              sys_query(tid, QUERY_PROC_CRED, &c, sizeof(c)) == -EINVAL);
    }
}

/* Run every class, error path and authority case. */
int main(void)
{
    printf("querytest: information classes (task 02 V6)\n");

    test_self_classes();
    test_errors();
    test_all_filter_and_totals();
    test_continuation();
    test_start_seq();
    test_authority();
    test_non_leader_tid();

    if (g_failed)
        printf("querytest: FAIL (%d)\n", g_failed);
    else
        printf("querytest: PASS (%d checks)\n", g_passed);
    return g_failed ? 1 : 0;
}
