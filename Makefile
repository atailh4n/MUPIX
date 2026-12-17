# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# MUPIX Build System
# Primary architecture target (can be overridden: make ARCH=i386)
ARCH ?= i386
ENABLE_KMSG ?= 1
ENABLE_EXEC_TRACE ?= 0
ENABLE_EXIT_TRACE ?= 0
ENABLE_DAG_DEMO ?= 0
ENABLE_DISPLAY_DEMO ?= 0
# The kernel keeps the NIC on i386/amd64 (netsrv cannot drive virtio-pci
# from ring 3); on riscv64 the user-space network server owns it.  See
# kernel/include/kernel/config.h.
ENABLE_KERNEL_NET ?= $(if $(filter i386 amd64,$(ARCH)),1,0)
BUILD_DIR ?= build

include arch/$(ARCH)/make.config

# Toolchain
CC      = clang
AS      = nasm
LD      = ld.lld
HOSTCC  = clang

# Optional alternate C compiler for the userland programs only.  The
# default is the normal compiler, so the clang build is unchanged.  TinyCC
# is supported as a proof-of-concept on i386:
#   make ARCH=i386 USER_CC=tcc TCC_DIR=build/tools/tcc
# The libc objects and crt0 stay on clang/NASM: tcc cannot parse
# libc/include/stdarg.h (__builtin_va_list), and crt0 is NASM.
USER_CC ?= $(CC)
TCC_DIR ?= build/tools/tcc

# Cross-compilation target for kernel/userspace.  riscv64 carries its
# --target in ARCH_CFLAGS (see arch/riscv64/make.config).
ifeq ($(ARCH),i386)
TARGET  = --target=i386-elf
else
TARGET  =
endif

# Kernel compilation flags
# ENABLE_EXEC_TRACE / ENABLE_EXIT_TRACE (default 0) bring back the kernel
# exec-failure and process-exit lines for debugging; see kernel/config.h.
CFLAGS   = $(ARCH_CFLAGS)
CFLAGS += -DCONFIG_KMSG=$(ENABLE_KMSG) -DCONFIG_EXEC_TRACE=$(ENABLE_EXEC_TRACE) -DCONFIG_EXIT_TRACE=$(ENABLE_EXIT_TRACE) \
          -DCONFIG_DAG_DEMO=$(ENABLE_DAG_DEMO) -DCONFIG_DISPLAY_DEMO=$(ENABLE_DISPLAY_DEMO) \
          -DCONFIG_KERNEL_NET=$(ENABLE_KERNEL_NET) \
          -Ikernel/include -Ilibc/include $(ARCH_INCLUDE) -Wall -Wextra $(TARGET)
ASFLAGS  = $(ARCH_ASFLAGS)
LDFLAGS  = $(ARCH_LDFLAGS) -T arch/$(ARCH)/linker.ld

# Userspace compilation flags (freestanding, in-tree libc).  The arch
# make.config owns them: i386 builds ILP32 with user/user.ld, riscv64
# builds RV64GC ELF64 with user/user64.ld.
USER_CFLAGS   = $(ARCH_USER_CFLAGS) -DCONFIG_DISPLAY_DEMO=$(ENABLE_DISPLAY_DEMO)
USER_LDFLAGS  = $(ARCH_USER_LDFLAGS)

# Alternate userland compiler selection.  USER_CFLAGS_EFF/USER_DEPFLAGS
# expand to the historical values when USER_CC is the default compiler.
USER_CC_CMD = $(USER_CC)
ifeq ($(USER_CC),tcc)
USER_CC_CMD = $(or $(wildcard $(TCC_DIR)/i386-tcc),tcc)
endif
USER_CFLAGS_EFF = $(USER_CFLAGS)
USER_DEPFLAGS   = $(DEPFLAGS)
ifneq ($(findstring tcc,$(USER_CC_CMD)),)
ifneq ($(ARCH),i386)
$(error USER_CC=tcc is only supported for ARCH=i386)
endif
# tcc rejects the clang freestanding flags and predates the compiler type
# macros used by libc/include/stdint.h, so supply those on the command line.
# -m32 makes a native tcc defer to its i386 cross compiler.
TCC_TYPE_DEFS = \
	-D__INT8_TYPE__="signed char" \
	-D__UINT8_TYPE__="unsigned char" \
	-D__INT16_TYPE__=short \
	-D__UINT16_TYPE__="unsigned short" \
	-D__INT32_TYPE__=int \
	-D__UINT32_TYPE__="unsigned int" \
	-D__INT64_TYPE__="long long" \
	-D__UINT64_TYPE__="unsigned long long" \
	-D__INTPTR_TYPE__=int \
	-D__UINTPTR_TYPE__="unsigned int"
USER_CFLAGS_EFF = -B$(TCC_DIR) -m32 -Ilibc/include $(TCC_TYPE_DEFS)
USER_DEPFLAGS   =
endif

# Host tool flags
HOST_CFLAGS   = -O2 -Wall -Wextra

# Dependency tracking flags
DEPFLAGS = -MMD -MP -MF $(@:.o=.d)

# Architecture-specific objects (source-relative).  The top-level Makefile
# is the single source of truth for these lists; arch/$(ARCH)/make.config
# only carries compiler/linker flags.
ifeq ($(ARCH),i386)
ARCH_OBJS = \
	arch/i386/boot/boot.o \
	arch/i386/boot/vectors.o \
	arch/i386/boot/syscall_entry.o \
	arch/i386/boot/switch.o \
	arch/i386/boot/ap_trampoline.o \
	arch/i386/boot/usercopy.o \
	arch/i386/kernel/arch_init.o \
	arch/i386/kernel/percpu.o \
	arch/i386/kernel/time.o \
	arch/i386/kernel/gdt.o \
	arch/i386/kernel/tls.o \
	arch/i386/kernel/idt.o \
	arch/i386/kernel/paging.o \
	arch/i386/kernel/mmio.o \
	arch/i386/kernel/smp.o \
	arch/i386/kernel/syscall.o \
	arch/i386/kernel/task.o \
	arch/i386/kernel/elf32.o \
	arch/i386/kernel/console.o \
	arch/i386/kernel/fb.o \
	arch/i386/kernel/panic.o \
	arch/i386/acpi/acpi.o \
	arch/i386/apic/apic.o \
	arch/i386/apic/lapic.o \
	arch/i386/apic/ioapic.o \
	arch/i386/drivers/vga.o \
	arch/i386/drivers/keyboard.o \
	arch/i386/drivers/ata.o \
	arch/i386/drivers/pci.o \
	arch/i386/drivers/virtio_gpu.o \
	arch/i386/drivers/virtio_net.o \
	arch/i386/multiboot/multiboot.o
