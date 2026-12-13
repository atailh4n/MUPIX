#include <stdint.h>
#include <string.h>
#include <arch/vga.h>
#include <arch/paging.h>
#include <kernel/task.h>
#include <kernel/sched.h>
#include <kernel/console.h>
#include <kernel/pmm.h>
#include <kernel/config.h>
#include <kernel/kmsg.h>
#include <arch/keyboard.h>
#include <arch/idt.h>
#include <kernel/fs.h>
#include <kernel/fd.h>
#include <kernel/object.h>
#include <kernel/elf.h>
#include <kernel/panic.h>
#include <arch/io.h>
#include <arch/acpi.h>
#include <kernel/task.h>


// Maximum string length to copy from userspace
#define MAX_USER_STRING 1024

/*
 * Every user pointer is validated through paging_user_range_ok(), the
 * single authoritative check (arch/i386/kernel/paging.c).  It walks the
 * page directory currently in CR3 and requires present + user pages for
 * the whole range, writable ones for copy_to_user().
 *
 * An empty range (n == 0) is trivially valid: nothing is accessed.
 */

/**
 * copy_from_user - Copy data from userspace to kernel space
 * @dest: Kernel destination address
 * @src: User source address
 * @n: Number of bytes to copy
 *
 * Returns: 0 on success, -1 on failure (invalid user address).  Nothing
 * is copied when the range is rejected.
 */
int copy_from_user(void *dest, const void *src, size_t n)
{
    if (n == 0)
        return 0;

    if (!paging_user_range_ok((uint32_t)(uintptr_t)src, n, false))
        return -1;

    memcpy(dest, src, n);
    return 0;
}

/**
 * copy_to_user - Copy data from kernel space to userspace
 * @dest: User destination address
 * @src: Kernel source address
 * @n: Number of bytes to copy
 *
 * Returns: 0 on success, -1 on failure.  Nothing is copied when the
 * range is rejected.
 */
int copy_to_user(void *dest, const void *src, size_t n)
{
    if (n == 0)
        return 0;

    if (!paging_user_range_ok((uint32_t)(uintptr_t)dest, n, true))
        return -1;

    memcpy(dest, src, n);
    return 0;
}

/**
 * strncpy_from_user - Copy string from userspace to kernel space
 * @dest: Kernel destination buffer
 * @src: Userspace source string
 * @n: Maximum bytes to copy (including null terminator)
 *
 * Validates page by page while walking: a string may end before n, so
 * checking the whole n range up front would reject valid strings that
 * end at the edge of a mapping.  Always null-terminates on truncation.
 *
 * Returns: Number of bytes copied (including null) on success, -1 on failure
 */
int strncpy_from_user(char *dest, const char *src, size_t n)
{
    if (n == 0)
        return -1;

    const uint32_t base = (uint32_t)(uintptr_t)src;
    uint32_t checked_page = 0xFFFFFFFFu;

    for (size_t i = 0; i < n; i++)
    {
        /*
         * Cannot wrap: the first byte at or above KERNEL_VIRT_BASE is
         * rejected, so base + i is checked before it could overflow.
         */
        const uint32_t addr = base + (uint32_t)i;
        const uint32_t page = addr & ~0xFFFu;

        if (page != checked_page)
        {
            if (!paging_user_range_ok(addr, 1, false))
                return -1;
            checked_page = page;
        }

        dest[i] = src[i];

        if (dest[i] == '\0')
            return (int)(i + 1);
    }

    // Buffer full without finding null terminator
    dest[n - 1] = '\0';
    return (int)n;
}

// Syscall function type
typedef void (*syscall_ptr)(struct regs *);

/**
 * sys_print - Write a string to the console
 * Args: ebx = string pointer, ecx = color, edx = add newline
 */
static void sys_print(struct regs *r)
{
    char buf[MAX_USER_STRING];

    // Copy string from userspace with bounds checking
    const int len = strncpy_from_user(buf, (const char *)r->ebx, MAX_USER_STRING);
    if (len < 0)
    {
        console_puts("sys_print: Invalid user string"); console_putc('\n');
        r->eax = -1;
        return;
    }
    console_puts(buf);
    r->eax = 0;
}

