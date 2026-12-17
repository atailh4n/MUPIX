/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef SCHED_H
#define SCHED_H

#include <stdint.h>
#include <kernel/types.h>
#include <kernel/fd.h>
#include <kernel/process.h>
#include <kernel/vfs.h>

/*
 * The saved register set is architecture-specific (arch/idt.h on i386);
 * the scheduler only ever stores a pointer to it, so a forward
 * declaration keeps this generic header arch-independent.
 */
struct regs;
struct object_header;
struct vma;

/**
 * Scheduler Subsystem - Round Robin Task Scheduling
 *
 * Manages task execution, preemption, and the ready queue.
 */

typedef enum
{
    TASK_RUNNING,
    TASK_READY,
    TASK_BLOCKED,
    TASK_ZOMBIE
} task_state_t;

/* Per-process handle table lives in object.h; the scheduler only owns the
 * pointer so it does not depend on the object manager's layout. */
struct object_handle_table;

/*
 * Wait queue: a FIFO of blocked tasks (kernel/include/kernel/sched.h).
 *
 * LOCKING: the list itself (head/tail and every task's wait_next) is
 * protected by sched_state_lock, exactly like the run and sleep lists.
 * A subsystem that owns a wait queue (the endpoint in kernel/ipc/ipc.c)
 * additionally serializes "check the queue and act" with its own lock,
 * giving the order
 *
 *     endpoint lock -> sched_state_lock
 *
 * The reverse is never taken: no scheduler code acquires an endpoint
 * lock.  A task is linked into at most one wait queue at a time.
 */
struct wait_queue;
typedef struct wait_queue
{
    struct sched_task *head;
    struct sched_task *tail;
} wait_queue_t;

#define WAIT_QUEUE_INIT { NULL, NULL }

/*
 * Kernel stack size for one task (16 KiB).
 *
 * With in-place VFS path normalization and cached FAT32 sector buffers,
 * worst-case syscall stack depth stays under ~3 KiB, leaving 5x headroom
 * while halving per-thread kernel heap footprint.
 */
#define TASK_KERNEL_STACK_SIZE (4 * 4096)

/*
 * Per-task floating-point save area (FPU context switching).
 *
 * The area is deliberately architecture-neutral: a byte buffer plus a
 * validity flag.  Each architecture interprets the bytes itself:
 *
 *   - i386:    a 512-byte FXSAVE image (x87 + SSE + MXCSR).  FXSAVE and
 *              FXRSTOR require the buffer to be 16-byte aligned, and
 *              kmalloc only guarantees 4, so the pointer is aligned at
 *              run time by fpu_state_data() inside the padded raw buffer.
 *   - riscv64: struct fpu_frame (arch/trap.h): 32 x uint64_t F registers
 *              followed by the 32-bit fcsr.
 *
 * The area is inline in the task descriptor rather than a separate
 * allocation: every task needs one, it is freed with the descriptor at
 * reap, and there is no allocation failure path on fork.  The cost is
 * 512 + 16 + 1 bytes per descriptor.
 */
#define FPU_STATE_SIZE  512
#define FPU_STATE_ALIGN 16

typedef struct fpu_state
{
    uint8_t raw[FPU_STATE_SIZE + FPU_STATE_ALIGN];
    uint8_t valid;
} fpu_state_t;

/* Aligned start of the save area (never NULL, always 16-byte aligned). */
static inline void *fpu_state_data(const fpu_state_t *s)
{
    const uintptr_t p = (uintptr_t)s->raw;

    return (void *)((p + (FPU_STATE_ALIGN - 1)) & ~(uintptr_t)(FPU_STATE_ALIGN - 1));
}

/* Copy a saved FPU context (fork inheritance; never copies the padding). */
static inline void fpu_state_copy(fpu_state_t *dst, const fpu_state_t *src)
{
    uint8_t *d = (uint8_t *)fpu_state_data(dst);
    const uint8_t *s = (const uint8_t *)fpu_state_data(src);

    for (size_t i = 0; i < FPU_STATE_SIZE; i++)
        d[i] = s[i];
    dst->valid = src->valid;
}

/* exec resets the FP environment: the new image starts fresh. */
static inline void fpu_state_reset(fpu_state_t *s)
{
    s->valid = 0;
}