else ifeq ($(ARCH),amd64)
ARCH_OBJS = \
	arch/amd64/boot/boot.o \
	arch/amd64/boot/vectors.o \
	arch/amd64/boot/syscall_entry.o \
	arch/amd64/boot/switch.o \
	arch/amd64/boot/ap_trampoline.o \
	arch/amd64/boot/usercopy.o \
	arch/amd64/kernel/arch_init.o \
	arch/amd64/kernel/percpu.o \
	arch/amd64/kernel/time.o \
	arch/amd64/kernel/gdt.o \
	arch/amd64/kernel/idt.o \
	arch/amd64/kernel/paging.o \
	arch/amd64/kernel/mmio.o \
	arch/amd64/kernel/smp.o \
	arch/amd64/kernel/syscall.o \
	arch/amd64/kernel/task.o \
	arch/amd64/kernel/elf64.o \
	arch/amd64/kernel/console.o \
	arch/amd64/kernel/fb.o \
	arch/amd64/kernel/panic.o \
	arch/amd64/acpi/acpi.o \
	arch/amd64/apic/apic.o \
	arch/amd64/apic/lapic.o \
	arch/amd64/apic/ioapic.o \
	arch/amd64/drivers/vga.o \
	arch/amd64/drivers/keyboard.o \
	arch/amd64/drivers/ata.o \
	arch/amd64/drivers/pci.o \
	arch/amd64/drivers/virtio_gpu.o \
	arch/amd64/drivers/virtio_net.o \
	arch/amd64/multiboot/multiboot2.o
else ifeq ($(ARCH),riscv64)
# Minimal bring-up kernel: boot, paging, console, SBI, FDT, timer,
# traps and main only.
ARCH_OBJS = \
	arch/riscv64/boot/head.o \
	arch/riscv64/kernel/paging.o \
	arch/riscv64/kernel/main.o \
	arch/riscv64/kernel/console.o \
	arch/riscv64/kernel/time.o \
	arch/riscv64/kernel/percpu.o \
	arch/riscv64/kernel/smp.o \
	arch/riscv64/kernel/switch.o \
	arch/riscv64/kernel/task.o \
	arch/riscv64/kernel/user.o \
	arch/riscv64/kernel/panic.o \
	arch/riscv64/kernel/sbi.o \
	arch/riscv64/kernel/timer.o \
	arch/riscv64/kernel/trap.o \
	arch/riscv64/kernel/trap_entry.o \
	arch/riscv64/kernel/usercopy.o \
	arch/riscv64/kernel/syscall.o \
	arch/riscv64/drivers/virtio_mmio.o \
	arch/riscv64/drivers/virtio_blk.o \
	arch/riscv64/drivers/virtio_input.o \
	arch/riscv64/drivers/virtio_gpu.o \
	arch/riscv64/drivers/virtio_net.o \
	arch/riscv64/drivers/pci.o
endif

# Generic network stack: Ethernet/ARP/IPv4/ICMP/UDP plus the DNS stub
# resolver.  Arch-independent, shared by both kernel builds and compiled
# directly by the host test suite.
NET_OBJS = \
	kernel/net/net.o \
	kernel/net/ethernet.o \
	kernel/net/arp.o \
	kernel/net/ipv4.o \
	kernel/net/icmp.o \
	kernel/net/udp.o \
	kernel/net/tcp.o \
	kernel/net/dns.o

# Shared virtio transports and device cores (kernel/virtio/).  They are
# architecture-independent above the hooks each arch provides in
# arch/$(ARCH)/include/arch/, so both kernel builds link them.
VIRTIO_OBJS = \
	kernel/virtio/virtio_pci.o \
	kernel/virtio/virtio_net.o

# Generic kernel objects (source-relative).  The generic kernel is
# i386-coupled today, so the riscv64 build keeps its own list below.
ifeq ($(ARCH),i386)
KERNEL_OBJS = \
	kernel/main.o \
	kernel/panic.o \
	kernel/mm/pmm.o \
	kernel/mm/kmalloc.o \
	kernel/mm/vm.o \
	kernel/mm/vma.o \
	kernel/mm/user_vm.o \
	kernel/mm/sched.o \
	kernel/process/process.o \
	kernel/time/time_math.o \
	kernel/time/timekeeper.o \
	$(if $(filter 1,$(ENABLE_DAG_DEMO)),kernel/dag/dag.o kernel/dag/dag_run.o) \
	kernel/exec/auxv.o \
	kernel/random/random.o \
	kernel/object/object.o \
	kernel/object/service.o \
	kernel/device/device.o \
	kernel/ipc/ipc.o \
	kernel/ipc/pipe.o \
	kernel/ipc/futex.o \
	kernel/mm/shmem.o \
	kernel/display/display.o \
	kernel/block/block.o \
	kernel/block/partition.o \
	kernel/console/console.o \
	kernel/console/console_obj.o \
	kernel/console/fb_console.o \
	kernel/drivers/fb.o \
	kernel/gpu/virtio_gpu.o \
	libc/src/font8x8.o \
	kernel/syscall/syscall.o \
	kernel/syscall/errno.o \
	kernel/utility/int64_div.o \
	$(if $(filter 1,$(ENABLE_KMSG)),kernel/utility/kmsg.o) \
	kernel/acpi/acpi_aml.o \
	kernel/acpi/acpi_madt.o \
	kernel/fs/mupixfs.o \
	kernel/fs/fat32.o \
	kernel/fs/fat32_vfs.o \
	kernel/fs/vfs.o \
	kernel/fs/fd.o \
	kernel/fs/boot_selftest.o \
	libc/src/string.o \
	libc/src/stdlib.o \
	libc/src/syscall.o \
	kernel/pci/pci.o \
	$(VIRTIO_OBJS) \
	$(NET_OBJS)
