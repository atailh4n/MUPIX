#include <stdint.h>
#include <string.h>
#include <arch/vga.h>
#include <kernel/task.h>
#include <kernel/sched.h>
#include <kernel/console.h>
#include <kernel/pmm.h>
#include <kernel/config.h>
#include <kernel/kmsg.h>
#include <arch/keyboard.h>
#include <arch/idt.h>
#include <kernel/fs.h>
#include <kernel/elf.h>
#include <kernel/panic.h>
#include <arch/io.h>
#include <kernel/task.h>


// Maximum string length to copy from userspace
#define MAX_USER_STRING 1024
#define USER_SPACE_LIMIT 0xC0000000 // 3GB mark - typical user/kernel split

/**
 * copy_from_user - Copy data from userspace to kernel space
 * @dest: Kernel destination address
 * @src: Usersource source address
 * @n: Number of bytes to copy
 *
 * Returns: 0 on success, -1 on failure (invalid user address)
 */
int copy_from_user(void *dest, const void *src, size_t n)
{
    const uint32_t user_addr = (uint32_t)src;
    //fuckass kernel
    uint32_t kernel_addr = (uint32_t)dest;

    // Check if the entire user range is valid (below user space limit)
    if (user_addr + n > USER_SPACE_LIMIT || user_addr + n < user_addr)
    {
        return -1; // Invalid user address or overflow
    }

    // For identity mapping, just copy
    // this would need to check page permissions and handle page faults
    memcpy(dest, src, n);
    return 0;
}

/**
 * copy_to_user - Copy data from kernel space to userspace
 * @dest: Userspace destination address
 * @src: Kernel source address
 * @n: Number of bytes to copy
 *
 * Returns: 0 on success, -1 on failure
 */
int copy_to_user(void *dest, const void *src, size_t n)
{
    const uint32_t user_addr = (uint32_t)dest;

    if (user_addr + n > USER_SPACE_LIMIT || user_addr + n < user_addr)
    {
        return -1;
    }

    memcpy(dest, src, n);
    return 0;
}

/**
 * strncpy_from_user - Copy string from userspace to kernel space
 * @dest: Kernel destination buffer
 * @src: Userspace source string
 * @n: Maximum bytes to copy (including null terminator)
 *
 * Returns: Number of bytes copied (including null) on success, -1 on failure
 */
int strncpy_from_user(char *dest, const char *src, size_t n)
{
    if (n == 0)
        return -1;

    const uint32_t user_addr = (uint32_t)src;

    for (size_t i = 0; i < n; i++)
    {
        // Check bounds before each character
        if (user_addr + i >= USER_SPACE_LIMIT)
        {
            return -1;
        }

        // Copy one byte
        dest[i] = src[i];

        // Stop at null terminator
        if (dest[i] == '\0')
        {
            return i + 1;
        }
    }

    // Buffer full without finding null terminator
    dest[n - 1] = '\0';
    return n;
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
    console_puts("System rebooting..."); console_putc('\n');
    // Keyboard controller reboot
    outb(0x64, 0xFE);
    while (1)
        asm volatile("hlt");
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
    do
    {
        pid = sched_wait_child(&kstatus);
    } while (pid == -2);

    if (pid >= 0 && r->ebx != 0)
    {
        int *ustatus = (int *)r->ebx;
        copy_to_user(ustatus, &kstatus, sizeof(int));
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
#endif

    if (!ubuf || cap <= 1)
    {
        r->eax = -1;
        return;
    }

    static char kbuf[KMSG_CAPACITY + 1];
    const size_t n = kmsg_read(kbuf, (size_t)cap, NULL);

    if (copy_to_user(ubuf, kbuf, n + 1) < 0)
    {
        r->eax = -1;
        return;
    }

    r->eax = (int)n;
}

/**
 * sys_read - Read keys
 * Args: ebx = pointer to status (or NULL)
 * Returns: PID of exited child, or -1 if no child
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

    char c = 0;
    while (c == 0)
    {
        c = console_getc();
        if (c == 0)
        {
            task_yield();
        }
    }

    buf[0] = c;
    r->eax = 1;
}

/**
 * Lightweight POSIX-style file descriptors backed by MUPIXFS
 */
#define MAX_FDS 16
typedef struct { int used; const unsigned char *data; size_t size; size_t pos; } mupix_fd_t;
static mupix_fd_t fd_table[MAX_FDS];

static int fd_alloc(void)
{
    for (int i = 3; i < MAX_FDS; i++)
    {
        if (!fd_table[i].used)
            return i;
    }
    return -1;
}

static void sys_open(struct regs *r)
{
    char path[256];
    if (strncpy_from_user(path, (const char *)r->ebx, sizeof(path)) < 0)
    {
        r->eax = -1;
        return;
    }

    size_t size = 0;
    const void *data = mupixfs_load_file(path, &size);
    if (!data)
    {
        r->eax = -1;
        return;
    }

    const int fd = fd_alloc();
    if (fd < 0)
    {
        r->eax = -1;
        return;
    }

    fd_table[fd].used = 1;
    fd_table[fd].data = (const unsigned char *)data;
    fd_table[fd].size = size;
    fd_table[fd].pos = 0;
    r->eax = fd;
}

static void sys_readfd(struct regs *r)
{
    const int fd = r->ebx;
    char *buf = (char *)r->ecx;
    const int len = r->edx;

    if (fd < 0 || fd >= MAX_FDS || !fd_table[fd].used || !buf || len <= 0)
    {
        r->eax = -1;
        return;
    }

    mupix_fd_t *f = &fd_table[fd];
    size_t remaining = (f->pos < f->size) ? (f->size - f->pos) : 0;
    size_t to_copy = (size_t)len;
    if (to_copy > remaining)
        to_copy = remaining;

    if (to_copy > 0)
    {
        copy_to_user(buf, f->data + f->pos, to_copy);
        f->pos += to_copy;
    }
    r->eax = (int)to_copy;
}

static void sys_writefd(struct regs *r)
{
    const int fd = r->ebx;
    const char *buf = (const char *)r->ecx;
    int len = r->edx;
    char tmp[256];

    if (len <= 0)
    {
        r->eax = 0;
        return;
    }
    if (len > 255)
        len = 255;
    if (strncpy_from_user(tmp, buf, (size_t)len + 1) < 0)
    {
        r->eax = -1;
        return;
    }

    if (fd == 1 || fd == 2)
    {
        for (int i = 0; i < len && tmp[i]; i++)
            console_putc(tmp[i]);
        r->eax = len;
        return;
    }

    r->eax = -1;
}

static void sys_closefd(struct regs *r)
{
    const int fd = r->ebx;
    if (fd < 3 || fd >= MAX_FDS || !fd_table[fd].used)
    {
        r->eax = -1;
        return;
    }
    fd_table[fd].used = 0;
    fd_table[fd].data = NULL;
    fd_table[fd].size = 0;
    fd_table[fd].pos = 0;
    r->eax = 0;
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
        console_puts("Above 1 GiB:  ");
        meminfo_put_dec((uint32_t)(stats.unmanaged_bytes / 1024));
        console_puts(" KiB (not managed)\n");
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