/**
 * sched_task_t - Thread Descriptor for the scheduler
 *
 * One executing thread.  The shared state of its address space lives in
 * struct process (kernel/include/kernel/process.h), reached through
 * @proc: a thread owns the CPU state only (tid, kernel stack, saved user
 * registers, FPU area, scheduling links).
 */
typedef struct sched_task
{
    uint32_t pid;              /* tid: unique per thread */
    task_state_t state;
    uint8_t priority;
    uint8_t time_slice;
    uint32_t run_time;

    /* The address space and shared resources this thread belongs to. */
    process_t *proc;

    void (*entry)(void); // Task entry point
    /*
     * Opaque saved user context.  On i386 it is a struct regs
     * (arch/idt.h); on riscv64 it is a struct trap_frame
     * (arch/riscv64/include/arch/trap.h).  Only the owning arch reads it.
     */
    struct regs *user_regs;
    /*
     * Saved floating-point context of this thread (see fpu_state_t above).
     * Kernel-only tasks never touch FP, so their area stays invalid.
     * fork/clone copy the parent's area, exec resets it, reap frees it
     * with the descriptor.  FPU state is per THREAD, not per process.
     */
    fpu_state_t fpu;
    /*
     * Stack pointers are uintptr_t, not uint32_t: a kernel stack on
     * riscv64 lives above 4 GiB in the direct map, and truncating it
     * would make the first context switch jump to garbage.  On i386
     * uintptr_t is 32 bits, so the layout and code generation there are
     * unchanged.
     */
    uintptr_t esp;        // Saved stack pointer (context)
    uintptr_t stack_base; // Base address of the task's stack
    uintptr_t kernel_stack_top;

    /*
     * clone(2) bookkeeping: the user pointer written with the child's tid
     * on first run (CLONE_CHILD_SETTID) and cleared to 0 at thread exit
     * or exec (CLONE_CHILD_CLEARTID, set_tid_address).  The clear also
     * wakes futex waiters on the word (kernel/ipc/futex.c), which is what
     * makes pthread_join work.
     */
    int *set_child_tid;
    int *clear_child_tid;

    /*
     * Set by exit_group() on the other threads: the next trap return or
     * timer tick makes them exit cooperatively (never in the middle of a
     * locked kernel section).  @detached marks a thread whose process
     * reference was already dropped by a forced retirement.
     */
    uint8_t exit_requested;

    uint32_t wake_tick;

#if defined(__i386__)
    /*
     * %gs TLS selector for this THREAD (an LDT selector, 0 = none: the
     * user data selector is loaded instead).  The descriptors live in the
     * process's LDT; threads of one process each use a TLS slot, and this
     * thread holds one reference on the slot its selector names.
     */
    uint16_t tls_selector;
#elif defined(__x86_64__)
    /* Per-thread user FS base (IA32_FS_BASE MSR, 0xC0000100) for TLS. */
    uint64_t fs_base;
#endif

    struct sched_task *next;      /* run-queue link */

    /*
     * SMP ownership.  0 means the task is not executing on any CPU; a
     * non-zero value is (cpu index + 1).  A task is on exactly one CPU at
     * a time, and it is NEVER placed on a run queue while on_cpu != 0.
     * The reaper waits for on_cpu == 0 before destroying the address
     * space: at that point the finishing switch has already changed CR3.
     */
    volatile uint32_t on_cpu;

    struct sched_task *all_next;   /* global task list (ps, wait) */
    struct sched_task *sleep_next; /* global sleep list */

    /* ---- wait queues / synchronous IPC (kernel/ipc/ipc.c) ---- */
    struct sched_task *wait_next;  /* wait-queue link */
    struct wait_queue *wait_queue; /* queue we are blocked on, or NULL */
    uintptr_t ipc_msg[4];           /* staged/delivered message words */
    uint32_t ipc_status;           /* 0 = delivered, negative = error */
    uintptr_t *ipc_user_buf;        /* receiver's user buffer (validated) */

    /*
     * Futex bookkeeping while blocked on a futex bucket (kernel/ipc/
     * futex.c): the bitset the waiter matches, and the timeout list link.
     * @wake_tick is the deadline; it is shared with the sleep list because
     * a task is never on both at once.  @timeout_armed is cleared as soon
     * as the task leaves the wait queue, so the tick can never wake it
     * twice.
     */
    uint32_t wait_bitset;
    uintptr_t wait_key;           /* futex physical key this waiter matches */
    struct sched_task *timeout_next;
    uint8_t timeout_armed;

    /*
     * Call/reply state (IPC-2).
     *
     * ipc_reply_to is the caller this task owes a reply to; it is set when
     * we receive a call and cleared by reply() (or by our exit).  While it
     * is set, recv() refuses to take another message so the caller cannot
     * be lost.  ipc_reply_object is the endpoint kept referenced for the
     * duration, so the endpoint (and the reply queue the caller sits on)
     * cannot be freed under us.
     */
    struct sched_task *ipc_reply_to;
    uint32_t ipc_reply_tid;
    struct object_header *ipc_reply_object;

    /*
     * Capability transfer (send/recv).  ipc_cap is the sender's handle to
     * transfer ((uintptr_t)-1 = none) staged with the message; ipc_cap_out
     * is the receiver's user int*; ipc_cap_handle is the handle installed
     * in the receiver's table at handoff (-1 = none).
     */
    uintptr_t ipc_cap;
    int *ipc_cap_out;
    int ipc_cap_handle;
    uint8_t ipc_call;              /* staged message is a call awaiting reply */
} sched_task_t;

