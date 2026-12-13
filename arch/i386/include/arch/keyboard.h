#ifndef KEYBOARD_H
#define KEYBOARD_H


#ifndef KBD_BUFFER_SIZE
#define KBD_BUFFER_SIZE 128
#endif

#include <arch/idt.h>

void keyboard_handler(struct regs *r);
char kbd_getchar();

#endif
