ARCH ?= i386

include arch/$(ARCH)/make.config

CC = gcc
AS = nasm
LD = ld

CFLAGS = $(ARCH_CFLAGS) -Ikernel/include -Ilibc/include $(ARCH_INCLUDE) -Wall -Wextra
ASFLAGS = $(ARCH_ASFLAGS)
LDFLAGS = $(ARCH_LDFLAGS) -T arch/$(ARCH)/linker.ld

KERNEL_OBJS = \
	kernel/main.o \
	kernel/mm/memorymgr.o \
	kernel/tty.o \
	kernel/fs/mupixfs.o \
	kernel/process/elf.o \
	user/shell/shell.o \
	libc/src/string.o \
	libc/src/stdlib.o \
	libc/src/syscall.o

OBJS = $(ARCH_OBJS) $(KERNEL_OBJS)

all: kernel.bin tools/mkmupixfs

kernel.bin: $(OBJS)
	$(LD) $(LDFLAGS) -o $@ $(OBJS)

tools/mkmupixfs: tools/mkmupixfs.c
	$(CC) -O2 $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

%.o: %.asm
	$(AS) $(ASFLAGS) $< -o $@

clean:
	rm -f $(OBJS) kernel.bin tools/mkmupixfs
