#ifndef KEYBOARD_H    /* This is an "include guard" */
#define KEYBOARD_H

unsigned char get_scancode();
void keyboard_handler();
char kbd_getchar();
int kbd_has_char();

#endif
