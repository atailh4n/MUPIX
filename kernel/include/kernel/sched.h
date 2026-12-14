#ifndef SCHED_H
#define SCHED_H

#include <stdint.h>
#include <kernel/types.h>
#include <kernel/fd.h>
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
 * Kernel stack size for one task.
 *
 * Not one page: a syscall can descend through the fd layer into the VFS
 * and then into FAT32, whose vol_read() keeps a 4 KiB bounce buffer on
 * the stack.  The deepest path is a FAT32 VFS lookup: vfs_lookup() alone
 * needs ~10 KiB (the VFS_MAX_DEPTH component array plus two path
 * buffers), and below it fat32_vfs_lookup -> dir_scan -> vol_read adds
 * another ~5 KiB.  With the syscall frame that exceeds four pages (16
 * KiB) -- measured by a cat/stat of a FAT32 file faulting at 16 KiB and
 * succeeding at 32 KiB.  Eight pages leave headroom for that chain.
 */
#define TASK_KERNEL_STACK_SIZE (8 * 4096)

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
 * sched_task_t - Task Descriptor for the scheduler
 *
 * Contains the minimal state needed by the scheduler to manage a task.
 */
typedef struct sched_task
{
    uint32_t pid;
    task_state_t state;
    uint8_t priority;
    uint8_t time_slice;
    uint32_t run_time;

    void (*entry)(void); // Task entry point
    /*
     * Opaque saved user context.  On i386 it is a struct regs
     * (arch/idt.h); on riscv64 it is a struct trap_frame
     * (arch/riscv64/include/arch/trap.h).  Only the owning arch reads it.
     */
    struct regs *user_regs;
    /*
     * Saved floating-point context of this task (see fpu_state_t above).
     * Kernel-only tasks never touch FP, so their area stays invalid.
     * fork copies the parent's area, exec resets it, reap frees it with
     * the descriptor.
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
     * Physical address of the task's page directory.  0 means the
     * kernel address space (kernel-only tasks); user tasks own a
     * directory whose kernel half is shared.
     */
    phys_addr_t page_dir;

    /*
     * Per-process object handle table (file descriptors).  NULL for
     * kernel-only tasks and the boot task; one table per user task,
     * duplicated on fork, kept across exec and destroyed at reap.
     */
    struct object_handle_table *objects;

    /*
     * Per-process descriptor table (kernel/include/kernel/fd.h).
     *
     * fd_map[fd] is the object handle behind descriptor @fd, or 0 when the
     * descriptor is free.  Userspace only ever sees the index, never the
     * handle.  fork copies the array verbatim (the handle table duplicate
     * keeps the handle values identical), dup/dup2 install a new handle in
     * another slot, close clears it.
     */
    handle_t fd_map[FD_MAX];

    /*
     * Per-descriptor status bits, indexed by fd NUMBER (bit i is fd i; the
     * table has FD_MAX = 64 entries, so one uint64_t each holds them all):
     *
     *   fd_cloexec  - FD_CLOEXEC: close this descriptor at execve
     *                 (fd_close_cloexec in kernel/fs/fd.c).
     *   fd_nonblock - O_NONBLOCK: a pipe read/write returns -EAGAIN
     *                 instead of blocking.
     *
     * They live in the task, next to the descriptor table they describe,
     * and are inherited by fork.  fcntl (F_GETFD/F_SETFD, F_GETFL/F_SETFL)
     * is the userspace interface; dup/dup2 clear cloexec, dup3 and
     * F_DUPFD_CLOEXEC set it.
     */
    uint64_t fd_cloexec;
    uint64_t fd_nonblock;

    /*
     * Every user mapping of this task (kernel/mm/vma.c): the loaded image,
     * the stack, the brk heap, anonymous mmap regions and shared-memory
     * mappings (a node holding an object reference).  One list for all of
     * them.  It belongs to the task and needs no lock (see vma.h); fork
     * clones it, exec and reap release it before the directory is
     * destroyed.
     */
    struct vma *vmas;

    /*
     * brk() heap and mmap() bookkeeping, set up by the exec path
     * (user_vm_setup): the heap grows from @brk_start up to @brk_limit,
     * the mmap area grows DOWN from @mmap_hint, and @brk_current is the
     * current program break.  All zero for kernel-only tasks.
     */
    uintptr_t brk_start;
    uintptr_t brk_current;
    uintptr_t brk_limit;
    uintptr_t mmap_hint;

    /*
     * Effective credentials.  Kernel tasks (the boot task and every
     * task_create() task) are root, uid 0 / gid 0.  fork copies the
     * parent's values and exec keeps them; there is no real/effective
     * split yet and no supplementary group list (exactly one gid).
     * setuid binaries and a user database are later work.
     */
    uint32_t uid;
    uint32_t gid;

    /*
     * Per-process working directory (task A2): a canonical, absolute,
     * normalized path ("/" when unset).  Relative paths in the path-taking
     * syscalls are resolved against it by vfs_path_from_cwd().
     *
     * Inheritance follows POSIX: fork copies it, exec keeps it.  The boot
     * task and every kernel task start at "/".
     *
     * Cost: VFS_PATH_MAX (1024) bytes per task descriptor.  Descriptors
     * are kmalloc'd, so this is 1 KiB added to every task's allocation
     * (the idle tasks of every CPU included); it is inline rather than a
     * separate allocation so there is no failure path on fork.
     */
    char cwd[VFS_PATH_MAX];

    uint32_t parent_pid;
    int      exit_status;
    int      has_exited;
    uint32_t wake_tick;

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
 *
 * Called by the timer IRQ handler. Decrements the time slice
 * of the currently running task. If the slice expires, it
 * triggers a reschedule.
 */
void sched_tick(void);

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
    if (!task)
        return -1;
    if (task->uid == 0)
    {
        task->uid = uid;
        return 0;
    }
    return (uid == task->uid) ? 0 : -1;
}

static inline int sched_task_setgid(sched_task_t *task, uint32_t gid)
{
    if (!task)
        return -1;
    if (task->uid == 0)
    {
        task->gid = gid;
        return 0;
    }
    return (gid == task->gid) ? 0 : -1;
}

/**
 * sched_exit - Terminate the current task
 * @status: Exit status code
 *
 * Marks the task as ZOMBIE and removes it from the scheduling
 * rotation.
 */
void sched_exit(int status);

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
