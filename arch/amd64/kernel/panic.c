// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <kernel/panic.h>
#include <kernel/fb_console.h>
#include <arch/memlayout.h>
#include <arch/serial.h>
#include <arch/vga.h>

#define VGA_PHYS 0xB8000ULL

/* The ordinary console can hold locks and use per-CPU state. These
 * helpers use only the bounded, polling COM1 path, even during SWAPGS. */
static void emergency_puts(const char *s)
{
    while (*s)
        serial_write_char(*s++);
}

static void emergency_hex(uint64_t value)
{
    for (int shift = 60; shift >= 0; shift -= 4)
        serial_write_char("0123456789abcdef"[(value >> shift) & 15]);
}

__attribute__((noreturn, no_stack_protector))
void amd64_fatal_ist(uint64_t vector, uint64_t rip, uint64_t rsp)
{
    emergency_puts(vector == 8 ? "\n[PANIC] #DF" : "\n[PANIC] #MC");
    emergency_puts(" rip=0x");
    emergency_hex(rip);
    emergency_puts(" rsp=0x");
    emergency_hex(rsp);
    emergency_puts("\n");
    for (;;)
        __asm__ volatile("cli; hlt");
}

void arch_panic_prepare(void)
{
    __asm__ volatile("cli");
}

void arch_panic_halt(const char *msg)
{
    if (fb_console_active())
    {
        fb_console_flush();
    }
    else if (vga_is_enabled())
    {
        volatile unsigned char *vga =
            (volatile unsigned char *)phys_to_virt(VGA_PHYS);

        for (int i = 0; i < 80 * 25; i++)
        {
            vga[i * 2] = ' ';
            vga[i * 2 + 1] = (4 << 4) | 0x0F;
        }

        const char *header = "MUPIX KERNEL PANIC (amd64)";
        const char *label = "Error: ";
        const char *halt_msg = "System Halted.";

        for (int i = 0; header[i] != '\0' && (2 + i) < 80; i++)
            vga[(2 * 80 + 2 + i) * 2] = (unsigned char)header[i];
        for (int i = 0; label[i] != '\0' && (2 + i) < 80; i++)
            vga[(4 * 80 + 2 + i) * 2] = (unsigned char)label[i];
        if (msg)
        {
            for (int i = 0; msg[i] != '\0' && (9 + i) < 80; i++)
                vga[(4 * 80 + 9 + i) * 2] = (unsigned char)msg[i];
        }
        for (int i = 0; halt_msg[i] != '\0' && (2 + i) < 80; i++)
            vga[(6 * 80 + 2 + i) * 2] = (unsigned char)halt_msg[i];
    }

    for (;;)
        __asm__ volatile("cli; hlt");
}