/**
 * sys_clear - Clear the screen
 */
static void sys_clear(struct regs *r)
{
    vga_clear_screen();
    r->eax = 0;
}

/**
 * sys_yield - Yield CPU to next process
 */
static void sys_yield(struct regs *r)
{
    task_yield();
    r->eax = 0;
}

/**
 * sys_fork - Create a new process
 */
static void sys_fork(struct regs *r)
{
    const int ret = task_fork(r);
    if (ret < 0)
    {
        console_puts("sys_fork: Failed\n"); console_putc('\n');
        r->eax = -1;
        return;
    }
    r->eax = ret;
}

/**
 * sys_execve - Execute a new program
 */
static void sys_execve(struct regs *r)
{
    char path_buf[256];

    // Copy path from userspace
    if (strncpy_from_user(path_buf, (const char *)r->ebx, sizeof(path_buf)) < 0)
    {
        console_puts("sys_execve: Invalid path\n"); console_putc('\n');
        r->eax = -1;
        return;
    }

    /*
     * argv/envp are passed through unvalidated on purpose: task_execve()
     * does not dereference them today (see the documentation there).
     * Whoever starts consuming them must validate them first.
     */
    const int ret = task_execve(path_buf, (char *const *)r->ecx, (char *const *)r->edx);
    r->eax = ret;
}

/**
 * sys_exit - Terminate current process
 * Args: ebx = exit status
 */
static void sys_exit(struct regs *r)
{
    const int status = r->ebx;
    console_puts("Process exiting with status: "); console_putc('\n');
    console_put_hex(status);
    task_exit(status);
    // task_exit should never return
    panic("sys_exit returned");
}

/**
 * sys_getpid - Get current process ID
 */
static void sys_getpid(struct regs *r)
{
    const task_t *current = task_get_current();
    if (current)
    {
        r->eax = current->pid;
    }
    else
    {
        r->eax = 0; // Kernel task has PID 0
    }
}

/**
 * sys_sleep - Sleep for n ticks
 * Args: ebx = ticks to sleep
 */
static void sys_sleep(struct regs *r)
{
    const uint32_t ticks = r->ebx;
    sched_sleep(ticks);
    r->eax = 0;
}

/**
 * sys_reboot - Reboot the system
 */
static void sys_reboot(struct regs *r)
{
    (void)r;
    console_puts("System rebooting..."); console_putc('\n');
    acpi_reboot();
    /* acpi_reboot() never returns; keep a hard stop if it somehow does. */
    while (1)
        asm volatile("hlt");
}

/**
 * sys_shutdown - Power the system off
 *
 * Returns -1 when the platform has no usable \_S5 package, so the shell
 * can report it instead of hanging.
 */
static void sys_shutdown(struct regs *r)
{
    console_puts("System shutting down..."); console_putc('\n');
    acpi_shutdown();

    /* Only reached when \_S5 is missing or the platform ignored it. */
    r->eax = -1;
}

/**
 * sys_wait - Wait for a child process to exit
 * Args: ebx = pointer to status (or NULL)
 * Returns: PID of exited child, or -1 if no child
 */
static void sys_wait(struct regs *r)
{
    int kstatus = 0;
    int pid;

    /*
     * Validate the status pointer BEFORE reaping: a bad pointer must not
     * lose the child's exit status (or the child itself).
     */
    if (r->ebx != 0 && !paging_user_range_ok(r->ebx, sizeof(int), true))
    {
        r->eax = -1;
        return;
    }

    do
    {
        pid = sched_wait_child(&kstatus);
    } while (pid == -2);

    if (pid >= 0 && r->ebx != 0)
    {
        int *ustatus = (int *)r->ebx;
        if (copy_to_user(ustatus, &kstatus, sizeof(int)) < 0)
        {
            r->eax = -1;
            return;
        }
    }

    r->eax = pid;
}

/**
 * sys_dmesg - Read the kernel log ring buffer
 * Args: ebx = user buffer, ecx = capacity
 * Returns: number of bytes copied (including terminator) or -1 on error
 */
