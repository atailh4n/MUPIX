/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef ARCH_I386_SERIAL_H
#define ARCH_I386_SERIAL_H

#include <stdint.h>
#include <arch/io.h>


#define COM1 0x3F8

static inline void serial_init()
{
    outb(COM1 + 1, 0x00); // disable interrupts
    outb(COM1 + 3, 0x80); // DLAB on
    outb(COM1 + 0, 0x03); // baud 38400 low
    outb(COM1 + 1, 0x00); // high byte
    outb(COM1 + 3, 0x03); // 8 bits, no parity, 1 stop bit
    outb(COM1 + 2, 0xC7); // FIFO
    outb(COM1 + 4, 0x0B); // IRQs enabled
}

static inline int serial_is_transmit_empty()
{
    return inb(COM1 + 5) & 0x20;
}

static inline void serial_write_char(char c)
{
    while (serial_is_transmit_empty() == 0)
        ;
    outb(COM1, c);
}
static inline int serial_has_data(void)
{
    return (inb(COM1 + 5) & 0x01) != 0;
}

static inline char serial_read_char(void)
{
    while (!serial_has_data())
        ;
    return (char)inb(COM1);
}

#endif /* ARCH_I386_SERIAL_H */
