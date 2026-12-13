# MUPIX Build System
# Primary architecture target (can be overridden: make ARCH=i386)
ARCH ?= i386
ENABLE_KMSG ?= 1
ENABLE_VFS ?= 1
BUILD_DIR ?= build

include arch/$(ARCH)/make.config

# Toolchain
CC      = clang
AS      = nasm
LD      = ld.lld
HOSTCC  = clang

# Cross-compilation target for kernel/userspace.  riscv64 carries its
# --target in ARCH_CFLAGS (see arch/riscv64/make.config).
ifeq ($(ARCH),i386)
TARGET  = --target=i386-elf
else
TARGET  =
endif

# Kernel compilation flags
CFLAGS   = $(ARCH_CFLAGS)
CFLAGS += -DCONFIG_KMSG=$(ENABLE_KMSG) -DCONFIG_VFS=$(ENABLE_VFS) -Ikernel/include -Ilibc/include $(ARCH_INCLUDE) -Wall -Wextra $(TARGET)
ASFLAGS  = $(ARCH_ASFLAGS)
LDFLAGS  = $(ARCH_LDFLAGS) -T arch/$(ARCH)/linker.ld

# Userspace compilation flags (freestanding, no libc)
USER_CFLAGS   = -m32 -fno-stack-protector -fno-builtin -nostdinc -fno-pie -ffreestanding -Ilibc/include
USER_LDFLAGS  = -m elf_i386 -T user/user.ld

# Host tool flags
HOST_CFLAGS   = -O2 -Wall -Wextra

# Dependency tracking flags
DEPFLAGS = -MMD -MP -MF $(@:.o=.d)

# Architecture-specific objects (source-relative).  The list is selected
# here rather than trusting arch/$(ARCH)/make.config (its ARCH_OBJS is stale,
# see AGENTS.md).
ifeq ($(ARCH),i386)
ARCH_OBJS = \
	arch/i386/boot/boot.o \
	arch/i386/boot/vectors.o \
	arch/i386/boot/syscall_entry.o \
	arch/i386/boot/switch.o \
	arch/i386/boot/ap_trampoline.o \
	arch/i386/kernel/arch_init.o \
	arch/i386/kernel/percpu.o \
	arch/i386/kernel/gdt.o \
	arch/i386/kernel/idt.o \
	arch/i386/kernel/paging.o \
	arch/i386/kernel/mmio.o \
	arch/i386/kernel/smp.o \
	arch/i386/kernel/syscall.o \
	arch/i386/kernel/task.o \
	arch/i386/kernel/console.o \
	arch/i386/kernel/panic.o \
	arch/i386/acpi/acpi.o \
	arch/i386/acpi/acpi_aml.o \
	arch/i386/acpi/acpi_madt.o \
	arch/i386/apic/apic.o \
	arch/i386/apic/lapic.o \
	arch/i386/apic/ioapic.o \
	arch/i386/drivers/vga.o \
	arch/i386/drivers/keyboard.o \
	arch/i386/drivers/ata.o \
	arch/i386/multiboot/multiboot.o
else ifeq ($(ARCH),riscv64)
# Minimal bring-up kernel: boot, paging, console, SBI, FDT, timer,
# traps and main only.
ARCH_OBJS = \
	arch/riscv64/boot/head.o \
	arch/riscv64/kernel/paging.o \
	arch/riscv64/kernel/main.o \
	arch/riscv64/kernel/console.o \
	arch/riscv64/kernel/percpu.o \
	arch/riscv64/kernel/switch.o \
	arch/riscv64/kernel/task.o \
	arch/riscv64/kernel/user.o \
	arch/riscv64/kernel/panic.o \
	arch/riscv64/kernel/sbi.o \
	arch/riscv64/kernel/fdt.o \
	arch/riscv64/kernel/timer.o \
	arch/riscv64/kernel/trap.o \
	arch/riscv64/kernel/trap_entry.o \
	arch/riscv64/kernel/syscall.o \
	arch/riscv64/drivers/virtio_mmio.o \
	arch/riscv64/drivers/virtio_blk.o
endif

# Generic kernel objects (source-relative).  The generic kernel is
# i386-coupled today, so the riscv64 bring-up builds none of it.
ifeq ($(ARCH),i386)
KERNEL_OBJS = \
	kernel/main.o \
	kernel/panic.o \
	kernel/mm/pmm.o \
	kernel/mm/kmalloc.o \
	kernel/mm/vm.o \
	kernel/mm/sched.o \
	kernel/object/object.o \
	kernel/block/block.o \
	kernel/console/console.o \
	kernel/syscall/syscall.o \
	$(if $(filter 1,$(ENABLE_KMSG)),kernel/utility/kmsg.o) \
	kernel/fs/mupixfs.o \
	kernel/fs/fat32.o \
	kernel/fs/fat32_vfs.o \
	kernel/fs/vfs.o \
	kernel/fs/fd.o \
	kernel/process/elf.o \
	libc/src/string.o \
	libc/src/stdlib.o \
	libc/src/syscall.o
