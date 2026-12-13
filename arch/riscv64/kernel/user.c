#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <arch/console.h>
#include <arch/memlayout.h>
#include <arch/paging.h>
#include <arch/percpu.h>
#include <arch/user.h>
#include <kernel/panic.h>
#include <kernel/pmm.h>
#include <kernel/sched.h>
#include <kernel/task.h>

/*
 * First riscv64 user-mode bring-up (R6a).
 *
 * Each demo task owns one Sv39 address space with a single code page and
 * a single stack page at fixed low addresses (arch/user.h), enters
 * U-mode with sret and is torn down by the temporary dispatcher (exit)
 * or by the user-fault path.  There is no ELF loader yet: the user
 * programs are hand-written assembly blobs embedded in the kernel.
 */

volatile int user_demo_done;
volatile int user_fault_done;

#define USER_PAGE_SIZE 4096u

/*
 * Build the address space for @prog, copy it into the code page, and
 * enter U-mode.  Never returns: the task comes back only as a trap.
 */
static void user_run(const unsigned char *prog, unsigned int len)
{
    sched_task_t *self = sched_get_current();
    phys_addr_t dir;
    phys_addr_t code;
    phys_addr_t stack;

    if (len > USER_PAGE_SIZE)
        panic("user program larger than one page");

    dir = paging_create_user_dir();
    code = pmm_alloc();
    stack = pmm_alloc();
    if (!dir || !code || !stack)
        panic("user_run: out of memory");

    /*
     * The idle task adopts the demo so its loop can wait() for the zombie
     * and exercise the reap path (paging_destroy_dir, kfree of the stack).
     */
    if (this_cpu()->idle)
        self->parent_pid = this_cpu()->idle->pid;

    /* Publish then activate: the scheduler reloads page_dir on switch. */
    self->page_dir = dir;
    paging_switch(dir);

    memset(phys_to_virt(code), 0, USER_PAGE_SIZE);
    memcpy(phys_to_virt(code), prog, len);
    memset(phys_to_virt(stack), 0, USER_PAGE_SIZE);

    map_user_page(USER_CODE_VA, code, PAGING_PAGE_R | PAGING_PAGE_X);
    map_user_page(USER_STACK_VA, stack, PAGING_PAGE_R | PAGING_PAGE_W);

    console_puts("[user] entering U-mode at ");
    console_puthex(USER_CODE_VA);
    console_puts(", pid ");
    console_putdec(self->pid);
    console_puts(", tick ");
    console_putdec(sched_get_ticks());
    console_putc('\n');

    /*
     * sscratch is set to this task's kernel stack top; the first trap
     * from U-mode swaps it with sp and builds the frame there.
     */
    arch_enter_user((void (*)(void))USER_CODE_VA, USER_STACK_TOP,
                    self->kernel_stack_top);
}

void user_demo_task(void)
{
    user_run(user_hello_blob, user_hello_blob_len);
}

void user_fault_task(void)
{
    user_run(user_fault_blob, user_fault_blob_len);
}

/*
 * Temporary ecall dispatcher (R6a).  R6b replaces this with the generic
 * syscall layer; the numbers match the i386 table where possible (see
 * arch/user.h).
 */
void user_syscall(struct trap_frame *f)
{
    switch (f->a7)
    {
    case SYS_WRITE:
    {
        const uint64_t fd = f->a0;
        const char *buf = (const char *)f->a1;
        const uint64_t len = f->a2;
        char tmp[128];
        uint64_t total = 0;

        if ((fd != 1 && fd != 2) || (uint64_t)buf >= USER_TOP ||
            len > USER_TOP - (uint64_t)buf)
        {
            f->a0 = (uint64_t)-1;
            break;
        }

        /*
         * S-mode may only touch U=1 pages with sstatus.SUM set.  Copy in
         * bounded chunks, then print with SUM cleared again.
         */
        while (total < len)
        {
            uint64_t chunk = len - total;
            uintptr_t old;

            if (chunk > sizeof(tmp))
                chunk = sizeof(tmp);

            old = arch_user_access_begin();
            for (uint64_t i = 0; i < chunk; i++)
                tmp[i] = buf[total + i];
            arch_user_access_end(old);

            for (uint64_t i = 0; i < chunk; i++)
                console_putc(tmp[i]);
            total += chunk;
        }

        f->a0 = total;
        break;
    }

    case SYS_GETPID:
        f->a0 = sched_get_current() ? sched_get_current()->pid : 0;
        break;

    case SYS_EXIT:
    {
        const int status = (int)f->a0;

        console_puts("[user] exit(");
        console_putdec((uint64_t)(uint32_t)status);
        console_puts(") at tick ");
        console_putdec(sched_get_ticks());
        console_putc('\n');

        user_demo_done = 1;
        sched_exit(status);
        break; /* unreachable */
    }

    default:
        f->a0 = (uint64_t)-1;
        break;
    }

    /* ecall is 4 bytes on RV64GC (no compressed ecall encoding). */
    f->sepc += 4;
}

void user_task_abort(uint64_t cause, uint64_t sepc, uint64_t stval)
{
    sched_task_t *cur = sched_get_current();

    console_puts("[user] fault cause ");
    console_putdec(cause);
    console_puts(" sepc ");
    console_puthex(sepc);
    console_puts(" stval ");
    console_puthex(stval);
    console_puts(" pid ");
    console_putdec(cur ? cur->pid : 0);
    console_puts(" tick ");
    console_putdec(sched_get_ticks());
    console_puts(", killing task\n");

    user_fault_done = 1;
    sched_exit(-1);

    for (;;)
        asm volatile("wfi");
}
