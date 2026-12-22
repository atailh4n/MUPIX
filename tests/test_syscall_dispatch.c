// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * tests/test_syscall_dispatch.c - Permanent regression test for MUPIX 0.9-B
 * syscall table dispatch, ABI slot stability, need_resched handling, and
 * kernel/syscall/usercopy.c bounds & access-bracket safety.
 *
 * Compiles and links the REAL kernel/syscall/syscall.c and
 * kernel/syscall/usercopy.c directly on the host.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <arch/paging.h>
#include <arch/percpu.h>
#include <arch/user.h>

#include <kernel/console.h>
#include <kernel/errno.h>
#include <kernel/sched.h>
#include <kernel/syscall.h>
#include <kernel/task.h>

#include "kernel/syscall/internal.h"

/* ------------------------------------------------------------------ */
/* Complete ABI table: 142 slots (0..141), 128 bound                   */
/* Slots 0 (SYS_INVALID), 17/18/84 (retired info calls), 70..75        */
/* (retired kernel net), 82, 85..87 are intentionally NULL and must    */
/* return -ENOSYS.                                                    */
/* ------------------------------------------------------------------ */

#define EXPECTED_SYSCALL_SLOTS 142u
#define EXPECTED_BOUND_COUNT   128u

#define SYSCALL_LIST(X) \
    X(1,   SYS_PRINT,              sys_print) \
    X(2,   SYS_CLEAR,              sys_clear) \
    X(3,   SYS_YIELD,              sys_yield) \
    X(4,   SYS_FORK,               sys_fork) \
    X(5,   SYS_EXIT,               sys_exit) \
    X(6,   SYS_EXECVE,             sys_execve) \
    X(7,   SYS_GETPID,             sys_getpid) \
    X(8,   SYS_SLEEP,              sys_sleep) \
    X(9,   SYS_REBOOT,             sys_reboot) \
    X(10,  SYS_WAIT,               sys_wait) \
    X(11,  SYS_READ,               sys_read) \
    X(12,  SYS_DMESG,              sys_dmesg) \
    X(13,  SYS_OPEN,               sys_open) \
    X(14,  SYS_READFD,             sys_readfd) \
    X(15,  SYS_WRITEFD,            sys_writefd) \
    X(16,  SYS_CLOSEFD,            sys_closefd) \
    X(19,  SYS_READDIR,            sys_readdir) \
    X(20,  SYS_STAT,               sys_stat) \
    X(21,  SYS_UNLINK,             sys_unlink) \
    X(22,  SYS_MKDIR,              sys_mkdir) \
    X(23,  SYS_GETUID,             sys_getuid) \
    X(24,  SYS_GETGID,             sys_getgid) \
    X(25,  SYS_SETUID,             sys_setuid) \
    X(26,  SYS_SETGID,             sys_setgid) \
    X(27,  SYS_SHUTDOWN,           sys_shutdown) \
    X(28,  SYS_ENDPOINT_CREATE,    sys_endpoint_create) \
    X(29,  SYS_SEND,               sys_send) \
    X(30,  SYS_RECV,               sys_recv) \
    X(31,  SYS_CALL,               sys_call) \
    X(32,  SYS_REPLY,              sys_reply) \
    X(33,  SYS_SHM_CREATE,         sys_shm_create) \
    X(34,  SYS_SHM_MAP,            sys_shm_map) \
    X(35,  SYS_SHM_UNMAP,          sys_shm_unmap) \
    X(36,  SYS_RESTRICT,           sys_restrict) \
    X(37,  SYS_GETRANDOM,          sys_getrandom) \
    X(38,  SYS_BRK,                sys_brk) \
    X(39,  SYS_MMAP,               sys_mmap) \
    X(40,  SYS_MUNMAP,             sys_munmap) \
    X(41,  SYS_MPROTECT,           sys_mprotect) \
    X(42,  SYS_LSEEK,              sys_lseek) \
    X(43,  SYS_FSTAT,              sys_fstat) \
    X(44,  SYS_DUP,                sys_dup) \
    X(45,  SYS_DUP2,               sys_dup2) \
    X(46,  SYS_DUP3,               sys_dup3) \
    X(47,  SYS_PIPE2,              sys_pipe2) \
    X(48,  SYS_GETDENTS64,         sys_getdents64) \
    X(49,  SYS_FCNTL,              sys_fcntl) \
    X(50,  SYS_CHDIR,              sys_chdir) \
    X(51,  SYS_GETCWD,             sys_getcwd) \
    X(52,  SYS_FCHDIR,             sys_fchdir) \
    X(53,  SYS_OPENAT,             sys_openat) \
    X(54,  SYS_UNAME,              sys_uname) \
    X(55,  SYS_DISPLAY_INFO,       sys_display_info) \
    X(56,  SYS_DISPLAY_MAP,        sys_display_map) \
    X(57,  SYS_DISPLAY_FLUSH,      sys_display_flush) \
    X(58,  SYS_DISPLAY_READ_INPUT, sys_display_read_input) \
    X(59,  SYS_CLONE,              sys_clone) \
    X(60,  SYS_GETTID,             sys_gettid) \
    X(61,  SYS_EXIT_GROUP,         sys_exit_group) \
    X(62,  SYS_GETCPU,             sys_getcpu) \
    X(63,  SYS_FUTEX,              sys_futex) \
    X(64,  SYS_SET_TID_ADDRESS,    sys_set_tid_address) \
    X(65,  SYS_CLOCK_GETTIME,      sys_clock_gettime) \
    X(66,  SYS_CLOCK_GETRES,       sys_clock_getres) \
    X(67,  SYS_GETTIMEOFDAY,       sys_gettimeofday) \
    X(68,  SYS_NANOSLEEP,          sys_nanosleep) \
    X(69,  SYS_CLOCK_NANOSLEEP,    sys_clock_nanosleep) \
    X(76,  SYS_MMIO_MAP,           sys_mmio_map) \
    X(77,  SYS_IO_IN,              sys_io_in) \
    X(78,  SYS_IO_OUT,             sys_io_out) \
    X(79,  SYS_DMA_CREATE,         sys_dma_create) \
    X(80,  SYS_DMA_PHYS,           sys_dma_phys) \
    X(81,  SYS_DEVICE_OPEN,        sys_device_open) \
    X(83,  SYS_KILL,               sys_kill) \
    X(88,  SYS_SET_THREAD_AREA,    sys_set_thread_area) \
    X(89,  SYS_GET_THREAD_AREA,    sys_get_thread_area) \
    X(90,  SYS_SHM_SIZE,           sys_shm_size) \
    X(91,  SYS_IPC_SEND_V2,        sys_ipc_send_v2) \
    X(92,  SYS_IPC_RECV_V2,        sys_ipc_recv_v2) \
    X(93,  SYS_IPC_CALL_V2,        sys_ipc_call_v2) \
    X(94,  SYS_IPC_REPLY_V2,       sys_ipc_reply_v2) \
    X(95,  SYS_IPC_CANCEL,         sys_ipc_cancel) \
    X(96,  SYS_WAITPID,            sys_waitpid) \
    X(97,  SYS_DEVICE_LIST,        sys_device_list) \
    X(98,  SYS_DEVICE_CLAIM,       sys_device_claim) \
    X(99,  SYS_DEVICE_RELEASE,     sys_device_release) \
    X(100, SYS_DEVICE_POLL_EVENT,  sys_device_poll_event) \
    X(101, SYS_DEVICE_IRQ_WAIT,    sys_device_irq_wait) \
    X(102, SYS_DEVICE_IRQ_ACK,     sys_device_irq_ack) \
    X(103, SYS_DEVICE_DMA_ALLOC,   sys_device_dma_alloc) \
    X(104, SYS_DEVICE_DMA_QUIESCE, sys_device_dma_quiesce) \
    X(105, SYS_DEVICE_MMIO_UNMAP,  sys_device_mmio_unmap) \
    X(106, SYS_DEVICE_INFO,        sys_device_info) \
    X(107, SYS_INPUT_READ,         sys_input_read) \
    X(108, SYS_DEVICE_PCI_READ,    sys_device_pci_read) \
    X(109, SYS_PROBE,             sys_probe) \
    X(110, SYS_SIGACTION,         sys_sigaction) \
    X(111, SYS_SIGPROCMASK,       sys_sigprocmask) \
    X(112, SYS_SIGRETURN,         sys_sigreturn) \
    X(113, SYS_SETPGID,           sys_setpgid) \
    X(114, SYS_GETPGID,           sys_getpgid) \
    X(115, SYS_GETEUID,           sys_geteuid) \
    X(116, SYS_GETEGID,           sys_getegid) \
    X(117, SYS_GETGROUPS,         sys_getgroups) \
    X(118, SYS_SETEUID,           sys_seteuid) \
    X(119, SYS_SETEGID,           sys_setegid) \
    X(120, SYS_SETGROUPS,         sys_setgroups) \
    X(121, SYS_GETCRED,           sys_getcred) \
    X(122, SYS_CHMOD,             sys_chmod) \
    X(123, SYS_FCHMOD,            sys_fchmod) \
    X(124, SYS_CHOWN,             sys_chown) \
    X(125, SYS_FCHOWN,            sys_fchown) \
    X(126, SYS_ACL_GET,           sys_acl_get) \
    X(127, SYS_ACL_SET,           sys_acl_set) \
    X(128, SYS_ACL_DELETE,        sys_acl_delete) \
    X(129, SYS_CAP_DROP,          sys_cap_drop) \
    X(130, SYS_CAP_SET_INHERITABLE, sys_cap_set_inheritable) \
    X(131, SYS_TOKEN_CREATE,      sys_token_create) \
    X(132, SYS_TOKEN_APPLY,       sys_token_apply) \
    X(133, SYS_IPC_PEER_CRED,     sys_ipc_peer_cred) \
    X(134, SYS_DEVICE_SET_SECURITY, sys_device_set_security) \
    X(135, SYS_MOUNT,             sys_mount) \
    X(136, SYS_UMOUNT,            sys_umount) \
    X(137, SYS_ROOT_SWITCH,       sys_root_switch) \
    X(138, SYS_QUERY,             sys_query_class) \
    X(139, SYS_RENAME,            sys_rename) \
    X(140, SYS_DEV_REGISTER,      sys_dev_register) \
    X(141, SYS_DEV_UNREGISTER,    sys_dev_unregister)