else
# riscv64: generic kernel core plus the object manager, the VFS/fd layer
# and the two filesystems.  vm/elf/user mode stay i386-only until R6.
KERNEL_OBJS = \
	kernel/panic.o \
	kernel/mm/pmm.o \
	kernel/mm/kmalloc.o \
	kernel/mm/sched.o \
	kernel/object/object.o \
	kernel/block/block.o \
	kernel/console/console.o \
	kernel/syscall/syscall.o \
	kernel/fs/mupixfs.o \
	kernel/fs/fat32.o \
	kernel/fs/fat32_vfs.o \
	kernel/fs/vfs.o \
	kernel/fs/fd.o \
	libc/src/string.o \
	libc/src/stdlib.o
endif

OBJS = $(ARCH_OBJS) $(KERNEL_OBJS)

# Userspace libc objects (source-relative)
LIBC_USER_OBJS = \
	libc/src/crt0.o \
	libc/src/string.o \
	libc/src/stdlib.o \
	libc/src/syscall.o \
	libc/src/stdio.o \
	libc/src/unistd.o

# Userspace programs (source-relative)
USER_PROGRAMS_SRC = user/init/init user/shell/shell user/dmesg/dmesg user/ps/ps user/mem/mem

# Build-tree paths
BARCH      = $(BUILD_DIR)/$(ARCH)
BUILD_OBJS = $(addprefix $(BARCH)/, $(OBJS))
BUILD_LIBC = $(addprefix $(BARCH)/, $(LIBC_USER_OBJS))
BUILD_USER = $(addprefix $(BARCH)/, $(USER_PROGRAMS_SRC))
BUILD_MK   = $(BUILD_DIR)/host/mkmupixfs
KERNEL_BIN = $(BARCH)/kernel.bin
INITRD     = $(BARCH)/mupixfs.img

# riscv64 embedded initrd.  The i386 user programs are 32-bit and are not
# built for riscv64 (R6 adds real riscv64 userland), so the riscv64 initrd
# is packed from a small set of data files.  The image is embedded in the
# kernel binary as a const array in .rodata; see arch/riscv64/include/
# arch/initrd.h and the rules below.
R64_INITRD_DIR     = $(BARCH)/initrd
R64_INITRD_HELLO   = $(R64_INITRD_DIR)/hello.txt
R64_INITRD_LONG    = $(R64_INITRD_DIR)/a-rather-long-file-name-from-the-initrd.txt
R64_INITRD_PATTERN = $(R64_INITRD_DIR)/pattern.bin
R64_INITRD_FILES   = $(R64_INITRD_HELLO) $(R64_INITRD_LONG) $(R64_INITRD_PATTERN)
R64_INITRD_IMG     = $(R64_INITRD_DIR)/mupixfs.img
R64_INITRD_SRC     = $(BARCH)/embedded_initrd.c
R64_INITRD_OBJ     = $(BARCH)/embedded_initrd.o

# riscv64 user-mode demos (R6a).  Each .S is assembled by the generic .S
# rule, linked at the fixed user code VA, flattened with objcopy and
# embedded as a const array; the kernel copies it into the user code page
# (see arch/riscv64/include/arch/user.h).
R64_USER_DIR       = $(BARCH)/user
R64_USER_HELLO_OBJ = $(R64_USER_DIR)/hello_blob.o
R64_USER_FAULT_OBJ = $(R64_USER_DIR)/fault_blob.o

ifeq ($(ARCH),riscv64)
BUILD_OBJS += $(R64_INITRD_OBJ) $(R64_USER_HELLO_OBJ) $(R64_USER_FAULT_OBJ)
endif

DEPFILES = $(BUILD_OBJS:.o=.d) $(BUILD_LIBC:.o=.d) $(addsuffix .d,$(BUILD_USER))

# Default target
ifeq ($(ARCH),riscv64)
# Bring-up kernel with the embedded initrd; no userspace yet.
all: $(KERNEL_BIN)
	@ln -sf $(KERNEL_BIN) kernel.bin
