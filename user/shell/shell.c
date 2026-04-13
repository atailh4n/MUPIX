#include <kernel/kernel.h>
#include <kernel/memorymgr.h>
#include <string.h>
#include <stdlib.h>

static char cmd_buffer[128];
static int cmd_index = 0;

void shell_init(void) {
    kprint("MUPIX Shell v0.1", GREEN, 1);
    kprint("Type 'help' for commands.", WHITE_COLOR, 1);
    kprint("> ", WHITE_COLOR, 0);
    cmd_index = 0;
    memset(cmd_buffer, 0, sizeof(cmd_buffer));
}

void shell_execute_command(char* cmd) {
    if (strcmp(cmd, "help") == 0) {
        kprint("Available commands: help, version, clear, mem", WHITE_COLOR, 1);
    } else if (strcmp(cmd, "version") == 0) {
        kprint("MUPIX v0.3 (Multi-arch)", YELLOW, 1);
    } else if (strcmp(cmd, "clear") == 0) {
        clear_screen();
    } else if (strcmp(cmd, "mem") == 0) {
        print_memory_map();
    } else if (strlen(cmd) > 0) {
        kprint("Unknown command: ", RED, 0);
        kprint(cmd, RED, 1);
    }
}

void shell_putc(char c) {
    if (c == '\n') {
        kprint_char('\n', WHITE_COLOR);
        cmd_buffer[cmd_index] = '\0';
        shell_execute_command(cmd_buffer);
        cmd_index = 0;
        memset(cmd_buffer, 0, sizeof(cmd_buffer));
        kprint("> ", WHITE_COLOR, 0);
    } else if (c == '\b') {
        if (cmd_index > 0) {
            cmd_index--;
            cmd_buffer[cmd_index] = '\0';
            kprint_char('\b', WHITE_COLOR);
        }
    } else {
        if (cmd_index < 127) {
            cmd_buffer[cmd_index++] = c;
            kprint_char(c, WHITE_COLOR);
        }
    }
}
