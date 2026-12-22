// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stddef.h>
#include <stdint.h>

#include <arch/percpu.h>

#include <kernel/console.h>
#include <kernel/errno.h>
#include <kernel/probe.h>
#include <kernel/sched.h>
#include <kernel/syscall.h>
#include <kernel/task.h>

#include "internal.h"

/*
 * Architecture-independent syscall table and dispatcher.
 *
 * Every slot is explicitly indexed by its ABI constant from <kernel/syscall.h>
 * so moving or splitting handler files cannot shift a syscall number.
 * Slots 0, 70..75, 82 and 85..87 are intentionally unbound.
 */
static const syscall_fn_t syscall_table[] = {
    [SYS_INVALID]            = NULL,                   // 0  - invalid
    [SYS_PRINT]              = sys_print,              // 1  - print string
    [SYS_CLEAR]              = sys_clear,              // 2  - clear screen
    [SYS_YIELD]              = sys_yield,              // 3  - yield CPU
    [SYS_FORK]               = sys_fork,               // 4  - fork process
    [SYS_EXIT]               = sys_exit,               // 5  - exit process
    [SYS_EXECVE]             = sys_execve,             // 6  - exec new program
    [SYS_GETPID]             = sys_getpid,             // 7  - get process ID
    [SYS_SLEEP]              = sys_sleep,              // 8  - sleep for ticks
    [SYS_REBOOT]             = sys_reboot,             // 9  - reboot system
    [SYS_WAIT]               = sys_wait,               // 10 - wait for child process
    [SYS_READ]               = sys_read,               // 11 - read userspace
    [SYS_DMESG]              = sys_dmesg,              // 12 - read kernel log ring buffer
    [SYS_OPEN]               = sys_open,               // 13 - open file
    [SYS_READFD]             = sys_readfd,             // 14 - read file descriptor
    [SYS_WRITEFD]            = sys_writefd,            // 15 - write file descriptor
    [SYS_CLOSEFD]            = sys_closefd,            // 16 - close file descriptor
    [17]                     = NULL,                   // 17 - retired in ABI 0.24 (sys_query)
    [18]                     = NULL,                   // 18 - retired in ABI 0.24 (sys_query)
    [SYS_READDIR]            = sys_readdir,            // 19 - read a directory entry
    [SYS_STAT]               = sys_stat,               // 20 - stat a path
    [SYS_UNLINK]             = sys_unlink,             // 21 - remove a file
    [SYS_MKDIR]              = sys_mkdir,              // 22 - create a directory
    [SYS_GETUID]             = sys_getuid,             // 23 - effective user id
    [SYS_GETGID]             = sys_getgid,             // 24 - effective group id
    [SYS_SETUID]             = sys_setuid,             // 25 - set effective user id
    [SYS_SETGID]             = sys_setgid,             // 26 - set effective group id
    [SYS_SHUTDOWN]           = sys_shutdown,           // 27 - power off
    [SYS_ENDPOINT_CREATE]    = sys_endpoint_create,    // 28 - create an IPC endpoint
    [SYS_SEND]               = sys_send,               // 29 - send four words + a capability
    [SYS_RECV]               = sys_recv,               // 30 - receive four words + a capability
    [SYS_CALL]               = sys_call,               // 31 - send four words and wait for a reply
    [SYS_REPLY]              = sys_reply,              // 32 - reply to the pending call
    [SYS_SHM_CREATE]         = sys_shm_create,         // 33 - create a shared-memory object
    [SYS_SHM_MAP]            = sys_shm_map,            // 34 - map a shared-memory object
    [SYS_SHM_UNMAP]          = sys_shm_unmap,          // 35 - unmap a shared-memory object
    [SYS_RESTRICT]           = sys_restrict,           // 36 - derive a handle with fewer rights
    [SYS_GETRANDOM]          = sys_getrandom,          // 37 - fill a buffer from the kernel CSPRNG
    [SYS_BRK]                = sys_brk,                // 38 - query/move the program break
    [SYS_MMAP]               = sys_mmap,               // 39 - anonymous private mapping
    [SYS_MUNMAP]             = sys_munmap,             // 40 - remove a mapping
    [SYS_MPROTECT]           = sys_mprotect,           // 41 - change mapping protection
    [SYS_LSEEK]              = sys_lseek,              // 42 - set the file offset
    [SYS_FSTAT]              = sys_fstat,              // 43 - stat an open descriptor
    [SYS_DUP]                = sys_dup,                // 44 - duplicate a descriptor
    [SYS_DUP2]               = sys_dup2,               // 45 - duplicate onto a given descriptor
    [SYS_DUP3]               = sys_dup3,               // 46 - dup2 with flags (O_CLOEXEC)
    [SYS_PIPE2]              = sys_pipe2,              // 47 - create a pipe
    [SYS_GETDENTS64]         = sys_getdents64,         // 48 - read directory entries as dirent64
    [SYS_FCNTL]              = sys_fcntl,              // 49 - descriptor control
    [SYS_CHDIR]              = sys_chdir,              // 50 - change working directory
    [SYS_GETCWD]             = sys_getcwd,             // 51 - read working directory
    [SYS_FCHDIR]             = sys_fchdir,             // 52 - change working directory from an fd (unsupported)
    [SYS_OPENAT]             = sys_openat,             // 53 - open with an explicit directory fd (AT_FDCWD)
    [SYS_UNAME]              = sys_uname,              // 54 - system identification
    [SYS_DISPLAY_INFO]       = sys_display_info,       // 55 - framebuffer geometry behind a display fd
    [SYS_DISPLAY_MAP]        = sys_display_map,        // 56 - map the framebuffer frames into the caller
    [SYS_DISPLAY_FLUSH]      = sys_display_flush,      // 57 - push a damaged rectangle to the display
    [SYS_DISPLAY_READ_INPUT] = sys_display_read_input, // 58 - blocking console input via the display fd
    [SYS_CLONE]              = sys_clone,              // 59 - create a thread or a child process
    [SYS_GETTID]             = sys_gettid,             // 60 - current thread id
    [SYS_EXIT_GROUP]         = sys_exit_group,         // 61 - terminate every thread of the process
    [SYS_GETCPU]             = sys_getcpu,             // 62 - index of the CPU executing the caller
    [SYS_FUTEX]              = sys_futex,              // 63 - wait on / wake a user-space lock word
    [SYS_SET_TID_ADDRESS]    = sys_set_tid_address,    // 64 - record the tid word cleared at thread exit
    [SYS_CLOCK_GETTIME]      = sys_clock_gettime,      // 65 - read a clock
    [SYS_CLOCK_GETRES]       = sys_clock_getres,       // 66 - clock resolution
    [SYS_GETTIMEOFDAY]       = sys_gettimeofday,       // 67 - wall clock as timeval
    [SYS_NANOSLEEP]          = sys_nanosleep,          // 68 - sleep for a timespec
    [SYS_CLOCK_NANOSLEEP]    = sys_clock_nanosleep,    // 69 - sleep relative/absolute on a clock
    [70]                     = NULL,                   // 70 - retired in 0.9-D (userspace netsrv)
    [71]                     = NULL,                   // 71 - retired in 0.9-D (userspace netsrv)
    [72]                     = NULL,                   // 72 - retired in 0.9-D (userspace netsrv)
    [73]                     = NULL,                   // 73 - retired in 0.9-D (userspace netsrv)
    [74]                     = NULL,                   // 74 - retired in 0.9-D (userspace netsrv)
    [75]                     = NULL,                   // 75 - retired in 0.9-D (userspace netsrv)
    [SYS_MMIO_MAP]           = sys_mmio_map,           // 76 - map a device MMIO window into the caller
    [SYS_IO_IN]              = sys_io_in,              // 77 - read a device I/O port
    [SYS_IO_OUT]             = sys_io_out,             // 78 - write a device I/O port
    [SYS_DMA_CREATE]         = sys_dma_create,         // 79 - allocate a DMA-capable buffer
    [SYS_DMA_PHYS]           = sys_dma_phys,           // 80 - physical address of a DMA buffer
    [SYS_DEVICE_OPEN]        = sys_device_open,        // 81 - open a /devices capability by name
    [82]                     = NULL,                   // 82 - reserved
    [SYS_KILL]               = sys_kill,               // 83 - signal a process
    [84]                     = NULL,                   // 84 - retired in ABI 0.24 (sys_query)
    /* 85..87 retired: userspace discovery over IPC v2. */
    [SYS_SET_THREAD_AREA]    = sys_set_thread_area,    // 88 - install a TLS descriptor (i386 LDT)
    [SYS_GET_THREAD_AREA]    = sys_get_thread_area,    // 89 - read a TLS descriptor back
    [SYS_SHM_SIZE]           = sys_shm_size,           // 90 - query byte size of a shm or DMA capability
    [SYS_IPC_SEND_V2]        = sys_ipc_send_v2,        // 91 - IPC v2 one-way send with capability & deadline
    [SYS_IPC_RECV_V2]        = sys_ipc_recv_v2,        // 92 - IPC v2 receive with deadline (requires RECV)
    [SYS_IPC_CALL_V2]        = sys_ipc_call_v2,        // 93 - IPC v2 call/reply with capability & deadline
    [SYS_IPC_REPLY_V2]       = sys_ipc_reply_v2,       // 94 - IPC v2 reply to pending call
    [SYS_IPC_CANCEL]         = sys_ipc_cancel,         // 95 - cancel an active IPC v2 wait on a thread
    [SYS_WAITPID]            = sys_waitpid,            // 96 - reap a child process (supports WNOHANG)
    [SYS_DEVICE_LIST]        = sys_device_list,        // 97 - snapshot active devices + event sequence
    [SYS_DEVICE_CLAIM]       = sys_device_claim,       // 98 - atomically claim exclusive device ownership
    [SYS_DEVICE_RELEASE]     = sys_device_release,     // 99 - release device ownership & revoke MMIO
    [SYS_DEVICE_POLL_EVENT]  = sys_device_poll_event,  // 100 - read next device hotplug/ownership event
    [SYS_DEVICE_IRQ_WAIT]    = sys_device_irq_wait,    // 101 - wait/poll for device interrupts
    [SYS_DEVICE_IRQ_ACK]     = sys_device_irq_ack,     // 102 - acknowledge & unmask device IRQ delivery
    [SYS_DEVICE_DMA_ALLOC]   = sys_device_dma_alloc,   // 103 - allocate device-scoped DMA buffer
    [SYS_DEVICE_DMA_QUIESCE] = sys_device_dma_quiesce, // 104 - mark device DMA engine stopped
    [SYS_DEVICE_MMIO_UNMAP]  = sys_device_mmio_unmap,  // 105 - unmap device MMIO window (SMP TLB shootdown)
    [SYS_DEVICE_INFO]        = sys_device_info,        // 106 - query device descriptor & resource ranges
    [SYS_INPUT_READ]         = sys_input_read,         // 107 - read unified input events (PS/2, virtio, USB)
    [SYS_DEVICE_PCI_READ]    = sys_device_pci_read,    // 108 - scoped PCI config read for claimed device
    [SYS_PROBE]             = sys_probe,              // 109 - probe-point registry control
    [SYS_SIGACTION]         = sys_sigaction,          // 110 - install/read a signal disposition
    [SYS_SIGPROCMASK]       = sys_sigprocmask,        // 111 - change the thread signal mask
    [SYS_SIGRETURN]         = sys_sigreturn,          // 112 - return from a signal handler
    [SYS_SETPGID]           = sys_setpgid,            // 113 - setpgid(2)
    [SYS_GETPGID]           = sys_getpgid,            // 114 - getpgid(2)
    [SYS_GETEUID]           = sys_geteuid,            // 115 - effective uid
    [SYS_GETEGID]           = sys_getegid,            // 116 - effective gid
    [SYS_GETGROUPS]         = sys_getgroups,          // 117 - groups
    [SYS_SETEUID]           = sys_seteuid,            // 118 - set euid
    [SYS_SETEGID]           = sys_setegid,            // 119 - set egid
    [SYS_SETGROUPS]         = sys_setgroups,          // 120 - set groups
    [SYS_GETCRED]           = sys_getcred,            // 121 - cred snapshot
    [SYS_CHMOD]             = sys_chmod,              // 122 - chmod(2)
    [SYS_FCHMOD]            = sys_fchmod,             // 123 - fchmod
    [SYS_CHOWN]             = sys_chown,              // 124 - chown(2)
    [SYS_FCHOWN]            = sys_fchown,             // 125 - fchown
    [SYS_ACL_GET]           = sys_acl_get,            // 126 - read ACL
    [SYS_ACL_SET]           = sys_acl_set,            // 127 - set ACL
    [SYS_ACL_DELETE]        = sys_acl_delete,         // 128 - drop ACL
    [SYS_CAP_DROP]          = sys_cap_drop,           // 129 - drop caps
    [SYS_CAP_SET_INHERITABLE] = sys_cap_set_inheritable, // 130 - set I
    [SYS_TOKEN_CREATE]      = sys_token_create,        // 131 - mint a credential token
    [SYS_TOKEN_APPLY]       = sys_token_apply,         // 132 - apply a credential token
    [SYS_IPC_PEER_CRED]     = sys_ipc_peer_cred,       // 133 - sender cred snapshot of a message
    [SYS_DEVICE_SET_SECURITY] = sys_device_set_security, // 134 - device policy (owner/mode)
    [SYS_MOUNT]             = sys_mount,               // 135 - mount a filesystem, bind or userfs
    [SYS_UMOUNT]            = sys_umount,              // 136 - unmount (MNT_DETACH supported)
    [SYS_ROOT_SWITCH]       = sys_root_switch,         // 137 - re-root the caller and the namespace
    [SYS_QUERY]             = sys_query_class,               // 138 - information classes
    [SYS_RENAME]            = sys_rename,                    // 139 - kernel VFS rename
    [SYS_DEV_REGISTER]      = sys_dev_register,              // 140 - publish a /dev node
    [SYS_DEV_UNREGISTER]    = sys_dev_unregister,            // 141 - retire a /dev node
};

#define NUM_SYSCALLS (sizeof(syscall_table) / sizeof(syscall_table[0]))

_Static_assert(NUM_SYSCALLS == 142, "syscall_table must contain 142 slots (0..141)");

/**
 * syscall_dispatch - Main syscall entry point (arch independent)
 * @number: syscall number
 * @args:   six machine-word arguments
 */
intptr_t syscall_dispatch(uint32_t number, uintptr_t args[6])
{
    // Validate syscall number
    if (number >= NUM_SYSCALLS || syscall_table[number] == NULL)
    {
        probe_emit(PROBE_SYSCALL_UNKNOWN, (uintptr_t)number);
        console_puts("[ERROR] Unknown syscall: ");
        console_put_hex((uintptr_t)number);
        console_puts(" called from process ");

        const task_t *current = task_get_current();
        if (current)
            console_put_hex((uintptr_t)current->pid);

        console_putc('\n');
        return -ENOSYS;
    }

    const intptr_t result = syscall_table[number](args[0], args[1], args[2],
                                                  args[3], args[4], args[5]);
    /* Safe point for a time slice that expired inside the kernel. */
    if (this_cpu()->need_resched)
        sched_schedule();
    return result;
}