/**
 * sched_init - Initialize the scheduler
 *
 * Creates the initial kernel task descriptor and sets up the circular
 * ready queue.
 */
void sched_init(void);

/**
 * sched_schedule - Pick and switch to the next ready task
 *
 * Implements a simple round-robin policy. If the current task is
 * still running, it's moved to READY. The next task in the queue
 * is selected and its context is restored.
 */
void sched_schedule(void);

/**
 * sched_add_task - Add a new task to the ready queue
 * @task: Pointer to the initialized task descriptor
 */
void sched_add_task(sched_task_t *task);

/**
 * sched_tick - Handle timer interrupt for preemption
 * @from_user: non-zero when the timer interrupted user mode (safe for
 *             immediate exit_requested termination without abandoning locks)
 *
 * Called by the timer IRQ handler. Decrements the time slice
 * of the currently running task. If the slice expires, it
 * triggers a reschedule.
 */
void sched_tick(int from_user);

/**
 * sched_get_current - Get the currently running task
 * @return: Pointer to the current task's descriptor
 */
sched_task_t *sched_get_current(void);

/*
 * Simplified POSIX setuid/setgid rules (there is no real/effective split
 * yet, so only the effective id exists).  There is no capability model,
 * so BOTH operations are gated on the effective uid being 0, exactly like
 * POSIX gating setgid on euid 0 (CAP_SETGID) rather than on the current
 * gid:
 *
 *   - a task whose uid is 0 (root) may set any uid or gid;
 *   - any other task may only re-set its own current value (a no-op),
 *     which also means a task that dropped from 0 can never regain 0;
 *   - anything else is refused.
 *
 * Because the gate is the uid, a task dropping privileges must call
 * setgid() FIRST and setuid() last; after setuid() every setgid() except
 * the no-op is refused (a task must not be able to widen its gid after
 * losing root).
 *
 * Returns 0 on success and -1 on refusal.  The syscall layer and the
 * host tests use these same helpers, so the rule lives in one place.
 */
static inline int sched_task_setuid(sched_task_t *task, uint32_t uid)
{
    if (!task || !task->proc)
        return -1;
    if (task->proc->uid == 0)
    {
        task->proc->uid = uid;
        return 0;
    }
    return (uid == task->proc->uid) ? 0 : -1;
}

static inline int sched_task_setgid(sched_task_t *task, uint32_t gid)
{
    if (!task || !task->proc)
        return -1;
    if (task->proc->uid == 0)
    {
        task->proc->gid = gid;
        return 0;
    }
    return (gid == task->proc->gid) ? 0 : -1;
}

/**
 * sched_exit - Terminate the current task
 * @status: Exit status code
 *
 * Marks the task as ZOMBIE and removes it from the scheduling
 * rotation.
 */
void sched_exit(int status);

/*
 * sched_exit_group - Terminate every thread of the current process
 *
 * Marks the process for group exit, retires the threads that are not
 * running and asks the running ones to exit at their next trap return or
 * timer tick, then exits the caller.  The process's waitable status is
 * @status.  Never returns.
 */
void sched_exit_group(int status);

