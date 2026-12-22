# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# mk/kernel.mk - Generic kernel object lists (MUPIX 0.7-F).
#
# Architecture-specific kernel objects live in arch/$(ARCH)/make.config
# (ARCH_OBJS).  This file owns the shared portable kernel subsystems and
# small architecture-specific feature deltas.

# Shared VirtIO transports (used by kernel virtio-gpu).
VIRTIO_OBJS = \
	kernel/virtio/virtio_pci.o

# Core kernel objects compiled on every architecture (i386, amd64, riscv64).
KERNEL_COMMON_OBJS = \
	kernel/main.o \
	kernel/boot/bootargs.o \
	kernel/panic.o \
	kernel/mm/pmm.o \
	kernel/mm/kmalloc.o \
	kernel/mm/vma.o \
	kernel/mm/user_vm.o \
	kernel/mm/sched.o \
	kernel/process/process.o \
	kernel/process/signal.o \
	kernel/security/cred.o \
	kernel/security/token.o \
	kernel/time/time_math.o \
	kernel/time/timekeeper.o \
	$(if $(filter 1,$(ENABLE_DAG_DEMO)),kernel/dag/dag.o kernel/dag/dag_run.o) \
	kernel/exec/auxv.o \
	kernel/random/random.o \
	kernel/object/object.o \
	kernel/device/device.o \
	kernel/ipc/ipc.o \
	kernel/ipc/pipe.o \
	kernel/ipc/futex.o \
	kernel/mm/shmem.o \
	kernel/display/display.o \
	kernel/console/console.o \
	kernel/console/console_obj.o \
	kernel/console/fb_console.o \
	kernel/utility/klog.o \
	kernel/utility/kstat.o \
	kernel/utility/kaudit.o \
	kernel/drivers/fb.o \
	kernel/gpu/virtio_gpu.o \
	kernel/syscall/syscall.o \
	kernel/syscall/usercopy.o \
	kernel/syscall/process.o \
	kernel/syscall/memory.o \
	kernel/syscall/ipc.o \
	kernel/syscall/filesystem.o \
	kernel/syscall/mount.o \
	kernel/syscall/query.o \
	kernel/syscall/dev.o \
	kernel/syscall/device.o \
	kernel/syscall/time.o \
	kernel/syscall/console.o \
	kernel/syscall/signal.o \
	kernel/syscall/system.o \
	kernel/syscall/debug.o \
	kernel/syscall/errno.o \
	kernel/input/input.o \
	kernel/input/ps2_scancode.o \
	kernel/input/keymap.o \
	kernel/fs/mupixfs.o \
	kernel/fs/vfs.o \
	kernel/fs/userfs.o \
	kernel/fs/devfs.o \
	kernel/fs/fd.o \
	kernel/fs/boot_selftest.o \
	kernel/pci/pci.o \
	$(VIRTIO_OBJS) \
	libc/src/string.o \
	libc/src/security.o \
	libc/src/font8x8.o \
	$(if $(filter 1,$(ENABLE_DEBUG)),kernel/utility/kdebug.o kernel/utility/lockdep.o) \
	$(if $(filter 1,$(ENABLE_PROBES)),kernel/debug/probe.o)

# Small architecture-specific kernel deltas.
ifeq ($(ARCH),i386)
KERNEL_ARCH_EXTRA_OBJS = \
	kernel/mm/vm.o \
	kernel/utility/int64_div.o \
	kernel/acpi/acpi_aml.o \
	kernel/acpi/acpi_madt.o \
	kernel/acpi/acpi_mcfg.o
else ifeq ($(ARCH),amd64)
KERNEL_ARCH_EXTRA_OBJS = \
	kernel/mm/memmap.o \
	kernel/acpi/acpi_aml.o \
	kernel/acpi/acpi_madt.o \
	kernel/acpi/acpi_mcfg.o
else
KERNEL_ARCH_EXTRA_OBJS = \
	kernel/mm/memmap.o \
	kernel/fdt/fdt.o
endif

KERNEL_OBJS = $(KERNEL_COMMON_OBJS) $(KERNEL_ARCH_EXTRA_OBJS)
OBJS = $(ARCH_OBJS) $(KERNEL_OBJS)
