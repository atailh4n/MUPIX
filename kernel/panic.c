#include "kernel/panic.h"
#include <kernel/console.h>

/**
 * panic - Unrecoverable kernel error
 * @msg: Error message
 *
 * Arch-independent part: stop the world, print through the console, then
 * let the architecture halt.  The arch hook owns the platform-specific
 * last-resort output so this file never mentions VGA, SBI or a CPU.
 */
void panic(const char *msg)
{
    arch_panic_prepare();

    console_puts("\n*** KERNEL PANIC: ");
    console_puts(msg);
    console_puts(" ***\n");

    arch_panic_halt(msg);
}