static void sys_dmesg(struct regs *r)
{
    char *ubuf = (char *)r->ebx;
    int cap = r->ecx;

#if !CONFIG_KMSG
    (void)ubuf; (void)cap;
    r->eax = -1;
    return;
#else
    if (!ubuf || cap <= 1)
    {
        r->eax = -1;
        return;
    }

    static char kbuf[KMSG_CAPACITY + 1];

    /* Never hand kmsg_read() more than kbuf can hold. */
    size_t want = (size_t)cap;
    if (want > KMSG_CAPACITY)
        want = KMSG_CAPACITY;

    const size_t n = kmsg_read(kbuf, want, NULL);
    kbuf[n] = '\0'; // kmsg_read() skips this when n == cap

    /* Validate the range actually delivered, not the huge requested cap. */
    if (!paging_user_range_ok(r->ebx, n + 1, true))
    {
        r->eax = -1;
        return;
    }

    if (copy_to_user(ubuf, kbuf, n + 1) < 0)
    {
        r->eax = -1;
        return;
    }

    r->eax = (int)n;
#endif
}

/**
 * sys_read - Read one key
 * Args: ebx = destination buffer, ecx = size (must be >= 1)
 * Returns: 1 on success, -1 on error
 */
static void sys_read(struct regs *r)
{
    char *buf = (char *)r->ebx;
    const int max = r->ecx;

    if (!buf || max <= 0)
    {
        r->eax = -1;
        return;
    }

    /* Reject a bad destination before consuming a key. */
    if (!paging_user_range_ok(r->ebx, 1, true))
    {
        r->eax = -1;
        return;
    }

    char c = 0;
    while (c == 0)
    {
        c = console_getc();
        if (c == 0)
        {
            task_yield();
        }
    }

    /* No raw dereference: the range is validated again at store time. */
    if (copy_to_user(buf, &c, 1) < 0)
    {
        r->eax = -1;
        return;
    }
    r->eax = 1;
}

/*
 * File descriptors are object handles in the current process's handle
 * table.  A handle value is (generation << 16) | slot, so descriptors are
 * NOT sequential and are only meaningful to the process that owns them:
 * userspace must test fd < 0 and pass the value back unchanged.  After
 * 32767 reuses of one slot the int cast turns negative; widening the
 * encoding is a later extension.
 *
 * This layer only validates/copies user arguments and forwards to fd_*
 * (kernel/fs/fd.c), which owns descriptor lifetime and VFS access.
 */
static void sys_open(struct regs *r)
{
    char path[256];
    uint32_t flags = r->ecx;

    if (strncpy_from_user(path, (const char *)r->ebx, sizeof(path)) < 0)
    {
        r->eax = -1;
        return;
    }

    /* No flags means read-only, the only mode the read-only VFS needs. */
    if (flags == 0)
        flags = VFS_O_RDONLY;

    r->eax = fd_open(path, flags);
}

static void sys_readfd(struct regs *r)
{
    const int fd = r->ebx;
    void *buf = (void *)r->ecx;
    const int len = r->edx;
    size_t done = 0;

    if (fd <= 0 || !buf || len <= 0)
    {
        r->eax = -1;
        return;
    }

    /*
     * Validate the whole destination once; fd_read() then fills it
     * directly (the kernel can write user pages in ring 0).
     */
    if (!paging_user_range_ok(r->ecx, (uint32_t)len, true))
    {
        r->eax = -1;
        return;
    }

    if (fd_read(fd, buf, (size_t)len, &done) < 0)
    {
        r->eax = -1;
        return;
    }

    r->eax = (int)done;
}