else ifeq ($(ARCH),amd64)
KERNEL_OBJS = \
	kernel/main.o \
	kernel/panic.o \
	kernel/mm/pmm.o \
	kernel/mm/kmalloc.o \
	kernel/mm/memmap.o \
	kernel/mm/vma.o \
	kernel/mm/user_vm.o \
	kernel/mm/sched.o \
	kernel/process/process.o \
	kernel/time/time_math.o \
	kernel/time/timekeeper.o \
	$(if $(filter 1,$(ENABLE_DAG_DEMO)),kernel/dag/dag.o kernel/dag/dag_run.o) \
	kernel/exec/auxv.o \
	kernel/random/random.o \
	kernel/object/object.o \
	kernel/object/service.o \
	kernel/device/device.o \
	kernel/ipc/ipc.o \
	kernel/ipc/pipe.o \
	kernel/ipc/futex.o \
	kernel/mm/shmem.o \
	kernel/display/display.o \
	kernel/block/block.o \
	kernel/block/partition.o \
	kernel/console/console.o \
	kernel/console/console_obj.o \
	kernel/console/fb_console.o \
	kernel/drivers/fb.o \
	kernel/gpu/virtio_gpu.o \
	libc/src/font8x8.o \
	kernel/syscall/syscall.o \
	kernel/syscall/errno.o \
	$(if $(filter 1,$(ENABLE_KMSG)),kernel/utility/kmsg.o) \
	kernel/acpi/acpi_aml.o \
	kernel/acpi/acpi_madt.o \
	kernel/fs/mupixfs.o \
	kernel/fs/fat32.o \
	kernel/fs/fat32_vfs.o \
	kernel/fs/vfs.o \
	kernel/fs/fd.o \
	kernel/fs/boot_selftest.o \
	libc/src/string.o \
	libc/src/stdlib.o \
	kernel/pci/pci.o \
	$(VIRTIO_OBJS) \
	$(NET_OBJS)
else
# riscv64: generic kernel core plus the object manager, the VFS/fd layer
# the two filesystems and the riscv64 ELF64 loader.
KERNEL_OBJS = \
	kernel/main.o \
	kernel/panic.o \
	kernel/mm/pmm.o \
	kernel/mm/kmalloc.o \
	kernel/mm/memmap.o \
	kernel/mm/vma.o \
	kernel/mm/user_vm.o \
	kernel/mm/sched.o \
	kernel/process/process.o \
	kernel/time/time_math.o \
	kernel/time/timekeeper.o \
	$(if $(filter 1,$(ENABLE_DAG_DEMO)),kernel/dag/dag.o kernel/dag/dag_run.o) \
	kernel/exec/auxv.o \
	kernel/random/random.o \
	kernel/object/object.o \
	kernel/object/service.o \
	kernel/device/device.o \
	kernel/ipc/ipc.o \
	kernel/ipc/pipe.o \
	kernel/ipc/futex.o \
	kernel/mm/shmem.o \
	kernel/display/display.o \
	kernel/block/block.o \
	kernel/block/partition.o \
	kernel/console/console.o \
	kernel/console/console_obj.o \
	kernel/console/fb_console.o \
	kernel/drivers/fb.o \
	kernel/gpu/virtio_gpu.o \
	libc/src/font8x8.o \
	kernel/syscall/syscall.o \
	kernel/syscall/errno.o \
	kernel/input/keymap.o \
	kernel/fdt/fdt.o \
	kernel/fs/mupixfs.o \
	kernel/fs/fat32.o \
	kernel/fs/fat32_vfs.o \
	kernel/fs/vfs.o \
	kernel/fs/fd.o \
	kernel/fs/boot_selftest.o \
	arch/riscv64/kernel/elf64.o \
	libc/src/string.o \
	libc/src/stdlib.o \
	kernel/pci/pci.o \
	$(VIRTIO_OBJS) \
	$(NET_OBJS)
endif

OBJS = $(ARCH_OBJS) $(KERNEL_OBJS)

# Userspace libc objects (source-relative).  The startup and syscall
# entry are the only arch-specific pieces: NASM crt0/int 0x80 on i386,
# GAS crt0/ecall on riscv64.
ifeq ($(ARCH),i386)
LIBC_CRT0    = libc/src/crt0.o
LIBC_SYSCALL = libc/src/syscall.o
else ifeq ($(ARCH),amd64)
LIBC_CRT0    = libc/src/crt0_amd64.o
LIBC_SYSCALL = libc/src/syscall_amd64.o
else
LIBC_CRT0    = libc/src/crt0_riscv.o
LIBC_SYSCALL = libc/src/syscall_riscv.o
endif

LIBC_USER_OBJS = \
	$(LIBC_CRT0) \
	libc/src/string.o \
	libc/src/stdlib.o \
	libc/src/heap.o \
	libc/src/stack_chk.o \
	libc/src/font8x8.o \
	$(LIBC_SYSCALL) \
	libc/src/errno.o \
	libc/src/stdio.o \
	libc/src/unistd.o \
	libc/src/time.o \
	libc/src/mman.o \
	libc/src/net.o \
	libc/src/device.o \
	libc/src/display.o \
	libc/src/blockclient.o \
	libc/src/fsclient.o \
	libc/src/procclient.o \
	libc/src/netclient.o

# Userspace programs (source-relative).  dispsrv is the display server,
# term its demo client; both link the shared displib objects below.
USER_PROGRAMS_SRC = user/init/init user/shell/shell user/dmesg/dmesg user/ps/ps user/mem/mem \
	user/ls/ls user/cat/cat user/id/id user/ed/ed user/install/install \
	user/dispsrv/dispsrv user/term/term \
	user/thtest/thtest user/tlstest/tlstest user/futextest/futextest user/ping/ping \
	user/httpget/httpget user/consrv/consrv user/eptest/eptest \
	user/devtest/devtest user/blksrv/blksrv user/blktest/blktest \
	user/fssrv/fssrv user/fstest/fstest user/netsrv/netsrv \
	user/nettest/nettest user/procsrv/procsrv user/kill/kill \
	user/svctest/svctest

# Build-tree paths
BARCH      = $(BUILD_DIR)/$(ARCH)
BUILD_OBJS = $(addprefix $(BARCH)/, $(OBJS))

