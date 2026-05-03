#include <stdint.h>
#include <string.h>
#include <kernel/kernel.h>
#include <arch/vga.h>
#include <kernel/task.h>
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
    uint32_t user_addr = (uint32_t)src;
    uint32_t kernel_addr = (uint32_t)dest;

    // Check if the entire user range is valid (below user space limit)
    if (user_addr + n > USER_SPACE_LIMIT || user_addr + n < user_addr)
    {
        return -1; // Invalid user address or overflow
    }

    // For identity mapping, just copy
    // TODO: When using proper page tables with user/kernel separation,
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
    uint32_t user_addr = (uint32_t)dest;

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

    uint32_t user_addr = (uint32_t)src;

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
    int len = strncpy_from_user(buf, (const char *)r->ebx, MAX_USER_STRING);
    if (len < 0)
    {
        kprint("sys_print: Invalid user string", RED, 1);
        r->eax = -1;
        return;
    }

    kprint(buf, (uint8_t)r->ecx, (uint8_t)r->edx);
    r->eax = 0;
}

/**
 * sys_clear - Clear the screen
 */
static void sys_clear(struct regs *r)
{
    clear_screen();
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
    int ret = task_fork(r);
    if (ret < 0)
    {
        kprint("sys_fork: Failed\n", RED, 1);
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
        kprint("sys_execve: Invalid path\n", RED, 1);
        r->eax = -1;
        return;
    }

    int ret = task_execve(path_buf, (char *const *)r->ecx, (char *const *)r->edx);
    r->eax = ret;
}

/**
 * sys_exit - Terminate current process
 * Args: ebx = exit status
 */
static void sys_exit(struct regs *r)
{
    int status = r->ebx;
    kprint("Process exiting with status: ", YELLOW, 1);
    kprint_hex(status, WHITE_COLOR);
    task_exit(status);
    // task_exit should never return
    panic("sys_exit returned");
}

/**
 * sys_getpid - Get current process ID
 */
static void sys_getpid(struct regs *r)
{
    task_t *current = task_get_current();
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
    uint32_t ticks = r->ebx;
    // TODO: Implement proper sleep mechanism
    for (uint32_t i = 0; i < ticks; i++)
    {
        task_yield();
    }
    r->eax = 0;
}

/**
 * sys_reboot - Reboot the system
 */
static void sys_reboot(struct regs *r)
{
    kprint("System rebooting...", RED, 1);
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
    int *status = (int *)r->ebx;

    // TODO: Proper wait implementation with child tracking
    // For now, just yield and return -1 (no child yet)
    task_yield();
    r->eax = -1;
}

/**
 * sys_read - Read keys
 * Args: ebx = pointer to status (or NULL)
 * Returns: PID of exited child, or -1 if no child
 */
static void sys_read(struct regs *r)
{
    char *buf = (char *)r->ebx;
    int max = r->ecx;

    if (!buf || max <= 0)
    {
        r->eax = -1;
        return;
    }

    char c = 0;
    while (c == 0)
    {
        c = kbd_getchar();
        if (c == 0)
        {
            task_yield();
        }
    }

    buf[0] = c;
    r->eax = 1;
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
        kprint("[ERROR] Unknown syscall: ", RED, 1);
        kprint_hex(r->eax, WHITE_COLOR);
        kprint(" called from process ", RED, 1);

        task_t *current = task_get_current();
        if (current)
        {
            kprint_hex(current->pid, WHITE_COLOR);
        }

        r->eax = -1;
        return;
    }

    // Call the syscall implementation
    syscall_table[r->eax](r);
}