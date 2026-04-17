#include <kernel/kernel.h>
#include <kernel/memorymgr.h>
#include <kernel/task.h>
#include <string.h>
#include <stdlib.h>

static char cmd_buffer[128];
static int cmd_index = 0;

void dummy_task()
{
    while (1)
    {
        kprint("Hello from task! Yielding back...", YELLOW, 1);
        task_yield();
    }
}

void shell_init(void)
{
    kprint("MUPIX Shell v0.1", GREEN, 1);
    kprint("Type 'help' for commands.", WHITE_COLOR, 1);
    kprint("> ", WHITE_COLOR, 0);
    cmd_index = 0;
    memset(cmd_buffer, 0, sizeof(cmd_buffer));
}

void shell_execute_command(char *cmd)
{
    if (strcmp(cmd, "help") == 0)
    {
        kprint("Commands: help, version, clear, mem, test, syscall, task", WHITE_COLOR, 1);
    }
    else if (strcmp(cmd, "version") == 0)
    {
        kprint("MUPIX v0.3 (Multi-arch)", YELLOW, 1);
    }
    else if (strcmp(cmd, "clear") == 0)
    {
        clear_screen();
    }
    else if (strcmp(cmd, "mem") == 0)
    {
        print_memory_map();
    }
    else if (strcmp(cmd, "syscall") == 0)
    {
        kprint("Testing syscall int 0x80...", YELLOW, 1);
        syscall(1, (uint32_t)"Hello from syscall!", WHITE_COLOR, 0);
    }
    else if (strcmp(cmd, "task") == 0)
    {
        kprint("Initializing multitasking...", YELLOW, 1);
        task_init();
        task_create(dummy_task);
        kprint("Yielding to new task...", YELLOW, 1);
        task_yield();
        kprint("Back in shell!", GREEN, 1);
    }
    else if (strcmp(cmd, "test") == 0)
    {
        kprint("Testing kmalloc/kfree pattern...", YELLOW, 1);
        void *p1 = kmalloc(128);
        void *p2 = kmalloc(256);
        void *p3 = kmalloc(64);
        kprint("Allocated 3 blocks. Map:", WHITE_COLOR, 1);
        print_memory_map();

        kprint("Freeing middle block...", YELLOW, 1);
        kfree(p2);
        print_memory_map();

        kprint("Allocating again (should fit in gap)...", YELLOW, 1);
        void *p4 = kmalloc(100);
        print_memory_map();

        kfree(p1);
        kfree(p3);
        kfree(p4);
        kprint("All freed. Map:", WHITE_COLOR, 1);
        print_memory_map();
    }
    else if (strlen(cmd) > 0)
    {
        kprint("Unknown command: ", RED, 0);
        kprint(cmd, RED, 1);
    }
}

void shell_putc(char c)
{
    if (c == '\n')
    {
        kprint_char('\n', WHITE_COLOR);
        cmd_buffer[cmd_index] = '\0';
        shell_execute_command(cmd_buffer);
        cmd_index = 0;
        memset(cmd_buffer, 0, sizeof(cmd_buffer));
        kprint("> ", WHITE_COLOR, 0);
    }
    else if (c == '\b')
    {
        if (cmd_index > 0)
        {
            cmd_index--;
            cmd_buffer[cmd_index] = '\0';
            kprint_char('\b', WHITE_COLOR);
        }
    }
    else
    {
        if (cmd_index < 127)
        {
            cmd_buffer[cmd_index++] = c;
            kprint_char(c, WHITE_COLOR);
        }
    }
}