# The network server compiles the real kernel network stack into user
# space (see the rules below): the same sources the kernel links.
NETSRV_NET_SRCS = net ethernet arp ipv4 icmp udp tcp dns
NETSRV_NET_OBJS = $(addprefix $(BARCH)/user/netsrv/netstack_,$(addsuffix .o,$(NETSRV_NET_SRCS)))

# On i386 the user libc objects are the same objects the kernel links
# (ILP32, no ABI split).  riscv64 builds the userland as lp64d while the
# kernel is lp64, so its libc objects need a separate build directory:
# linking objects with different RISC-V float ABIs is an lld error.
ifeq ($(ARCH),i386)
BUILD_LIBC = $(addprefix $(BARCH)/, $(LIBC_USER_OBJS))
else
USER_LIBC_BUILD = $(BARCH)/userlibc
BUILD_LIBC = $(addprefix $(USER_LIBC_BUILD)/, $(LIBC_USER_OBJS))
endif

BUILD_USER = $(addprefix $(BARCH)/, $(USER_PROGRAMS_SRC))
BUILD_MK   = $(BUILD_DIR)/host/mkmupixfs
# It's not a kernel/init ram fs, it's THE kernel/init ram fs.
KERNEL_BIN = $(BARCH)/kernel.bin
INITRD     = $(BARCH)/mupixfs.img

# riscv64 embedded initrd.  It packs the real riscv64 userland (the same
# sources as i386: init, shell, ps, mem, dmesg) plus the data files the
# boot VFS self-test still checks.  The image is embedded in the kernel
# binary as a const array in .rodata; see arch/riscv64/include/
# arch/initrd.h and the rules below.
R64_INITRD_DIR     = $(BARCH)/initrd
R64_INITRD_HELLO   = $(R64_INITRD_DIR)/hello.txt
R64_INITRD_LONG    = $(R64_INITRD_DIR)/a-rather-long-file-name-from-the-initrd.txt
R64_INITRD_PATTERN = $(R64_INITRD_DIR)/pattern.bin
R64_INITRD_FILES   = $(R64_INITRD_HELLO) $(R64_INITRD_LONG) $(R64_INITRD_PATTERN)
R64_INITRD_IMG     = $(R64_INITRD_DIR)/mupixfs.img
R64_INITRD_SRC     = $(BARCH)/embedded_initrd.c
R64_INITRD_OBJ     = $(BARCH)/embedded_initrd.o
# Extra files packed into the riscv64 initrd.  Empty for a normal build;
# the musl port (musl/build.sh) passes its example binaries here.
R64_EXTRA_INITRD   ?=

# Extra files packed into the i386 MUPIXFS initrd (same idea: the musl
# port passes its example binaries here).
I386_EXTRA_INITRD  ?=

ifeq ($(ARCH),riscv64)
BUILD_OBJS += $(R64_INITRD_OBJ)
endif

DEPFILES = $(BUILD_OBJS:.o=.d) $(BUILD_LIBC:.o=.d) $(addsuffix .d,$(BUILD_USER)) \
	$(NETSRV_NET_OBJS:.o=.d) \
	$(BARCH)/user/shell/line.d $(BARCH)/user/shell/parse.d $(BARCH)/user/shell/exec.d \
	$(BARCH)/user/ping/ping.d \
	$(BARCH)/user/proctest/proctest.d \
	$(BARCH)/user/blksrv/ata.d $(BARCH)/user/blksrv/virtio_blk.d \
	$(BARCH)/user/fssrv/fat32.d $(BARCH)/user/fssrv/block.d \
	$(BARCH)/user/displib/displib.d $(BARCH)/user/displib/disp_draw.d

# Default target.  No root symlinks: the tree stays source-only, and every
# consumer (run targets, scripts, tests) uses the build/ paths directly.
ifeq ($(ARCH),riscv64)
# Kernel with the embedded initrd (userland is packed into it).
all: $(KERNEL_BIN)
else
all: $(KERNEL_BIN) $(INITRD)

# Versions.  The kernel version and codename are defined once in
# kernel/include/kernel/version.h; the ABI version lives in sdk/VERSION.
# PROGRAM_VERSIONS is the per-program table (name:version) printed by
# `make version`.
MUPIX_VERSION  := $(shell awk '/#define MUPIX_VERSION_(MAJOR|MINOR|PATCH)/ {printf "%s%s", sep, $$3; sep="."}' kernel/include/kernel/version.h)
MUPIX_CODENAME := $(shell sed -n 's/.*#define MUPIX_CODENAME "\(.*\)"/\1/p' kernel/include/kernel/version.h)
PROGRAM_VERSIONS = init:0.1 shell:0.2 ls:0.1 cat:0.1 id:0.1 ed:0.1 \
	install:0.1 dispsrv:0.1 term:0.1 thtest:0.1 futextest:0.1 \
	ping:0.1 httpget:0.1 consrv:0.1 eptest:0.1 devtest:0.1 \
	blksrv:0.1 blktest:0.1 fssrv:0.1 fstest:0.1 netsrv:0.1 nettest:0.1 \
	procsrv:0.1 kill:0.1 svctest:0.1

version:
	@echo "MUPIX $(MUPIX_VERSION) \"$(MUPIX_CODENAME)\""
	@echo "ABI   $(shell cat sdk/VERSION 2>/dev/null || echo unknown)"
	@echo "programs:"
	@for p in $(PROGRAM_VERSIONS); do \
		printf "  %-12s %s\n" "$${p%%:*}" "$${p##*:}"; \
	done

endif

# Kernel binary
$(KERNEL_BIN): $(BUILD_OBJS) arch/$(ARCH)/linker.ld
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -o $@ $(BUILD_OBJS)

# Initrd image
$(INITRD): $(BUILD_MK) $(BUILD_USER) $(if $(filter i386,$(ARCH)),$(I386_EXTRA_INITRD))
	@mkdir -p $(dir $@)
	$(BUILD_MK) $@ $(BUILD_USER) $(if $(filter i386,$(ARCH)),$(I386_EXTRA_INITRD))

# Throwaway initrd for the process-server test (scripts/run_proctest.sh):
# the normal userland plus proctest, which never ships in the real image.
proctest-initrd: $(BUILD_MK) $(BUILD_USER) $(BARCH)/user/proctest/proctest
	@mkdir -p $(dir $(BARCH)/proctest.img)
	$(BUILD_MK) $(BARCH)/proctest.img $(BUILD_USER) $(BARCH)/user/proctest/proctest