/* Compile-time lock on every SYS_* ABI constant */
_Static_assert(SYS_INVALID == 0, "SYS_INVALID must be 0");
#define CHECK_ABI_MACRO(num, macro, fn) \
    _Static_assert((macro) == (num), #macro " ABI number drifted!");
SYSCALL_LIST(CHECK_ABI_MACRO)
#undef CHECK_ABI_MACRO

/* ------------------------------------------------------------------ */
/* Test harness & fakes for syscall.c + usercopy.c                    */
/* ------------------------------------------------------------------ */

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_ASSERT(cond, msg) \
    do { \
        if (cond) { \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s (line %d)\n", msg, __LINE__); \
            tests_failed++; \
        } \
    } while (0)

#define TEST_ASSERT_EQ(a, b, msg) \
    do { \
        long long _va = (long long)(a); \
        long long _vb = (long long)(b); \
        if (_va == _vb) { \
            tests_passed++; \
        } else { \
            printf("  FAIL: %s (got %lld, expected %lld, line %d)\n", \
                   msg, _va, _vb, __LINE__); \
            tests_failed++; \
        } \
    } while (0)

static percpu_t g_cpu = { .index = 0, .need_resched = 0 };
static sched_task_t g_task = { .pid = 42 };
static int g_sched_calls = 0;
static int g_console_calls = 0;

percpu_t *this_cpu(void) { return &g_cpu; }
task_t *task_get_current(void) { return &g_task; }

void sched_schedule(void)
{
    g_sched_calls++;
    g_cpu.need_resched = 0;
}

void console_puts(const char *s) { (void)s; g_console_calls++; }
void console_putc(char c) { (void)c; g_console_calls++; }
void console_put_hex(uintptr_t v) { (void)v; g_console_calls++; }

/* Dispatch spy state */
static uint32_t g_handler_hits[EXPECTED_SYSCALL_SLOTS];
static uint32_t g_total_handler_hits = 0;
static uint32_t g_last_handler_id = 0xFFFFFFFFu;
static uintptr_t g_last_args[6];
static int g_trigger_resched = 0;
static int g_use_override_ret = 0;
static intptr_t g_override_ret_val = 0;

static intptr_t record_handler(uint32_t id,
                               uintptr_t a0, uintptr_t a1, uintptr_t a2,
                               uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    g_total_handler_hits++;
    if (id < EXPECTED_SYSCALL_SLOTS)
        g_handler_hits[id]++;
    g_last_handler_id = id;
    g_last_args[0] = a0;
    g_last_args[1] = a1;
    g_last_args[2] = a2;
    g_last_args[3] = a3;
    g_last_args[4] = a4;
    g_last_args[5] = a5;
    if (g_trigger_resched)
        g_cpu.need_resched = 1;
    if (g_use_override_ret)
        return g_override_ret_val;
    return (intptr_t)(0x4D550000u + id);
}

#define DEFINE_STUB_HANDLER(num, macro, fn) \
    intptr_t fn(uintptr_t a0, uintptr_t a1, uintptr_t a2, \
                uintptr_t a3, uintptr_t a4, uintptr_t a5) \
    { \
        return record_handler((num), a0, a1, a2, a3, a4, a5); \
    }
SYSCALL_LIST(DEFINE_STUB_HANDLER)
#undef DEFINE_STUB_HANDLER

/* Usercopy arch hook fakes */
static uint8_t g_fake_user_mem[256];
static uintptr_t g_fake_ulimit = 0;
static int g_uaccess_depth = 0;
static int g_uaccess_pairs = 0;
static int g_uaccess_token_mismatch = 0;
static int g_inject_raw_fault = 0;
static const uintptr_t FAKE_UACCESS_TOKEN = (uintptr_t)0xA55A1234u;

uintptr_t arch_user_limit(void)
{
    return g_fake_ulimit;
}

bool paging_user_range_in_bounds(uintptr_t addr, size_t len)
{
    const uintptr_t base = (uintptr_t)g_fake_user_mem;
    const uintptr_t lim = g_fake_ulimit;
    if (addr < base || addr >= lim)
        return false;
    if (len > (size_t)(lim - addr))
        return false;
    return true;
}

uintptr_t arch_user_access_begin(void)
{
    g_uaccess_depth++;
    return FAKE_UACCESS_TOKEN;
}

void arch_user_access_end(uintptr_t old)
{
    if (old != FAKE_UACCESS_TOKEN)
        g_uaccess_token_mismatch++;
    g_uaccess_depth--;
    g_uaccess_pairs++;
}

int arch_usercopy_raw(void *dest, const void *src, size_t n)
{
    if (g_inject_raw_fault)
        return -1;
    memcpy(dest, src, n);
    return 0;
}

int arch_strncpy_from_user_raw(char *dest, const char *src, size_t limit)
{
    if (g_inject_raw_fault)
        return -1;
    for (size_t i = 0; i < limit; i++)
    {
        dest[i] = src[i];
        if (src[i] == '\0')
            return (int)i;
    }
    if (limit > 0)
        dest[limit - 1] = '\0';
    return -2;
}

/* ------------------------------------------------------------------ */
/* Tests                                                              */
/* ------------------------------------------------------------------ */

static void test_full_table_bijection(void)
{
    printf("Testing: syscall_table 0..114 bijection & argument "
           "forwarding...\n");

    memset(g_handler_hits, 0, sizeof(g_handler_hits));
    g_total_handler_hits = 0;
    g_sched_calls = 0;
    g_cpu.need_resched = 0;
    g_trigger_resched = 0;
    g_use_override_ret = 0;

    static const uint8_t is_bound[EXPECTED_SYSCALL_SLOTS] = {
        [0] = 0,
        [70] = 0, [71] = 0, [72] = 0, [73] = 0, [74] = 0, [75] = 0,
        [82] = 0,
#define MARK_BOUND(num, macro, fn) [num] = 1,
        SYSCALL_LIST(MARK_BOUND)
#undef MARK_BOUND
    };

    uint32_t bound_checked = 0;
    for (uint32_t num = 0; num < EXPECTED_SYSCALL_SLOTS; num++)
    {
        uintptr_t args[6] = {
            (uintptr_t)(0x1000u + num),
            (uintptr_t)(0x2000u + num),
            (uintptr_t)(0x3000u + num),
            (uintptr_t)(0x4000u + num),
            (uintptr_t)(0x5000u + num),
            (uintptr_t)(0x6000u + num),
        };
        g_last_handler_id = 0xFFFFFFFFu;
        const intptr_t rc = syscall_dispatch(num, args);

        if (!is_bound[num])
        {
            TEST_ASSERT_EQ(rc, -ENOSYS, "unbound slot returns -ENOSYS");
            TEST_ASSERT_EQ(g_last_handler_id, 0xFFFFFFFFu,
                           "unbound slot invokes no handler");
        }
        else
        {
            bound_checked++;
            TEST_ASSERT_EQ(rc, (intptr_t)(0x4D550000u + num),
                           "bound slot dispatches exact ABI handler");
            TEST_ASSERT_EQ(g_last_handler_id, num,
                           "handler id matches syscall number");
            TEST_ASSERT_EQ(g_last_args[0], args[0], "arg0 forwarded");
            TEST_ASSERT_EQ(g_last_args[1], args[1], "arg1 forwarded");
            TEST_ASSERT_EQ(g_last_args[2], args[2], "arg2 forwarded");
            TEST_ASSERT_EQ(g_last_args[3], args[3], "arg3 forwarded");
            TEST_ASSERT_EQ(g_last_args[4], args[4], "arg4 forwarded");
            TEST_ASSERT_EQ(g_last_args[5], args[5], "arg5 forwarded");
        }
    }

    TEST_ASSERT_EQ(bound_checked, EXPECTED_BOUND_COUNT,
                   "exactly 128 bound slots verified");
    TEST_ASSERT_EQ(g_total_handler_hits, EXPECTED_BOUND_COUNT,
                   "total handler invocations == 128");
    TEST_ASSERT_EQ(g_sched_calls, 0,
                   "sched_schedule not called when need_resched == 0");

    /* Confirm every bound handler was called exactly once (no duplicates/gaps). */
    int all_unique = 1;
    for (uint32_t i = 0; i < EXPECTED_SYSCALL_SLOTS; i++)
    {
        if (is_bound[i] && g_handler_hits[i] != 1u)
            all_unique = 0;
        if (!is_bound[i] && g_handler_hits[i] != 0u)
            all_unique = 0;
    }
    TEST_ASSERT(all_unique,
                "128 distinct handlers mapped 1-to-1 with zero duplicates");
}

static void test_invalid_and_oob_syscalls(void)
{
    printf("Testing: invalid (0), retired net (70..75), reserved "
           "(82, 85..87), and OOB (>=142) syscalls...\n");

    const uint32_t bad_nums[] = {
        0u, 17u, 18u, 70u, 71u, 72u, 73u, 74u, 75u, 82u, 84u, 85u, 86u, 87u,
        142u, 143u, 255u,
        1024u, 0x7FFFFFFFu, 0xFFFFFFFFu
    };
    uintptr_t args[6] = { 1, 2, 3, 4, 5, 6 };

    g_sched_calls = 0;
    g_cpu.need_resched = 1; /* Invalid syscall must return -ENOSYS without scheduling */
    const uint32_t hits_before = g_total_handler_hits;

    for (size_t i = 0; i < sizeof(bad_nums) / sizeof(bad_nums[0]); i++)
    {
        g_console_calls = 0;
        const intptr_t rc = syscall_dispatch(bad_nums[i], args);
        TEST_ASSERT_EQ(rc, -ENOSYS, "invalid/reserved/OOB syscall returns -ENOSYS");
        TEST_ASSERT(g_console_calls > 0, "unknown syscall logs diagnostic message");
    }

    TEST_ASSERT_EQ(g_total_handler_hits, hits_before,
                   "no handler executed for invalid/OOB numbers");
    TEST_ASSERT_EQ(g_sched_calls, 0,
                   "invalid/OOB syscall does not trigger sched_schedule");
    g_cpu.need_resched = 0;
}

static void test_return_values_and_resched(void)
{
    printf("Testing: negative errno passthrough & need_resched scheduling...\n");

    uintptr_t args[6] = { 0 };
    const intptr_t rets[] = { 0, 1, 42, -EPERM, -ENOENT, -EFAULT, -EINVAL, -EPIPE };

    g_use_override_ret = 1;
    g_trigger_resched = 0;
    g_sched_calls = 0;
    g_cpu.need_resched = 0;

    for (size_t i = 0; i < sizeof(rets) / sizeof(rets[0]); i++)
    {
        g_override_ret_val = rets[i];
        const intptr_t rc = syscall_dispatch(SYS_OPEN, args);
        TEST_ASSERT_EQ(rc, rets[i], "dispatcher preserves exact return/errno value");
    }
    TEST_ASSERT_EQ(g_sched_calls, 0, "no schedule when need_resched stays 0");

    /* Handler sets need_resched = 1 -> dispatcher must invoke sched_schedule(). */
    g_trigger_resched = 1;
    g_override_ret_val = -EBUSY;
    const intptr_t rc = syscall_dispatch(SYS_YIELD, args);
    TEST_ASSERT_EQ(rc, -EBUSY, "return value preserved even when rescheduling");
    TEST_ASSERT_EQ(g_sched_calls, 1, "sched_schedule called once when need_resched set");
    TEST_ASSERT_EQ(g_cpu.need_resched, 0, "need_resched cleared by scheduler");

    g_use_override_ret = 0;
    g_trigger_resched = 0;
}

static void test_usercopy_and_arg_helpers(void)
{
    printf("Testing: real usercopy.c bounds/faults & internal.h arg validators...\n");

    memset(g_fake_user_mem, 0, sizeof(g_fake_user_mem));
    g_fake_ulimit = (uintptr_t)(g_fake_user_mem + sizeof(g_fake_user_mem));
    g_uaccess_depth = 0;
    g_uaccess_pairs = 0;
    g_uaccess_token_mismatch = 0;
    g_inject_raw_fault = 0;

    uint8_t kbuf[32];
    memset(kbuf, 0xCC, sizeof(kbuf));
    memcpy(g_fake_user_mem + 16, "hello-mupix", 12);

    /* Zero-length copies succeed without entering arch_user_access_begin. */
    TEST_ASSERT_EQ(copy_from_user(kbuf, NULL, 0), 0, "copy_from_user(n=0) == 0");
    TEST_ASSERT_EQ(copy_to_user(NULL, kbuf, 0), 0, "copy_to_user(n=0) == 0");
    TEST_ASSERT_EQ(g_uaccess_pairs, 0, "n=0 skips arch user access bracket");

    /* Valid copy_from_user & copy_to_user */
    TEST_ASSERT_EQ(copy_from_user(kbuf, g_fake_user_mem + 16, 12), 0,
                   "copy_from_user valid range");
    TEST_ASSERT(memcmp(kbuf, "hello-mupix", 12) == 0, "copy_from_user payload matches");

    TEST_ASSERT_EQ(copy_to_user(g_fake_user_mem + 64, "world-09b", 10), 0,
                   "copy_to_user valid range");
    TEST_ASSERT(memcmp(g_fake_user_mem + 64, "world-09b", 10) == 0,
                "copy_to_user payload matches");
    TEST_ASSERT_EQ(g_uaccess_depth, 0, "user access depth balanced after valid copies");
    TEST_ASSERT_EQ(g_uaccess_token_mismatch, 0, "user access tokens preserved");

    /* NULL / out-of-bounds rejection */
    TEST_ASSERT_EQ(copy_from_user(NULL, g_fake_user_mem, 4), -EFAULT,
                   "copy_from_user NULL dest -> -EFAULT");
    TEST_ASSERT_EQ(copy_from_user(kbuf, NULL, 4), -EFAULT,
                   "copy_from_user NULL src -> -EFAULT");
    TEST_ASSERT_EQ(copy_from_user(kbuf, g_fake_user_mem + 250, 16), -EFAULT,
                   "copy_from_user crossing ulimit -> -EFAULT");
    TEST_ASSERT_EQ(copy_to_user(g_fake_user_mem + 250, kbuf, 16), -EFAULT,
                   "copy_to_user crossing ulimit -> -EFAULT");

    /* Raw fault returns -EFAULT and still balances arch_user_access_end */
    g_inject_raw_fault = 1;
    TEST_ASSERT_EQ(copy_from_user(kbuf, g_fake_user_mem, 8), -EFAULT,
                   "copy_from_user raw fault -> -EFAULT");
    TEST_ASSERT_EQ(copy_to_user(g_fake_user_mem, kbuf, 8), -EFAULT,
                   "copy_to_user raw fault -> -EFAULT");
    TEST_ASSERT_EQ(g_uaccess_depth, 0, "user access balanced after fault");
    g_inject_raw_fault = 0;

    /* strncpy_from_user: normal, ENAMETOOLONG vs boundary EFAULT */
    char sbuf[16];
    TEST_ASSERT_EQ(strncpy_from_user(sbuf, (const char *)(g_fake_user_mem + 16), sizeof(sbuf)),
                   11, "strncpy_from_user returns string length");
    TEST_ASSERT(strcmp(sbuf, "hello-mupix") == 0, "strncpy_from_user content matches");
    TEST_ASSERT_EQ(strncpy_from_user(sbuf, (const char *)(g_fake_user_mem + 16), 5),
                   -ENAMETOOLONG, "strncpy_from_user hitting caller cap -> -ENAMETOOLONG");
    TEST_ASSERT_EQ(sbuf[4], '\0', "truncated string NUL-terminated");

    /* Fill tail of fake user memory with non-NUL bytes up to arch_user_limit() */
    memset(g_fake_user_mem + 250, 'X', 6);
    TEST_ASSERT_EQ(strncpy_from_user(sbuf, (const char *)(g_fake_user_mem + 250), 16),
                   -EFAULT, "strncpy_from_user hitting ulimit before NUL -> -EFAULT");
    TEST_ASSERT_EQ(strncpy_from_user(sbuf, (const char *)g_fake_ulimit, 16),
                   -EFAULT, "strncpy_from_user at/past ulimit -> -EFAULT");
    TEST_ASSERT_EQ(strncpy_from_user(sbuf, (const char *)g_fake_user_mem, 0),
                   -EFAULT, "strncpy_from_user n==0 -> -EFAULT");
    TEST_ASSERT_EQ(g_uaccess_depth, 0, "user access balanced after strncpy tests");

    /* internal.h argument validators */
    int fd = -1, i32 = 0;
    uint32_t u32 = 0;
    TEST_ASSERT_EQ(arg_to_fd(0, &fd), 0, "arg_to_fd(0) ok");
    TEST_ASSERT_EQ(fd, 0, "arg_to_fd(0) value");
    TEST_ASSERT_EQ(arg_to_fd(0x7FFFFFFFu, &fd), 0, "arg_to_fd(INT_MAX) ok");
    TEST_ASSERT_EQ(arg_to_fd(0x80000000u, &fd), -EBADF, "arg_to_fd(0x80000000) -> -EBADF");
    TEST_ASSERT_EQ(arg_to_fd((uintptr_t)-1, &fd), -EBADF, "arg_to_fd(-1) -> -EBADF");

    TEST_ASSERT_EQ(arg_to_i32((uintptr_t)-1, &i32), 0, "arg_to_i32(-1) ok");
    TEST_ASSERT_EQ(i32, -1, "arg_to_i32(-1) value");
    TEST_ASSERT_EQ(arg_to_u32(0xFFFFFFFFu, &u32), 0, "arg_to_u32(UINT32_MAX) ok");
    TEST_ASSERT_EQ(u32, 0xFFFFFFFFu, "arg_to_u32 value");
#if UINTPTR_MAX > 0xFFFFFFFFu
    TEST_ASSERT_EQ(arg_to_i32((uintptr_t)0x100000000ULL, &i32), -EINVAL,
                   "64-bit arg_to_i32 rejects > INT32_MAX");
    TEST_ASSERT_EQ(arg_to_u32((uintptr_t)0x100000000ULL, &u32), -EINVAL,
                   "64-bit arg_to_u32 rejects > UINT32_MAX");
#endif
}

int main(void)
{
    printf("=== MUPIX 0.9-B Syscall Dispatch & Usercopy Regression Tests ===\n");
    test_full_table_bijection();
    test_invalid_and_oob_syscalls();
    test_return_values_and_resched();
    test_usercopy_and_arg_helpers();

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
