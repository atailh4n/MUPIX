#include "kernel/panic.h"
#include <arch/memlayout.h>
#include <arch/vga.h>
#include <arch/io.h>
#include <kernel/console.h>

/**
 * panic - Unrecoverable kernel error
 * @msg: Error message
 *
 * This function is designed to be as robust as possible. It avoids
 * using any kernel subsystems that might be corrupted (like the heap)
 * and writes directly to the VGA video memory.
 *
 * Context: Any. Disables interrupts immediately.
 */
void panic(const char *msg)
{
    // Disable interrupts immediately to prevent further issues
    asm volatile("cli");

    // Also log to serial for persistence
    console_puts("\n*** KERNEL PANIC: ");
    console_puts(msg);
    console_puts(" ***\n");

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