# Host tool
$(BUILD_MK): tools/mkmupixfs.c
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) $< -o $@

# riscv64 initrd payload.  The contents are part of the boot VFS self-test
# contract (arch/riscv64/kernel/main.c): keep the two in sync.
$(R64_INITRD_HELLO):
	@mkdir -p $(dir $@)
	@printf 'Hello from the embedded MUPIXFS on riscv64\n' > $@

$(R64_INITRD_LONG):
	@mkdir -p $(dir $@)
	@printf 'The long name survives MUPIXFS entry packing.\n' > $@

# ~40 KiB deterministic binary pattern: one full 0..255 cycle per 256 bytes.
# LC_ALL=C keeps awk's %c single-byte for values above 127.
$(R64_INITRD_PATTERN):
	@mkdir -p $(dir $@)
	@LC_ALL=C awk 'BEGIN { for (i = 0; i < 40960; i++) printf "%c", i % 256 }' > $@

$(R64_INITRD_IMG): $(BUILD_MK) $(R64_INITRD_FILES) $(BUILD_USER) $(R64_EXTRA_INITRD)
	@mkdir -p $(dir $@)
	$(BUILD_MK) $@ $(R64_INITRD_FILES) $(BUILD_USER) $(R64_EXTRA_INITRD)

# Embed the image as a const array in a dedicated read-only input section.
# xxd -i emits the bytes; sed renames the symbols and moves the array into
# .rodata.embedded_initrd, which the riscv64 linker script folds into
# .rodata (mapped R, never W).  The base pointer is therefore a kernel
# virtual address, exactly what mupixfs_init() needs.
$(R64_INITRD_SRC): $(R64_INITRD_IMG)
	@mkdir -p $(dir $@)
	@xxd -i $< | sed \
		-e 's/^unsigned char .*\[\] =/const unsigned char embedded_initrd[] __attribute__((section(".rodata.embedded_initrd"), aligned(16))) =/' \
		-e 's/^unsigned int .*_len =/const unsigned int embedded_initrd_len =/' > $@

