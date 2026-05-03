#ifndef PANIC_H
#define PANIC_H

/**
 * panic - Halt the kernel with a diagnostic message
 * @msg: The error message to display
 *
 * This function is the last resort when the kernel encounters an
 * unrecoverable error. It disables interrupts, displays a red screen
 * with the error message, and halts the CPU.
 *
 * Context: Can be called from any context, but should be avoided in
 * interrupt handlers if possible.
 */
void panic(const char *msg);

#endif
