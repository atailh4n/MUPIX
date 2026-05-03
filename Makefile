ARCH ?= i386

include arch/$(ARCH)/make.config

CC = gcc
AS = nasm
LD = ld

CFLAGS = $(ARCH_CFLAGS) -Ikernel/include -Ilibc/include $(ARCH_INCLUDE) -Wall -Wextra
ASFLAGS = $(ARCH_ASFLAGS)
LDFLAGS = $(ARCH_LDFLAGS) -T arch/$(ARCH)/linker.ld

USER_CFLAGS = -m32 -fno-stack-protector -fno-builtin -nostdinc -fno-pie -ffreestanding -Ilibc/include
USER_LDFLAGS = -m elf_i386 -T user/user.ld

KERNEL_OBJS = \
	kernel/main.o \
	kernel/panic.o \
	kernel/mm/pmm.o \
	kernel/mm/kmalloc.o \
	kernel/mm/malloc.o \
	kernel/mm/vm.o \
	kernel/mm/sched.o \
	kernel/tty.o \
	kernel/fs/mupixfs.o \
	kernel/process/elf.o \
	libc/src/string.o \
	libc/src/stdlib.o \
	libc/src/syscall.o

# Remove user/shell/shell.o from KERNEL_OBJS - it's not a kernel object anymore
# shell is now a userspace program

OBJS = $(ARCH_OBJS) $(KERNEL_OBJS)

LIBC_USER_OBJS = \
	libc/src/crt0.o \
	libc/src/string.o \
	libc/src/stdlib.o \
	libc/src/syscall.o \
	libc/src/stdio.o \
	libc/src/unistd.o

all: kernel.bin mupixfs.img

kernel.bin: $(OBJS)
	$(LD) $(LDFLAGS) -o $@ $(OBJS)

# Build the initrd image with both init and shell
mupixfs.img: tools/mkmupixfs user/init/init user/shell/shell
	./tools/mkmupixfs $@ user/init/init user/shell/shell

# Build init program
user/init/init: user/init/init.o $(LIBC_USER_OBJS)
	$(LD) $(USER_LDFLAGS) -o $@ $(LIBC_USER_OBJS) user/init/init.o

user/init/init.o: user/init/init.c
	$(CC) $(USER_CFLAGS) -c $< -o $@

# Build shell program
user/shell/shell: user/shell/shell.o $(LIBC_USER_OBJS)
	$(LD) $(USER_LDFLAGS) -o $@ $(LIBC_USER_OBJS) user/shell/shell.o

user/shell/shell.o: user/shell/shell.c
	$(CC) $(USER_CFLAGS) -c $< -o $@

# Build crt0
libc/src/crt0.o: libc/src/crt0.asm
	$(AS) $(ASFLAGS) $< -o $@

# Build mkmupixfs tool
tools/mkmupixfs: tools/mkmupixfs.c
	$(CC) -O2 $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

%.o: %.asm
	$(AS) $(ASFLAGS) $< -o $@

clean:
	rm -f $(OBJS) kernel.bin tools/mkmupixfs mupixfs.img
	rm -f user/init/init user/init/init.o
	rm -f user/shell/shell user/shell/shell.o
	rm -f libc/src/crt0.o

# Phony targets
.PHONY: all clean