/*
 * sched_de_thread - Retire every other thread before exec
 *
 * exec() replaces the whole process.  Returns once the other threads are
 * off their CPUs and marked zombie; the leader zombie (if any) stays as
 * the process identity until the process is reaped.
 */
void sched_de_thread(sched_task_t *cur);

/**
 * sched_alloc_pid - Allocate a new unique PID
 * @return: Next available PID
 */
int sched_wait_child(int *status);
void sched_sleep(uint32_t ticks);
uint64_t sched_get_ticks(void);
uint32_t sched_alloc_pid(void);
void sched_dump(void);

/*
 * Process introspection and signaling primitives (syscalls 83/84).
 *
 * These are the kernel half of the process server (user/procsrv): the
 * server owns the policy, the kernel owns the task list and the
 * exit_requested/run-queue mechanics that only it can touch safely.
 */

/*
 * One row of the proc_list snapshot: one THREAD, like ps.
 *
 *   pid    thread-group id of the thread's process (the "process id")
 *   tid    the thread's own id (== pid for the leader)
 *   uid    effective uid owning the process
 *   state  task_state_t as a number (0 RUNNING, 1 READY, 2 BLOCKED,
 *          3 ZOMBIE; see the enum above)
 *   comm   executable basename, shared by every thread of the process,
 *          NUL-terminated
 *
 * The layout is ABI: libc/include/proc_ipc.h mirrors it for userland (the
 * process-server test compares rows from both sides).  It is 32 bytes on
 * both architectures.
 */
typedef struct mupix_proc_info
{
    int pid;
    int tid;
    uint32_t uid;
    uint32_t state;
    char comm[PROCESS_COMM_LEN];
} mupix_proc_info_t;

/* Largest snapshot a proc_list call can return (the server's page holds
 * exactly this many entries). */
#define PROC_LIST_MAX 128

/*
 * sched_snapshot_procs - Copy up to @max thread rows into @out
 *
 * Runs under the scheduler lock, so the snapshot is consistent: no task
 * can be added, reaped or change state while it is taken.  Returns the
 * number of rows written (the task list length capped at @max).
 */
int sched_snapshot_procs(mupix_proc_info_t *out, int max);

/*
 * sched_kill_process - Signal process @pid (syscall 83's primitive)
 *
 * sig 0 checks existence and permission only.  sig 9/15 terminate the
 * whole process: every thread is asked to exit (exit_requested) and woken,
 * and the process's waitable status becomes 128+sig.  Other signals are
 * -EINVAL.
 *
 * Permission: the caller's uid must equal the target process's uid, or the
 * caller must be root.  PID 1 and the first user process (init) are always
 * -EPERM, and pid <= 0 (the POSIX process-group forms, which do not exist
 * here) is -ESRCH.
 */
int sched_kill_process(int pid, int sig);

/*
 * init_pid - PID of the first user process (init).
 *
 * arch_start_init() records it (sched_set_init_pid) when it spawns init,
 * so later code can tell init apart from the shell and the short-lived
 * children every command forks.  Returns 0 before init exists.
 */
uint32_t init_pid(void);
void sched_set_init_pid(uint32_t pid);

/*
 * Wait-queue / blocking primitives.
 *
 * A caller that owns a condition lock (the endpoint lock in IPC) uses the
 * split form:
 *
 *     lock(condition);
 *     ... check the condition; if it cannot be satisfied:
 *     sched_block_prepare(&wq);   // state = BLOCKED, append to wq
 *     unlock(condition);          // never switch while holding it
 *     status = sched_block_finish(); // sched_schedule(), then ipc_status
 *
 * sched_block_on() is the same thing for a caller with no outer lock.
 */
void sched_block_prepare(wait_queue_t *wq);
int sched_block_finish(void);
int sched_block_on(wait_queue_t *wq);

/*
 * sched_block_timeout - Block on @wq with a deadline (@ticks from now)
 *
 * Same contract as sched_block_prepare(), plus a timeout: the task is
 * linked into @wq AND into the scheduler's timeout list at once, under
 * sched_state_lock.  The tick handler wakes it with -ETIMEDOUT when the
 * deadline passes, removing it from @wq; a normal waker removes it from
 * the timeout list.  Whoever takes the task off @wq first wins, so it can
 * never be woken twice.  The caller still calls sched_block_finish().
 */
