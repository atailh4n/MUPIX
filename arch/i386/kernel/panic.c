// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/panic.h>
#include <arch/memlayout.h>
#include <arch/vga.h>

/*
 * i386 halt path: the same red VGA screen and hlt loop the monolithic
 * panic used to draw, kept here so the generic panic stays platform-free
 * and i386 behaviour is unchanged.
 */

void arch_panic_prepare(void)
{
    asm volatile("cli");
}

void arch_panic_halt(const char *msg)
{
    unsigned char *vga_buffer = (unsigned char *)phys_to_virt(VGA_PHYS);

    // Clear screen with red background
    for (int i = 0; i < 80 * 25; i++)
    {
        vga_buffer[i * 2] = ' ';
        // 0x4 is red background, 0xF is white foreground
        vga_buffer[i * 2 + 1] = (4 << 4) | 0x0F;
    }

    const char *header = "MUPIX KERNEL PANIC";
    const char *msg_label = "Error: ";
    const char *halt_msg = "System Halted.";

    // Simple direct VGA print function for use within panic
    int x = 2, y = 2;

    // Print Header
    for (int i = 0; header[i] != '\0'; i++)
    {
        vga_buffer[(y * 80 + x + i) * 2] = header[i];
    }

    y = 4;
    // Print Error Label
    for (int i = 0; msg_label[i] != '\0'; i++)
    {
        vga_buffer[(y * 80 + x + i) * 2] = msg_label[i];
    }

    // Print Message
    for (int i = 0; msg[i] != '\0'; i++)
    {
        vga_buffer[(y * 80 + x + 7 + i) * 2] = msg[i];
    }

    y = 6;
    // Print Halt Message
    for (int i = 0; halt_msg[i] != '\0'; i++)
    {
        vga_buffer[(y * 80 + x + i) * 2] = halt_msg[i];
    }

    // Halt the CPU
    asm volatile("hlt");
    for (;;)
    {
        asm volatile("nop");
    }
}