static void sys_writefd(struct regs *r)
{
    const int fd = r->ebx;
    const char *buf = (const char *)r->ecx;
    const int len = r->edx;
    char tmp[256];
    size_t done = 0;

    if (!buf || len <= 0)
    {
        r->eax = -1;
        return;
    }

    /* fds 1 and 2 stay the console special cases: write raw bytes. */
    if (fd == 1 || fd == 2)
    {
        int total = 0;

        /* Validate the whole readable range once, then stream it in
         * bounded chunks through tmp; the full length is written. */
        if (!paging_user_range_ok(r->ecx, (uint32_t)len, false))
        {
            r->eax = -1;
            return;
        }

        while (total < len)
        {
            int chunk = len - total;

            if (chunk > (int)sizeof(tmp))
                chunk = (int)sizeof(tmp);

            if (copy_from_user(tmp, buf + total, (size_t)chunk) < 0)
            {
                r->eax = total > 0 ? total : -1;
                return;
            }
            for (int i = 0; i < chunk; i++)
                console_putc(tmp[i]);
            total += chunk;
        }

        r->eax = total;
        return;
    }

    if (fd <= 0 || !paging_user_range_ok(r->ecx, (uint32_t)len, false))
    {
        r->eax = -1;
        return;
    }

    if (fd_write(fd, buf, (size_t)len, &done) < 0)
    {
        r->eax = -1;
        return;
    }

    r->eax = (int)done;
}

static void sys_closefd(struct regs *r)
{
    r->eax = fd_close(r->ebx);
}

/**
 * sys_readdir - Read one directory entry
 * Args: ebx = fd, ecx = name buffer, edx = capacity
 * Returns: 0 on success, -1 at the end of the directory or on error
 */
static void sys_readdir(struct regs *r)
{
    const int fd = r->ebx;
    char *uname = (char *)r->ecx;
    int cap = r->edx;
    char name[VFS_NAME_MAX + 1];
    size_t len;

    if (fd <= 0 || !uname || cap <= 0)
    {
        r->eax = -1;
        return;
    }
    if ((uint32_t)cap > sizeof(name))
        cap = (int)sizeof(name);

    /* Validate before consuming an entry so a bad pointer cannot skip one. */
    if (!paging_user_range_ok(r->ecx, (uint32_t)cap, true))
    {
        r->eax = -1;
        return;
    }

    if (fd_readdir(fd, name, (size_t)cap) < 0)
    {
        r->eax = -1;
        return;
    }

    len = strlen(name) + 1;
    if (copy_to_user(uname, name, len) < 0)
    {
        r->eax = -1;
        return;
    }
    r->eax = 0;
}

/**
 * sys_stat - Stat a path
 * Args: ebx = path, ecx = struct mupix_stat *
 * Returns: 0 on success, -1 on error
 */
static void sys_stat(struct regs *r)
{
    char path[256];
    struct mupix_stat st;

    if (strncpy_from_user(path, (const char *)r->ebx, sizeof(path)) < 0)
    {
        r->eax = -1;
        return;
    }
    if (!paging_user_range_ok(r->ecx, sizeof(st), true))
    {
        r->eax = -1;
        return;
    }
    if (fd_stat_path(path, &st) < 0)
    {
        r->eax = -1;
        return;
    }
    if (copy_to_user((void *)r->ecx, &st, sizeof(st)) < 0)
    {
        r->eax = -1;
        return;
    }
    r->eax = 0;
}


static void sys_unlink(struct regs *r)
{
    char path[256];

    if (strncpy_from_user(path, (const char *)r->ebx, sizeof(path)) < 0)
    {
        r->eax = -1;
        return;
    }
    r->eax = fd_unlink_path(path);
}

/*
 * mkdir(path): the mode argument is not part of this ABI yet.  FAT32 has
 * no permission bits, so there is nothing to forward; ecx is ignored.
 */
static void sys_mkdir(struct regs *r)
{
    char path[256];

    if (strncpy_from_user(path, (const char *)r->ebx, sizeof(path)) < 0)
    {
        r->eax = -1;
        return;
    }
    r->eax = fd_mkdir_path(path);
}

/*
 * Credentials: the task carries only an effective uid/gid (see sched.h).
 * setuid/setgid follow the simplified rule in sched_task_setuid/gid:
 * root may set anything, anyone else may only re-set their own value, so
 * dropping from 0 is irreversible.
 */
static void sys_getuid(struct regs *r)
{
    const task_t *current = task_get_current();

    r->eax = current ? (int)current->uid : 0;
}

static void sys_getgid(struct regs *r)
{
    const task_t *current = task_get_current();

    r->eax = current ? (int)current->gid : 0;
}

