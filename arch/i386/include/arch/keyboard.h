#ifndef KEYBOARD_H
#define KEYBOARD_H
#include <arch/idt.h>

extern char kbd_buffer[128];
extern int kbd_buffer_head;
extern int kbd_buffer_tail;

void keyboard_handler(struct regs *r);
char kbd_getchar();
int keyboard_has_data(void);
char keyboard_read_char(void);

#endif