$(R64_INITRD_OBJ): $(R64_INITRD_SRC)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Userspace program linking.  The linker script is arch-specific (ELF32
# i386 vs ELF64 riscv64 with __global_pointer$).
ifeq ($(ARCH),i386)
USER_LDSCRIPT = user/user.ld
else ifeq ($(ARCH),amd64)
USER_LDSCRIPT = user/user_amd64.ld
else
USER_LDSCRIPT = user/user64.ld
endif

$(BARCH)/user/init/init: $(BARCH)/user/init/init.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

SHELL_OBJS = $(BARCH)/user/shell/shell.o $(BARCH)/user/shell/line.o \
	$(BARCH)/user/shell/parse.o $(BARCH)/user/shell/exec.o

$(BARCH)/user/shell/shell: $(SHELL_OBJS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(SHELL_OBJS)

$(BARCH)/user/dmesg/dmesg: $(BARCH)/user/dmesg/dmesg.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/ps/ps: $(BARCH)/user/ps/ps.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/mem/mem: $(BARCH)/user/mem/mem.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/ls/ls: $(BARCH)/user/ls/ls.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/cat/cat: $(BARCH)/user/cat/cat.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/id/id: $(BARCH)/user/id/id.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/ed/ed: $(BARCH)/user/ed/ed.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/install/install: $(BARCH)/user/install/install.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/thtest/thtest: $(BARCH)/user/thtest/thtest.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/tlstest/tlstest: $(BARCH)/user/tlstest/tlstest.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/futextest/futextest: $(BARCH)/user/futextest/futextest.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/ping/ping: $(BARCH)/user/ping/ping.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/httpget/httpget: $(BARCH)/user/httpget/httpget.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/consrv/consrv: $(BARCH)/user/consrv/consrv.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/eptest/eptest: $(BARCH)/user/eptest/eptest.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/devtest/devtest: $(BARCH)/user/devtest/devtest.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

# The block server links only its own architecture's disk backend: ATA PIO
# on i386/amd64, virtio-blk on riscv64 (see user/blksrv/dev.h).
ifneq ($(filter i386 amd64,$(ARCH)),)
BLKSRV_BACKEND = $(BARCH)/user/blksrv/ata.o
else
BLKSRV_BACKEND = $(BARCH)/user/blksrv/virtio_blk.o
endif

$(BARCH)/user/blksrv/blksrv: $(BARCH)/user/blksrv/blksrv.o $(BLKSRV_BACKEND) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(BARCH)/user/blksrv/blksrv.o $(BLKSRV_BACKEND)

$(BARCH)/user/blktest/blktest: $(BARCH)/user/blktest/blktest.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

# Display library: shared by the display server and its clients.  The
# headers live next to the sources, so the user include path adds
# -Iuser/displib for these objects and programs.
DISPLIB_OBJS = $(BARCH)/user/displib/displib.o \
	$(BARCH)/user/displib/disp_draw.o

$(BARCH)/user/displib/displib.o: user/displib/displib.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -Iuser/displib $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/displib/disp_draw.o: user/displib/disp_draw.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -Iuser/displib $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/dispsrv/dispsrv.o: user/dispsrv/dispsrv.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -Iuser/displib $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/term/term.o: user/term/term.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -Iuser/displib $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/dispsrv/dispsrv: $(BARCH)/user/dispsrv/dispsrv.o $(DISPLIB_OBJS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(DISPLIB_OBJS) $<

$(BARCH)/user/term/term: $(BARCH)/user/term/term.o $(DISPLIB_OBJS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(DISPLIB_OBJS) $<

# Assembly compilation (NASM, x86 only)
$(BARCH)/%.o: %.asm
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $< -o $@

# Preprocessed assembly (.S) goes through the C compiler; NASM cannot
# assemble RISC-V.
$(BARCH)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# C compilation with dependency generation
$(BARCH)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

# Userspace C compilation with dependency generation
$(BARCH)/user/init/init.o: user/init/init.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/shell/shell.o: user/shell/shell.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/shell/line.o: user/shell/line.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/shell/parse.o: user/shell/parse.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/shell/exec.o: user/shell/exec.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/dmesg/dmesg.o: user/dmesg/dmesg.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/ps/ps.o: user/ps/ps.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/mem/mem.o: user/mem/mem.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/ls/ls.o: user/ls/ls.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/cat/cat.o: user/cat/cat.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/id/id.o: user/id/id.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/ed/ed.o: user/ed/ed.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/install/install.o: user/install/install.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/thtest/thtest.o: user/thtest/thtest.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/tlstest/tlstest.o: user/tlstest/tlstest.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/futextest/futextest.o: user/futextest/futextest.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/ping/ping.o: user/ping/ping.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/httpget/httpget.o: user/httpget/httpget.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/consrv/consrv.o: user/consrv/consrv.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/eptest/eptest.o: user/eptest/eptest.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/devtest/devtest.o: user/devtest/devtest.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/blksrv/blksrv.o: user/blksrv/blksrv.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/blksrv/ata.o: user/blksrv/ata.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/blksrv/virtio_blk.o: user/blksrv/virtio_blk.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/blktest/blktest.o: user/blktest/blktest.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

# The filesystem server compiles the real FAT32 core and the block layer for
# user space.  Both are generic C (no arch headers); -Ikernel/include is what
# makes <kernel/fat32.h> and <kernel/block.h> reachable next to the in-tree
# libc.  The block device's read/write are provided by the block client.
$(BARCH)/user/fssrv/fat32.o: kernel/fs/fat32.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -Ikernel/include $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/fssrv/block.o: kernel/block/block.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -Ikernel/include $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/fssrv/fssrv.o: user/fssrv/fssrv.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -Ikernel/include $(USER_DEPFLAGS) -c $< -o $@

FSSRV_OBJS = $(BARCH)/user/fssrv/fssrv.o $(BARCH)/user/fssrv/fat32.o \
	$(BARCH)/user/fssrv/block.o

$(BARCH)/user/fssrv/fssrv: $(FSSRV_OBJS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(FSSRV_OBJS)

$(BARCH)/user/fstest/fstest.o: user/fstest/fstest.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/fstest/fstest: $(BARCH)/user/fstest/fstest.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

# The network server runs the real generic network stack (kernel/net/*.c)
# in ring 3.  Those sources are arch-free C; -Ikernel/include makes
# <kernel/net.h> reachable next to the in-tree libc.  The stack's clock and
# randomness hooks are provided by netsrv.c.
$(BARCH)/user/netsrv/netstack_%.o: kernel/net/%.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -Ikernel/include $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/netsrv/netsrv.o: user/netsrv/netsrv.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -Ikernel/include $(USER_DEPFLAGS) -c $< -o $@

# The stack defines net_ping()/net_ticks(), which the libc's temporary net_*
# syscall wrappers also define: the server links everything except
# libc/src/net.o (it talks to the NIC, not to the kernel network syscalls).
$(BARCH)/user/netsrv/netsrv: $(BARCH)/user/netsrv/netsrv.o $(NETSRV_NET_OBJS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(filter-out %/libc/src/net.o,$(BUILD_LIBC)) \
		$(BARCH)/user/netsrv/netsrv.o $(NETSRV_NET_OBJS)

$(BARCH)/user/nettest/nettest.o: user/nettest/nettest.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/nettest/nettest: $(BARCH)/user/nettest/nettest.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/procsrv/procsrv.o: user/procsrv/procsrv.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/procsrv/procsrv: $(BARCH)/user/procsrv/procsrv.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/kill/kill.o: user/kill/kill.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/kill/kill: $(BARCH)/user/kill/kill.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/svctest/svctest.o: user/svctest/svctest.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/svctest/svctest: $(BARCH)/user/svctest/svctest.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

# proctest is not part of USER_PROGRAMS_SRC: it only ever goes into the
# throwaway initrd of the process-server test.
$(BARCH)/user/proctest/proctest.o: user/proctest/proctest.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/proctest/proctest: $(BARCH)/user/proctest/proctest.o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

# crt0 assembly (GAS .S compiled via clang, no NASM required)
$(BARCH)/libc/src/crt0.o: libc/src/crt0.S
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(TARGET) -c $< -o $@

# riscv64 userlibc: startup, syscall entry and the C sources, all built
# with the userland flags (lp64d) in the dedicated directory.
$(USER_LIBC_BUILD)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(USER_LIBC_BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(DEPFLAGS) -c $< -o $@

# Include generated dependencies
-include $(DEPFILES)

# Clean generated files only
clean:
	rm -rf $(BUILD_DIR)
	rm -f kernel.bin mupixfs.img

# Distclean: clean + remove generated ISO
distclean: clean
	rm -f mupix.iso

# Run in QEMU
ifeq ($(ARCH),riscv64)
run: all
	qemu-system-riscv64 -M virt -m 128M -nographic -kernel $(KERNEL_BIN)

run-headless: all
	qemu-system-riscv64 -M virt -m 128M -nographic -kernel $(KERNEL_BIN)
else ifeq ($(ARCH),amd64)
# UEFI firmware: Debian ships one combined OVMF.fd, Fedora (and others)
# a read-only OVMF_CODE.fd plus a writable OVMF_VARS.fd template that must
# be copied once per boot image.  Both layouts are detected here.
OVMF_COMBINED := $(firstword $(wildcard /usr/share/ovmf/OVMF.fd /usr/share/OVMF/OVMF.fd))
OVMF_CODE     := $(firstword $(wildcard /usr/share/OVMF/OVMF_CODE.fd /usr/share/ovmf/OVMF_CODE.fd))
OVMF_VARS     := $(firstword $(wildcard /usr/share/OVMF/OVMF_VARS.fd /usr/share/ovmf/OVMF_VARS.fd))
OVMF_VARS_IMG := $(BUILD_DIR)/OVMF_VARS.fd

ifeq ($(OVMF_COMBINED),)
OVMF_ARGS = -drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
            -drive if=pflash,format=raw,file=$(OVMF_VARS_IMG)
else
OVMF_ARGS = -bios $(OVMF_COMBINED)
endif

$(OVMF_VARS_IMG): $(OVMF_VARS)
	@mkdir -p $(dir $@)
	@cp $< $@

run: uefi-img $(if $(OVMF_VARS),$(OVMF_VARS_IMG))
	qemu-system-x86_64 -M q35 -m 512M -smp 2 \
		$(OVMF_ARGS) \
		-drive format=raw,file=$(UEFI_IMG) -serial stdio

run-headless: uefi-img $(if $(OVMF_VARS),$(OVMF_VARS_IMG))
	qemu-system-x86_64 -M q35 -m 512M -smp 2 \
		$(OVMF_ARGS) \
		-drive format=raw,file=$(UEFI_IMG) -serial stdio -display none -no-reboot
else
run: all
	qemu-system-i386 -kernel $(KERNEL_BIN) -initrd $(INITRD) -serial stdio -display curses

# Run in QEMU with no graphics (serial only)
run-headless: all
	qemu-system-i386 -kernel $(KERNEL_BIN) -initrd $(INITRD) -serial stdio -display none -no-reboot
endif

# Build bootable ISO. The image tree is staged under build/ so the source
# tree stays clean; iso/boot/grub/grub.cfg is the tracked template.
# grub-mkrescue is required: xorriso alone cannot produce an El Torito
# image without GRUB's boot image.
ISO_DIR = $(BUILD_DIR)/iso

# Bootable UEFI GPT+FAT32 disk/USB image for amd64 (works on real 64-bit PCs).
UEFI_EFI     = $(BARCH)/BOOTX64.EFI
UEFI_IMG     = $(BARCH)/mupix-uefi.img
UEFI_IMG_MB ?= 40

GRUB_EFI_MODS = part_gpt part_msdos fat normal multiboot2 all_video efi_gop search search_fs_file configfile
GRUB_EFI_INST = $(GRUB_EFI_MODS) terminal echo sleep halt reboot videoinfo

ifeq ($(ARCH),amd64)
$(UEFI_EFI): iso/boot/grub/grub_amd64.cfg
	@mkdir -p $(dir $@)
	@if command -v grub-mkstandalone >/dev/null 2>&1; then \
		grub-mkstandalone -O x86_64-efi \
			--locales="" --themes="" --fonts="" \
			--modules="$(GRUB_EFI_MODS)" \
			--install-modules="$(GRUB_EFI_INST)" \
			-o $@ "boot/grub/grub.cfg=iso/boot/grub/grub_amd64.cfg"; \
	elif command -v grub2-mkstandalone >/dev/null 2>&1; then \
		grub2-mkstandalone -O x86_64-efi \
			--locales="" --themes="" --fonts="" \
			--modules="$(GRUB_EFI_MODS)" \
			--install-modules="$(GRUB_EFI_INST)" \
			-o $@ "boot/grub/grub.cfg=iso/boot/grub/grub_amd64.cfg"; \
	else \
		echo "Error: grub-mkstandalone (grub-efi-amd64-bin) is required for uefi-img"; \
		exit 1; \
	fi

uefi-img: $(UEFI_EFI) $(KERNEL_BIN) $(INITRD) scripts/mk_uefi_img.py
	python3 scripts/mk_uefi_img.py $(UEFI_IMG) $(UEFI_IMG_MB) \
		EFI/BOOT/BOOTX64.EFI=$(UEFI_EFI) \
		boot/grub/grub.cfg=iso/boot/grub/grub_amd64.cfg \
		boot/kernel.bin=$(KERNEL_BIN) \
		boot/mupixfs.img=$(INITRD)

iso: $(KERNEL_BIN) $(INITRD)
	@rm -rf $(ISO_DIR)
	@mkdir -p $(ISO_DIR)/boot/grub
	@cp $(KERNEL_BIN) $(ISO_DIR)/boot/kernel.bin
	@cp $(INITRD) $(ISO_DIR)/boot/mupixfs.img
	@cp iso/boot/grub/grub_amd64.cfg $(ISO_DIR)/boot/grub/grub.cfg
	@if command -v grub-mkrescue >/dev/null 2>&1; then \
		grub-mkrescue -o mupix-amd64.iso $(ISO_DIR); \
	elif command -v grub2-mkrescue >/dev/null 2>&1; then \
		grub2-mkrescue -o mupix-amd64.iso $(ISO_DIR); \
	else \
		echo "Error: grub-mkrescue (plus xorriso) is required to build the ISO; use 'make ARCH=amd64 uefi-img' for a direct UEFI USB image."; \
		exit 1; \
	fi
else ifeq ($(ARCH),i386)
uefi-img:
	@echo "uefi-img is for ARCH=amd64 (run: make ARCH=amd64 uefi-img)"
	@exit 1

iso: $(KERNEL_BIN) $(INITRD)
	@rm -rf $(ISO_DIR)
	@mkdir -p $(ISO_DIR)/boot/grub
	@cp $(KERNEL_BIN) $(ISO_DIR)/boot/notakrnl.img
	@cp $(INITRD) $(ISO_DIR)/boot/notarfs.img
	@cp iso/boot/grub/grub.cfg $(ISO_DIR)/boot/grub/grub.cfg
	@if command -v grub-mkrescue >/dev/null 2>&1; then \
		grub-mkrescue -o mupix.iso $(ISO_DIR); \
	elif command -v grub2-mkrescue >/dev/null 2>&1; then \
		grub2-mkrescue -o mupix.iso $(ISO_DIR); \
	else \
		echo "Error: grub-mkrescue (or grub2-mkrescue) is required to build the ISO"; \
		echo "  Debian/Ubuntu: apt install grub-pc-bin xorriso"; \
		echo "  Fedora: dnf install grub2-tools-extra xorriso"; \
		exit 1; \
	fi
else
uefi-img:
	@echo "uefi-img is only supported for ARCH=amd64"
	@exit 1

iso:
	@echo "iso is only supported for ARCH=i386 and ARCH=amd64"
	@exit 1
endif

# Raw FAT32 disk image, for testing /disk or as a data disk.
# Host tools: mkfs.fat (dosfstools) and mcopy (mtools).
DISK_IMG = $(BARCH)/disk.img
DISK_MB ?= 64

disk: $(KERNEL_BIN) $(if $(filter i386,$(ARCH)),$(INITRD))
	@mkdir -p $(BUILD_DIR)
	@rm -f $(DISK_IMG)
	@truncate -s $(DISK_MB)M $(DISK_IMG)
	@mkfs.fat -F 32 $(DISK_IMG) >/dev/null
	@mcopy -i $(DISK_IMG) $(KERNEL_BIN) ::/kernel.bin
	@if [ "$(ARCH)" = "i386" ]; then mcopy -i $(DISK_IMG) $(INITRD) ::/mupixfs.img; fi
	@if [ "$(ARCH)" = "riscv64" ]; then \
		printf 'Hello from FAT32 on virtio-blk\n' > $(BUILD_DIR)/disk_selftest.txt; \
		mcopy -i $(DISK_IMG) $(BUILD_DIR)/disk_selftest.txt ::/disk.txt; \
	fi
	@echo "Created $(DISK_IMG) ($(DISK_MB) MiB, FAT32)"

# i386 uses the ATA disk, riscv64 the virtio-blk device.
ifeq ($(ARCH),i386)
run-disk: disk
	qemu-system-i386 -kernel $(KERNEL_BIN) -initrd $(INITRD) \
		-drive file=$(DISK_IMG),format=raw,if=ide \
		-serial stdio -display none -no-reboot
else
run-disk: disk
	qemu-system-riscv64 -M virt -m 128M -nographic -kernel $(KERNEL_BIN) \
		-drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
		-device virtio-blk-device,drive=hd0
endif

# Bootable USB image: on i386 the hybrid GRUB ISO; on amd64 the UEFI GPT+FAT32 image.
ifeq ($(ARCH),amd64)
USB_IMG = $(UEFI_IMG)

usb: uefi-img
	@echo "Ready: $(USB_IMG) ($(shell du -h $(USB_IMG) | cut -f1))"
	@echo "Write it to a USB stick (replace /dev/sdX carefully!) with:"
	@echo "  sudo dd if=$(USB_IMG) of=/dev/sdX bs=4M status=progress conv=fsync"
else
USB_IMG = build/mupix-usb.img

usb: iso
	@mkdir -p $(BUILD_DIR)
	@cp mupix.iso $(USB_IMG)
	@echo "Created $(USB_IMG) ($(shell du -h mupix.iso | cut -f1))"
	@echo "Write it to a USB stick with:"
	@echo "  dd if=$(USB_IMG) of=/dev/sdX bs=4M status=progress && sync"
endif

# Test targets
test: test-build test-host

# Block-server round trip under QEMU (needs a second data disk, see the
# script; the kernel /disk mount stays on its own device).
blocktest:
	@./scripts/run_blocktest.sh $(ARCH)

# Filesystem-server round trip under QEMU (block server + fssrv + fstest).
fstest:
	@./scripts/run_fstest.sh $(ARCH)

# Network-server round trip under QEMU (netsrv + nettest + a host HTTP
# server; see the script for the per-arch setup).
nettest:
	@./scripts/run_nettest.sh $(ARCH)

# Process server + kill test under QEMU (throwaway initrd, both arches).
proctest:
	@./scripts/run_proctest.sh $(ARCH)

# Convenience alias: `make clean build` is the documented fresh build.
build: all

test-build: all
	@echo "Build test passed"

# Host-side unit tests
test-host:
	@./scripts/run_tests.sh

# SDK staging.  The staging directory is generated: public headers are
# copied from libc/include (their only source) together with the ABI
# contract and the examples.
SDK_DIR      = $(BUILD_DIR)/sdk
SDK_BUILD    = $(BARCH)/sdk-examples
SDK_PROGRAMS = hello file-io abi_check
SDK_IPC_OBJS = ipc-server ipc-client

sdk:
	@rm -rf $(SDK_DIR)
	@mkdir -p $(SDK_DIR)/include $(SDK_DIR)/include/sys $(SDK_DIR)/examples
	@cp libc/include/*.h $(SDK_DIR)/include/
	@cp libc/include/sys/*.h $(SDK_DIR)/include/sys/
	@cp sdk/ABI.md sdk/VERSION $(SDK_DIR)/
	@cp sdk/examples/*.c $(SDK_DIR)/examples/
	@echo "SDK staged in $(SDK_DIR)"

# Build the staged examples with the project's userland flags.  The
# staged include directory comes first so the staged headers are what is
# compiled against.
sdk-examples: sdk $(BUILD_LIBC)
	@mkdir -p $(SDK_BUILD)
	@for ex in $(SDK_PROGRAMS); do \
		$(USER_CC_CMD) -I$(SDK_DIR)/include $(USER_CFLAGS_EFF) \
			-c $(SDK_DIR)/examples/$$ex.c -o $(SDK_BUILD)/$$ex.o || exit 1; \
		$(LD) $(USER_LDFLAGS) -o $(SDK_BUILD)/$$ex \
			$(BUILD_LIBC) $(SDK_BUILD)/$$ex.o || exit 1; \
	done
	@for ex in $(SDK_IPC_OBJS); do \
		$(USER_CC_CMD) -I$(SDK_DIR)/include $(USER_CFLAGS_EFF) \
			-c $(SDK_DIR)/examples/$$ex.c -o $(SDK_BUILD)/$$ex.o || exit 1; \
	done
	$(LD) $(USER_LDFLAGS) -o $(SDK_BUILD)/ipc-pingpong $(BUILD_LIBC) \
		$(SDK_BUILD)/ipc-server.o $(SDK_BUILD)/ipc-client.o
	@echo "SDK examples built in $(SDK_BUILD)"

# musl port (both architectures): fetch, build and run static musl
# programs.  The heavy lifting (and the musl checkout under build/tools)
# is in musl/build.sh; see musl/README.md.  `musl`/`musl-run` are the
# riscv64 port (the original one), `musl-i386`/`musl-run-i386` the i386
# port (%gs TLS through set_thread_area).  musl-run* boots a kernel built
# in build/musl-<arch> with an initrd that also carries the examples.
musl:
	@./musl/build.sh

musl-run: musl
	@./musl/build.sh --run

musl-i386:
	@./musl/build.sh --arch=i386

musl-run-i386: musl-i386
	@./musl/build.sh --arch=i386 --run

# Lint/check target (broken: kept for compatibility)
check:
	@echo "make check is not supported with out-of-tree builds; use clang-tidy directly."

# Phony targets
.PHONY: all build clean distclean run run-headless run-disk disk iso uefi-img usb version test test-build test-host blocktest fstest nettest proctest check sdk sdk-examples musl musl-run musl-i386 musl-run-i386