static void sys_setuid(struct regs *r)
{
    task_t *current = task_get_current();

    if (!current)
    {
        r->eax = -1;
        return;
    }
    r->eax = sched_task_setuid(current, (uint32_t)r->ebx);
}

static void sys_setgid(struct regs *r)
{
    task_t *current = task_get_current();

    if (!current)
    {
        r->eax = -1;
        return;
    }
    r->eax = sched_task_setgid(current, (uint32_t)r->ebx);
}

static void sys_ps(struct regs *r)
{
    (void)r;
    sched_dump();
    r->eax = 0;
}

static void meminfo_put_dec(uint32_t value)
{
    char buf[10];
    int i = 0;

    if (value == 0)
    {
        console_putc('0');
        return;
    }

    while (value > 0 && i < (int)sizeof(buf))
    {
        buf[i++] = (char)('0' + (value % 10));
        value /= 10;
    }

    while (i > 0)
        console_putc(buf[--i]);
}

static void sys_meminfo(struct regs *r)
{
    (void)r;

    const pmm_stats_t stats = pmm_get_stats();

    console_puts("Physical memory limit: ");
    console_put_hex((uint32_t)pmm_max_phys());
    console_puts("\n");

    console_puts("Total frames: ");
    meminfo_put_dec((uint32_t)stats.total_frames);
    console_puts("\n");

    console_puts("Used frames:  ");
    meminfo_put_dec((uint32_t)stats.used_frames);
    console_puts("\n");

    console_puts("Free frames:  ");
    meminfo_put_dec((uint32_t)stats.free_frames);
    console_puts(" (");
    meminfo_put_dec((uint32_t)((stats.free_frames * PMM_FRAME_SIZE) / 1024));
    console_puts(" KiB)\n");

    /* Only mention the unmanaged tail when there actually is one. */
    if (stats.unmanaged_bytes > 0)
    {
        console_puts("Unmanaged:    ");
        meminfo_put_dec((uint32_t)(stats.unmanaged_bytes / 1024));
        console_puts(" KiB (above the direct map)\n");
    }

    r->eax = 0;
}

// Syscall table - index = syscall number
static syscall_ptr syscall_table[] = {
    NULL,       // 0  - invalid
    sys_print,  // 1  - print string
    sys_clear,  // 2  - clear screen
    sys_yield,  // 3  - yield CPU
    sys_fork,   // 4  - fork process
    sys_exit,   // 5  - exit process
    sys_execve, // 6  - exec new program
    sys_getpid, // 7  - get process ID
    sys_sleep,  // 8  - sleep for ticks
    sys_reboot, // 9  - reboot system
    sys_wait,   // 10 - wait for child process
    sys_read,   // 11 - read userspace
    sys_dmesg,  // 12 - read kernel log ring buffer
    sys_open,    // 13 - open file
    sys_readfd,  // 14 - read file descriptor
    sys_writefd, // 15 - write file descriptor
    sys_closefd, // 16 - close file descriptor
    sys_ps,      // 17 - process listing
    sys_meminfo, // 18 - memory information
    sys_readdir, // 19 - read a directory entry
    sys_stat,    // 20 - stat a path
    sys_unlink,  // 21 - remove a file
    sys_mkdir,   // 22 - create a directory
    sys_getuid,  // 23 - effective user id
    sys_getgid,  // 24 - effective group id
    sys_setuid,  // 25 - set effective user id
    sys_setgid,  // 26 - set effective group id
    sys_shutdown, // 27 - power off
};

#define NUM_SYSCALLS (sizeof(syscall_table) / sizeof(syscall_ptr))

/**
 * syscall_handler - Main syscall entry point
 * Called from syscall_entry.asm with struct regs *r
 */
void syscall_handler(struct regs *r)
{
    // Validate syscall number
    if (r->eax >= NUM_SYSCALLS || syscall_table[r->eax] == NULL)
    {
        console_puts("[ERROR] Unknown syscall: "); console_putc('\n');
        console_put_hex(r->eax);
        console_puts(" called from process "); console_putc('\n');

        const task_t *current = task_get_current();
        if (current)
        {
            console_put_hex(current->pid);
        }

        r->eax = -1;
        return;
    }

    // Call the syscall implementation
    syscall_table[r->eax](r);
}