else
all: $(KERNEL_BIN) $(INITRD)
	@ln -sf $(KERNEL_BIN) kernel.bin
	@ln -sf $(INITRD) mupixfs.img
endif

# Kernel binary
$(KERNEL_BIN): $(BUILD_OBJS) arch/$(ARCH)/linker.ld
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -o $@ $(BUILD_OBJS)

# Initrd image
$(INITRD): $(BUILD_MK) $(BUILD_USER)
	@mkdir -p $(dir $@)
	$(BUILD_MK) $@ $(BUILD_USER)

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

$(R64_INITRD_IMG): $(BUILD_MK) $(R64_INITRD_FILES)
	@mkdir -p $(dir $@)
	$(BUILD_MK) $@ $(R64_INITRD_FILES)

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

# riscv64 user demo pipeline: .S -> .o (generic rule) -> ELF at the user
# VA -> raw binary -> C array.
$(R64_USER_DIR)/hello.elf: $(BARCH)/arch/riscv64/user/hello.o
	@mkdir -p $(dir $@)
	$(LD) -m elf64lriscv -Ttext=0x10000 -o $@ $<

$(R64_USER_DIR)/hello.bin: $(R64_USER_DIR)/hello.elf
	llvm-objcopy -O binary $< $@

$(R64_USER_DIR)/hello_blob.c: $(R64_USER_DIR)/hello.bin
	@mkdir -p $(dir $@)
	@xxd -i $< | sed \
		-e 's/^unsigned char .*\[\] =/const unsigned char user_hello_blob[] __attribute__((aligned(16))) =/' \
		-e 's/^unsigned int .*_len =/const unsigned int user_hello_blob_len =/' > $@

$(R64_USER_HELLO_OBJ): $(R64_USER_DIR)/hello_blob.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(R64_USER_DIR)/fault.elf: $(BARCH)/arch/riscv64/user/fault.o
	@mkdir -p $(dir $@)
	$(LD) -m elf64lriscv -Ttext=0x10000 -o $@ $<

$(R64_USER_DIR)/fault.bin: $(R64_USER_DIR)/fault.elf
	llvm-objcopy -O binary $< $@

$(R64_USER_DIR)/fault_blob.c: $(R64_USER_DIR)/fault.bin
	@mkdir -p $(dir $@)
	@xxd -i $< | sed \
		-e 's/^unsigned char .*\[\] =/const unsigned char user_fault_blob[] __attribute__((aligned(16))) =/' \
		-e 's/^unsigned int .*_len =/const unsigned int user_fault_blob_len =/' > $@

$(R64_USER_FAULT_OBJ): $(R64_USER_DIR)/fault_blob.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Userspace program linking
$(BARCH)/user/init/init: $(BARCH)/user/init/init.o $(BUILD_LIBC) user/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/shell/shell: $(BARCH)/user/shell/shell.o $(BUILD_LIBC) user/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/dmesg/dmesg: $(BARCH)/user/dmesg/dmesg.o $(BUILD_LIBC) user/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/ps/ps: $(BARCH)/user/ps/ps.o $(BUILD_LIBC) user/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

$(BARCH)/user/mem/mem: $(BARCH)/user/mem/mem.o $(BUILD_LIBC) user/user.ld
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $<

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
	$(CC) $(USER_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(BARCH)/user/shell/shell.o: user/shell/shell.c
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(BARCH)/user/dmesg/dmesg.o: user/dmesg/dmesg.c
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(BARCH)/user/ps/ps.o: user/ps/ps.c
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(BARCH)/user/mem/mem.o: user/mem/mem.c
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(DEPFLAGS) -c $< -o $@

# crt0 assembly
$(BARCH)/libc/src/crt0.o: libc/src/crt0.asm
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $< -o $@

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

# The bootable ISO is an i386/multiboot artifact.
ifeq ($(ARCH),i386)
iso: $(KERNEL_BIN) $(INITRD)
	@rm -rf $(ISO_DIR)
	@mkdir -p $(ISO_DIR)/boot/grub
	@cp $(KERNEL_BIN) $(ISO_DIR)/boot/kernel.bin
	@cp $(INITRD) $(ISO_DIR)/boot/mupixfs.img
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
iso:
	@echo "iso is only supported for ARCH=i386"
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

# Test targets
test: test-build test-host

test-build: all
	@echo "Build test passed"

# Host-side unit tests
test-host:
	@./scripts/run_tests.sh

# Lint/check target (broken: kept for compatibility)
check:
	@echo "make check is not supported with out-of-tree builds; use clang-tidy directly."

# Phony targets
.PHONY: all clean distclean run run-headless run-disk disk iso test test-build test-host check