#ifndef KEYBOARD_H
#define KEYBOARD_H


#ifndef KBD_BUFFER_SIZE
#define KBD_BUFFER_SIZE 128
#endif

#include <arch/idt.h>

extern char kbd_buffer[KBD_BUFFER_SIZE];
extern int kbd_buffer_head;
extern int kbd_buffer_tail;

void keyboard_handler(struct regs *r);
char kbd_getchar();
int keyboard_has_data(void);
char keyboard_read_char(void);

#endif