void sched_block_timeout(wait_queue_t *wq, uint32_t ticks);

/*
 * sched_wq_wake_matching - Wake up to @max tasks matching @key and @bitset
 *
 * Walks @wq and wakes the first @max blocked tasks with
 * (@t->wait_key == @key or @key == 0) and (@t->wait_bitset & @bitset) != 0,
 * setting each one's wake status to @status.  Matching tasks are removed
 * from @wq (and from any timeout list).  Returns how many were woken.
 * Used by the futex wake operations; the caller holds the lock that
 * serializes @wq (the futex bucket lock).
 */
int sched_wq_wake_matching(wait_queue_t *wq, uintptr_t key, uint32_t bitset,
                          int max, int status);

/*
 * sched_wq_requeue - Move up to @max waiters from @from to @to
 *
 * Moves the tasks whose wait key is @key (0 = any) and re-keys them to
 * @new_key.  Used by FUTEX_REQUEUE: the tasks stay blocked and, importantly,
 * keep any armed timeout (the tick's timeout entry follows the task to its
 * new queue).  Returns how many were moved.  The caller holds the lock(s)
 * that serialize both queues.
 */
int sched_wq_requeue(wait_queue_t *from, wait_queue_t *to, uintptr_t key,
                     uintptr_t new_key, int max);

/*
 * sched_wq_pop - Remove and return the first task of @wq (NULL if empty)
 *
 * The caller must already hold the lock that serializes access to @wq
 * (for IPC: the endpoint lock).  Clears the task's wait_queue pointer.
 */
sched_task_t *sched_wq_pop(wait_queue_t *wq);

/*
 * sched_wake - Wake @t with @status
 *
 * Sets @t->ipc_status, moves a BLOCKED task to READY and enqueues it when
 * it is no longer on a CPU.  A task still on a CPU is enqueued by its
 * finisher after the context switch, never twice.  The caller must have
 * removed @t from its wait queue first (sched_wq_pop).
 */
void sched_wake(sched_task_t *t, int status);

/*
 * sched_wq_append - Append an already-blocked task to @wq
 *
 * Used when a task is handed off to a queue it did not block on itself
 * (a caller moved from the sender queue to the reply queue).  The caller
 * must hold the lock that serializes @wq (the endpoint lock).
 */
void sched_wq_append(wait_queue_t *wq, sched_task_t *t);

/*
 * sched_wq_remove_wake - Remove @t from @wq and wake it with @status
 *
 * Atomic with respect to other wait-queue users: if @t is no longer on
 * @wq (somebody else already took it) nothing happens and -1 is returned,
 * so a task is never woken twice.  Returns 0 when it removed and woke @t.
 */
int sched_wq_remove_wake(wait_queue_t *wq, sched_task_t *t, int status);

/*
 * sched_wq_reply_wake - Verify @target is live on @wq, deliver reply, wake
 *
 * Walks @wq under sched_state_lock without dereferencing @target until a
 * live queue node matches both @target and @target_tid.  If @words is
 * non-NULL, copies the four reply words into @target->ipc_msg before
 * waking it.  Safe even if @target exited and was reaped before reply().
 */
int sched_wq_reply_wake(wait_queue_t *wq, sched_task_t *target,
                        uint32_t target_tid, const uintptr_t words[4],
                        int status);

/*
 * sched_wq_abort - Remove @t from whatever queue it is on and wake with @status
 *
 * For a task that is exiting while another task waits on it (the caller of
 * a pending call).  Returns 0 if @t was blocked and woken, -1 otherwise.
 */
int sched_wq_abort(sched_task_t *t, int status);

/*
 * sched_finish_switch - Complete the switch that brought this task in
 *
 * Called immediately after the context switch (or at the start of a new
 * task) on the CPU now running: it clears the outgoing task's on_cpu and
 * re-queues it if it is still READY.  Enqueueing after the switch is what
 * makes it impossible for another CPU to run a task that is still
 * executing on this one.
 */
void sched_finish_switch(void);

/*
 * sched_ap_start - Enter this AP's idle task and scheduler loop
 *
 * Called from ap_entry() once the AP's LAPIC timer is running.  Never
 * returns.
 */
void sched_ap_start(void);

/* sched_cpu_prepare - Create @c's idle task before the AP is started. */
struct cpu;
void sched_cpu_prepare(struct cpu *c);

#endif
