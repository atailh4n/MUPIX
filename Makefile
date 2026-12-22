# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# MUPIX Modular Build System (MUPIX 0.7-F)
#
# Top-level entry point orchestrating:
#   arch/$(ARCH)/make.config   - architecture toolchain flags & ARCH_OBJS
#   profiles/$(PROFILE).mk     - build profile (bare | minimal | headless | default | full | debug)
#   mk/kernel.mk               - shared portable kernel object lists
#   mk/libs.mk                 - userspace storage and network libraries
#   mk/user.mk                 - modular userspace component groups & rules
#   mk/drivers.mk              - auto-discovered standalone drivers/*/driver.mk

ARCH ?= i386
PROFILE ?= default
.DEFAULT_GOAL := all
ENABLE_EXEC_TRACE ?= 0
ENABLE_EXIT_TRACE ?= 0
ENABLE_DAG_DEMO ?= 0
ENABLE_DISPLAY_DEMO ?= 0
ENABLE_DEBUG ?= 0
ENABLE_PROBES ?= $(ENABLE_DEBUG)
# Boot command line used by the boot argument delivery test
# (bootargstest).  The same string is compiled into user/argvtest and
# handed to the boot loader (QEMU -append or GRUB multiboot2), so the
# guest can diff PID 1's argv against it.
BOOTARGS_TEST_CMDLINE ?= root=ramfs usr=UUID=ABCD-1234 rootflags=ro,nosuid rootdelay=3 opt=a=b quiet empty=
BUILD_DIR ?= build

ARCH_MK := arch/$(ARCH)/make.config
ifeq ($(wildcard $(ARCH_MK)),)
$(error Unknown ARCH='$(ARCH)'. Supported architectures: i386, amd64, riscv64)
endif
include $(ARCH_MK)

# Host-matched QEMU acceleration: KVM + host CPU on the same x86 family,
# empty (TCG) otherwise.  MUPIX_QEMU_ACCEL overrides it.
QEMU_ACCEL := $(shell python3 scripts/qemu_accel.py $(ARCH) 2>/dev/null)

# A standalone kernel build must also work in a tree without userspace.
GOALS := $(or $(MAKECMDGOALS),all)

# Test binaries are packed into the initrd only in test mode.  Test goals and
# test runners turn it on; a plain build of the same profile stays lean.
TEST_MODE ?= 0
ifneq ($(filter test test-build test-boot test-init test-drivers test-hardware \
                  test-ist test-profiles test-display blocktest fstest nettest querytest logstoretest fsynctest,$(GOALS)),)
TEST_MODE := 1
endif
export TEST_MODE
USER_GOALS := $(filter-out kernel test-kernel-only loc loc-kernel _loc-deps,$(GOALS))
ifneq ($(USER_GOALS),)
PROFILE_MK := profiles/$(PROFILE).mk
ifeq ($(wildcard $(PROFILE_MK)),)
$(error Unknown PROFILE='$(PROFILE)'. Available profiles: bare, minimal, headless, default, full, debug)
endif
include $(PROFILE_MK)

# Boot service profile packed as /services.conf in initrd.
# Defaults to the active build profile's service configuration but can still be
# overridden explicitly (e.g. INIT_PROFILE=headless).
INIT_PROFILE ?= $(PROFILE_INIT_CONF)
endif

# Toolchain
CC      = clang
AS      = nasm
LD      = ld.lld
# Archiver: llvm-ar matches the LLVM toolchain, but a plain ar produces the
# same archive container and is the only one installed in some CI images.
AR      := $(shell command -v llvm-ar 2>/dev/null || command -v ar)
HOSTCC  = clang

# Optional alternate C compiler for userland programs only (e.g. TinyCC on i386).
USER_CC ?= $(CC)
TCC_DIR ?= build/tools/tcc

ifeq ($(ARCH),i386)
TARGET  = --target=i386-elf
else
TARGET  =
endif

# Kernel compilation flags. -nostdlibinc keeps Clang's freestanding type
# headers available while excluding the host C library.
CFLAGS   = $(ARCH_CFLAGS)
CFLAGS += -DMUPIX_KERNEL=1 \
          -DCONFIG_EXEC_TRACE=$(ENABLE_EXEC_TRACE) -DCONFIG_EXIT_TRACE=$(ENABLE_EXIT_TRACE) \
          -DCONFIG_DAG_DEMO=$(ENABLE_DAG_DEMO) \
          -DCONFIG_DEBUG=$(ENABLE_DEBUG) -DCONFIG_PROBES=$(ENABLE_PROBES) \
          -DCONFIG_KLOG_AUDIT=1 \
          -Ikernel/include -Ilibc/include -Ilibs $(ARCH_INCLUDE) -Wall -Wextra $(TARGET)
ASFLAGS  = $(ARCH_ASFLAGS)
LDFLAGS  = $(ARCH_LDFLAGS) -T arch/$(ARCH)/linker.ld

# Userspace compilation flags (freestanding, in-tree libc).
ifneq ($(USER_GOALS),)
USER_CFLAGS   = $(ARCH_USER_CFLAGS)
USER_LDFLAGS  = $(ARCH_USER_LDFLAGS)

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
endif

HOST_CFLAGS = -O2 -Wall -Wextra
DEPFLAGS    = -MMD -MP -MF $(@:.o=.d)

# Build-tree paths
BARCH      = $(BUILD_DIR)/$(ARCH)
BUILD_MK   = $(BUILD_DIR)/host/mkmupixfs

# Make does not know that an object depends on the compiler flags.  Switching
# PROFILE (or any ENABLE_* toggle) in the same BUILD_DIR must recompile, not
# reuse objects built with the previous configuration.
CONFIG_STAMP = $(BARCH)/.config_stamp
CONFIG_SIGNATURE := $(strip $(CC) $(AS) $(CFLAGS) $(ASFLAGS))
ifneq ($(file <$(CONFIG_STAMP)),$(CONFIG_SIGNATURE))
CONFIG_CHANGED := FORCE_CONFIG_STAMP
endif
.PHONY: FORCE_CONFIG_STAMP
$(CONFIG_STAMP): $(CONFIG_CHANGED)
	@mkdir -p $(dir $@)
	@printf '%s' '$(CONFIG_SIGNATURE)' > $@
KERNEL_BIN = $(BARCH)/kernel.bin
INITRD     = $(BARCH)/mupixfs.img
INIT_ELF  ?= $(BARCH)/user/init/init
BOOT_INIT  = $(BARCH)/boot/init
INITRD_EXTRA ?=
PROFILE_INCLUDE_CONFIG ?= 1

INIT_PROFILE_SRC    ?= profiles/$(INIT_PROFILE).conf
INIT_PROFILE_IMG    = $(BARCH)/services.conf
DRIVERS_PROFILE_SRC ?= profiles/drivers.conf
DRIVERS_PROFILE_IMG = $(BARCH)/drivers.conf

# Auth-A A10 declarative policy, packed below /etc/mupix in the initrd.
INIT_POLICY_SERVICES_SRC ?= profiles/services.policy
INIT_POLICY_DEVICES_SRC  ?= profiles/devices.policy
INIT_POLICY_SERVICES_IMG = $(BARCH)/services.policy
INIT_POLICY_DEVICES_IMG  = $(BARCH)/devices.policy

# Standalone user builds must never load kernel rules or stale kernel deps.
KERNEL_GOALS := $(filter-out initrd drivers sdk sdk-examples test-user-only \
                $(BARCH)/user/% $(BARCH)/libs/user/% $(BARCH)/userlibc/%,$(GOALS))
DEPFILES =
ifneq ($(KERNEL_GOALS),)
include mk/kernel.mk
BUILD_OBJS = $(addprefix $(BARCH)/, $(OBJS))
DEPFILES += $(BUILD_OBJS:.o=.d)
endif

# RISC-V image paths for bundled and split boots.
R64_INITRD_DIR     = $(BARCH)/initrd
R64_INITRD_HELLO   = $(R64_INITRD_DIR)/hello.txt
R64_INITRD_LONG    = $(R64_INITRD_DIR)/a-rather-long-file-name-from-the-initrd.txt
R64_INITRD_PATTERN = $(R64_INITRD_DIR)/pattern.bin
R64_INITRD_FILES   = $(R64_INITRD_HELLO) $(R64_INITRD_LONG) $(R64_INITRD_PATTERN)
R64_INITRD_IMG     = $(R64_INITRD_DIR)/mupixfs.img
R64_INITRD_SRC     = $(BARCH)/embedded_initrd.c
R64_INITRD_OBJ     = $(BARCH)/embedded_initrd.o
R64_EXTRA_INITRD  ?=
I386_EXTRA_INITRD ?=

# The split kernel target never links a userspace image.
ifeq ($(ARCH),riscv64)
CORE_BIN = $(BARCH)/kernel-core.bin
INITRD = $(R64_INITRD_IMG)
else
CORE_BIN = $(KERNEL_BIN)
endif

ifneq ($(USER_GOALS),)
include mk/libs.mk
include mk/user.mk
include mk/drivers.mk

ifeq ($(strip $(INIT_ELF)),)
$(error INIT_ELF must name a MUPIX executable)
endif
INITRD_FILES = $(BOOT_INIT) $(BUILD_USER) $(ACTIVE_DRIVER_BINS)
ifeq ($(PROFILE_INCLUDE_CONFIG),1)
INITRD_FILES += $(INIT_PROFILE_IMG) $(DRIVERS_PROFILE_IMG)
ifeq ($(ARCH),riscv64)
INITRD_FILES += $(R64_INITRD_FILES)
endif
endif
INITRD_FILES += $(INITRD_EXTRA) $(if $(filter riscv64,$(ARCH)),$(R64_EXTRA_INITRD),$(if $(filter i386,$(ARCH)),$(I386_EXTRA_INITRD)))
ifneq ($(words $(INITRD_FILES)),$(words $(sort $(notdir $(INITRD_FILES)))))
$(error MUPIXFS requires unique basenames, including the reserved name init)
endif

# Policy files keep their /etc/mupix path inside the initrd.  They are
# separate --entry arguments, so the flat basename list above stays simple.
ifeq ($(PROFILE_INCLUDE_CONFIG),1)
INITRD_POLICY_DEPS = $(INIT_POLICY_SERVICES_IMG) $(INIT_POLICY_DEVICES_IMG)
INITRD_POLICY_ARGS = \
	--entry etc/mupix/services.policy $(INIT_POLICY_SERVICES_IMG) \
	--entry etc/mupix/devices.policy $(INIT_POLICY_DEVICES_IMG)
endif

# MUPIXFS has no directory records: a directory exists when an entry lives
# below it.  /dev must be a real directory in the initial root so a
# root_switch can carry the kernel /dev mount into the new tree (plan §3.2),
# so the image carries one empty marker below it.
EMPTY_FILE = $(BARCH)/empty
INITRD_DIR_DEPS = $(EMPTY_FILE)
INITRD_DIR_ARGS = --entry dev/.keep $(EMPTY_FILE)

DEPFILES += $(USER_DEPFILES) $(MODULAR_DRIVER_DEPFILES)

# Removing a prerequisite does not make an image stale in make. Track the
# resolved payload, including overrides within a single named profile.
PROFILE_STAMP = $(BARCH)/.profile_stamp
PROFILE_SIGNATURE := $(strip $(PROFILE) $(INIT_ELF) $(INITRD_FILES) $(INIT_PROFILE_SRC) $(DRIVERS_PROFILE_SRC) $(INIT_POLICY_SERVICES_SRC) $(INIT_POLICY_DEVICES_SRC) $(TEST_MODE) $(ACTIVE_DRIVER_MANIFESTS))
ifneq ($(file <$(PROFILE_STAMP)),$(PROFILE_SIGNATURE))
PROFILE_CHANGED := FORCE_PROFILE_STAMP
endif

.PHONY: FORCE_PROFILE_STAMP
$(PROFILE_STAMP): $(PROFILE_CHANGED)
	@mkdir -p $(dir $@)
	@printf '%s' '$(PROFILE_SIGNATURE)' > $@

endif # userspace

# Default target
ifeq ($(ARCH),riscv64)
all: $(KERNEL_BIN)
else
all: $(KERNEL_BIN) $(INITRD)
endif

.PHONY: kernel initrd
kernel: $(CORE_BIN)
initrd: $(INITRD)

# Versions & profile inspection
MUPIX_VERSION  = $(shell awk '/#define MUPIX_VERSION_(MAJOR|MINOR|PATCH)/ {printf "%s%s", sep, $$3; sep="."}' kernel/include/kernel/version.h)
MUPIX_CODENAME = $(shell sed -n 's/.*#define MUPIX_CODENAME "\(.*\)"/\1/p' kernel/include/kernel/version.h)
PROGRAM_VERSIONS = init:0.2 shell:0.3 ls:0.1 cat:0.1 id:0.1 ed:0.1 \
	install:0.1 dispsrv:0.1 term:0.1 thtest:0.1 futextest:0.1 vmtest:0.1 \
	ping:0.1 httpget:0.1 consrv:0.1 eptest:0.1 devtest:0.1 \
	blksrv:0.1 blktest:0.1 fssrv:0.1 fstest:0.1 netsrv:0.1 nettest:0.1 \
	procsrv:0.1 kill:0.1 svctest:0.1 svcctl:0.1 drvmgr:0.1 drvctl:0.1 kbdctl:0.1 \
	logd:0.1

version:
	@echo "MUPIX $(MUPIX_VERSION) \"$(MUPIX_CODENAME)\""
	@echo "ABI   $(shell cat sdk/VERSION 2>/dev/null || echo unknown)"
	@echo "programs:"
	@for p in $(PROGRAM_VERSIONS); do \
		printf "  %-12s %s\n" "$${p%%:*}" "$${p##*:}"; \
	done

profile-info:
	@echo "ARCH:            $(ARCH)"
	@echo "PROFILE:         $(PROFILE) - $(PROFILE_DESC)"
	@echo "INIT_ELF:        $(INIT_ELF) -> /init"
	@echo "INIT_PROFILE:    $(if $(filter 1,$(PROFILE_INCLUDE_CONFIG)),$(INIT_PROFILE_SRC),none)"
	@echo "USER_PROGRAMS:   $(words $(USER_PROGRAMS_SRC)) ($(notdir $(USER_PROGRAMS_SRC)))"
	@echo "FOUND_DRIVERS:   $(if $(MODULAR_DRIVER_NAMES),$(MODULAR_DRIVER_NAMES),none)"
	@echo "ACTIVE_DRIVERS:  $(if $(ACTIVE_DRIVER_BINS),$(notdir $(ACTIVE_DRIVER_BINS)),none)"

# Kernel binary
$(CORE_BIN): $(BUILD_OBJS) arch/$(ARCH)/linker.ld
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -o $@ $(BUILD_OBJS)

ifeq ($(ARCH),riscv64)
# Retain the single ELF boot option for firmware without initrd support.
$(KERNEL_BIN): $(BUILD_OBJS) $(R64_INITRD_OBJ) arch/$(ARCH)/linker.ld
	$(LD) $(LDFLAGS) -o $@ $(BUILD_OBJS) $(R64_INITRD_OBJ)
endif

# MUPIXFS stores basenames. Give the selected ELF the fixed boot name.
$(BOOT_INIT): $(INIT_ELF) $(PROFILE_STAMP)
	@mkdir -p $(dir $@)
	@cp "$<" "$@"

# Service profile (/services.conf)
$(INIT_PROFILE_IMG): $(INIT_PROFILE_SRC) $(PROFILE_STAMP)
	@mkdir -p $(dir $@)
	cp $< $@
ifeq ($(TEST_MODE),1)
ifeq ($(PROFILE_INCLUDE_TESTS),1)
	@printf '\n# Boot-time capability policy self-test (Auth-A A10).\n[service]\nname=policytest\nexec=/policytest\nproto=ipc2\nversion=1\nrestart=never\noptional=1\n' >> $@
endif
endif

# Auth-A A10 policy files, packed below /etc/mupix
$(INIT_POLICY_SERVICES_IMG): $(INIT_POLICY_SERVICES_SRC) $(PROFILE_STAMP)
	@mkdir -p $(dir $@)
	cp $< $@

$(INIT_POLICY_DEVICES_IMG): $(INIT_POLICY_DEVICES_SRC) $(PROFILE_STAMP)
	@mkdir -p $(dir $@)
	cp $< $@

# Driver manifest profile (/drivers.conf), merging any active drivers/*/manifest.conf
$(DRIVERS_PROFILE_IMG): $(DRIVERS_PROFILE_SRC) $(ACTIVE_DRIVER_MANIFESTS) $(PROFILE_STAMP)
	@mkdir -p $(dir $@)
	@cp $(DRIVERS_PROFILE_SRC) $@
	@for mf in $(ACTIVE_DRIVER_MANIFESTS); do \
		printf '\n' >> $@; \
		cat "$$mf" >> $@; \
	done

$(INITRD): $(BUILD_MK) $(INITRD_FILES) $(INITRD_POLICY_DEPS) $(INITRD_DIR_DEPS) $(PROFILE_STAMP)
	@mkdir -p $(dir $@)
	$(BUILD_MK) $@ $(INITRD_FILES) $(INITRD_POLICY_ARGS) $(INITRD_DIR_ARGS)

# Throwaway initrd for the query/process-server test (scripts/run_querytest.sh)
querytest-initrd: $(BUILD_MK) $(INITRD_FILES) $(INITRD_POLICY_DEPS) $(INITRD_DIR_DEPS) $(PROFILE_STAMP) $(BARCH)/user/querytest/querytest
	@mkdir -p $(BARCH)
	$(BUILD_MK) $(BARCH)/querytest.img $(INITRD_FILES) $(INITRD_POLICY_ARGS) $(INITRD_DIR_ARGS) $(BARCH)/user/querytest/querytest

$(EMPTY_FILE):
	@mkdir -p $(dir $@)
	@: > $@

# Host tool
$(BUILD_MK): scripts/mkmupixfs.c
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) $< -o $@

# riscv64 embedded initrd payload (contents are part of the boot VFS self-test)
$(R64_INITRD_HELLO):
	@mkdir -p $(dir $@)
	@printf 'Hello from the embedded MUPIXFS on riscv64\n' > $@

$(R64_INITRD_LONG):
	@mkdir -p $(dir $@)
	@printf 'The long name survives MUPIXFS entry packing.\n' > $@

$(R64_INITRD_PATTERN):
	@mkdir -p $(dir $@)
	@LC_ALL=C awk 'BEGIN { for (i = 0; i < 40960; i++) printf "%c", i % 256 }' > $@

$(R64_INITRD_SRC): $(R64_INITRD_IMG)
	@mkdir -p $(dir $@)
	@xxd -i $< | sed \
		-e 's/^unsigned char .*\[\] =/const unsigned char embedded_initrd[] __attribute__((section(".rodata.embedded_initrd"), aligned(16))) =/' \
		-e '/^unsigned int .*_len =/d' > $@

$(R64_INITRD_OBJ): $(R64_INITRD_SRC)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Standalone modular drivers convenience target (builds all drivers/* regardless of profile)
drivers: $(MODULAR_DRIVER_BINS)
	@echo "Built modular drivers: $(if $(MODULAR_DRIVER_NAMES),$(MODULAR_DRIVER_NAMES),none)"

# Kernel assembly & C compilation rules
$(BARCH)/%.o: %.asm
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $< -o $@

$(BARCH)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BARCH)/%.o: %.c mk/kernel.mk arch/$(ARCH)/make.config $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(DEPFLAGS) -c $< -o $@

-include $(DEPFILES)

# Clean targets
clean:
	rm -rf $(BUILD_DIR)
	rm -f kernel.bin mupixfs.img

distclean: clean
	rm -f mupix.iso

# Count the whole repository by default. An explicit ARCH selects the
# standalone kernel's actual inputs without compiling any objects.
.PHONY: loc loc-kernel _loc-deps
loc loc-kernel:
	@python3 -B scripts/kloc.py $(if $(filter loc-kernel,$@),--kernel) $(if $(filter command,$(origin ARCH)),--arch $(ARCH)) $(LOC_ARGS)

loc_stems = $(basename $(patsubst $(BARCH)/%,%,$(BUILD_OBJS)))
loc_sources = $(foreach s,$(loc_stems),$(or $(firstword $(wildcard $(s).asm $(s).S $(s).c)),$(error Missing kernel source for $(s).o)))
_loc-deps:
	@printf 'loc: %s\n' arch/$(ARCH)/linker.ld $(filter %.asm,$(loc_sources))
	@$(CC) $(CFLAGS) -MM -MT loc $(filter-out %.asm,$(loc_sources))

# Build isolation tests
.PHONY: test-kernel-only
# Build in a fresh source tree so even stale objects cannot mask a dependency.
test-kernel-only:
	@mkdir -p "$(BUILD_DIR)"
	@set -eu; \
	tree=$$(mktemp -d "$(BUILD_DIR)/kernel-only.XXXXXX"); \
	trap 'rm -rf "$$tree"' EXIT; \
	mkdir "$$tree/mk"; \
	cp Makefile "$$tree/"; \
	cp mk/kernel.mk "$$tree/mk/"; \
	cp -R arch kernel libc "$$tree/"; \
	mkdir -p "$$tree/libs/virtio"; \
	cp libs/virtio/virtio.h "$$tree/libs/virtio/"; \
	$(MAKE) -C "$$tree" ARCH=$(ARCH) BUILD_DIR=build kernel; \
	test -s "$$tree/build/$(ARCH)/$(notdir $(CORE_BIN))"; \
	core="$$tree/build/$(ARCH)/$(notdir $(CORE_BIN))"; \
	if LC_ALL=C grep -aqE '/services|service_(init|publish|unpublish|open)|sys_object_(un)?publish|registry_lookup' "$$core"; then \
		echo "Userspace service registry leaked into $$core" >&2; exit 1; \
	fi; \
	echo "$(ARCH): standalone kernel build passed"

# Only the architecture's build settings are needed to create a user image.
.PHONY: test-user-only
test-user-only:
	@mkdir -p "$(BUILD_DIR)"
	@set -eu; \
	tree=$$(mktemp -d "$(BUILD_DIR)/user-only.XXXXXX"); \
	trap 'rm -rf "$$tree"' EXIT; \
	mkdir -p "$$tree/mk" "$$tree/tools" "$$tree/arch/$(ARCH)"; \
	cp Makefile "$$tree/"; \
	cp $(ARCH_MK) "$$tree/arch/$(ARCH)/"; \
	cp mk/libs.mk mk/user.mk mk/drivers.mk "$$tree/mk/"; \
	cp scripts/mkmupixfs.c "$$tree/tools/"; \
	cp -R libc libs user drivers profiles "$$tree/"; \
	for profile in bare default full; do \
		$(MAKE) -C "$$tree" ARCH=$(ARCH) BUILD_DIR=build PROFILE=$$profile initrd; \
		test -s "$$tree/build/$(ARCH)/$(patsubst $(BARCH)/%,%,$(INITRD))"; \
	done; \
	test -s "$$tree/build/$(ARCH)/user/fssrv/fssrv"; \
	test -s "$$tree/build/$(ARCH)/user/netsrv/netsrv"; \
	echo "$(ARCH): standalone userspace builds passed"

# QEMU run & boot test targets
QEMU_SMP ?= 2
.PHONY: test-boot test-drivers test-init logstoretest bootargstest
test-boot: export MUPIX_BOOT_PROFILE := $(PROFILE)

# Boot argument delivery (plan 0.10-03 B2/B3): argvtest runs as PID 1 and
# diffs its argv against BOOTARGS_TEST_CMDLINE, which is handed to the boot
# loader.  i386/riscv64 use QEMU -append; amd64 carries it on GRUB's
# multiboot2 line through a generated config, so the UEFI image is rebuilt.
ARGVTEST = $(BARCH)/user/argvtest/argvtest
bootargstest:
	+$(MAKE) INIT_ELF=$(ARGVTEST) QEMU_BOOT_APPEND='$(BOOTARGS_TEST_CMDLINE)' \
		BOOT_CMDLINE='$(BOOTARGS_TEST_CMDLINE)' \
		MUPIX_INIT_ARGVTEST=1 test-boot

# The same boot test with one disposable FAT32 disk, so logstoretest can
# exercise file storage, rotation and degradation for real.
logstoretest: export MUPIX_TEST_LOGSTORE := 1
logstoretest: test-boot

# Boot all four init choices with the same standalone kernel, even on RISC-V.
$(BARCH)/init-probe: tests/init_probe.c $(BUILD_LIBC) $(USER_LDSCRIPT)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -c $< -o $@.o
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $@.o

INIT_TEST_DIR = $(BUILD_DIR)/init-test
INIT_TEST_KERNEL = $(INIT_TEST_DIR)/$(ARCH)/$(notdir $(CORE_BIN))
test-init:
	+$(MAKE) BUILD_DIR=$(INIT_TEST_DIR) PROFILE=default SPLIT_BOOT=1 test-boot
	@cp $(INIT_TEST_KERNEL) $(INIT_TEST_KERNEL).ref
	+$(MAKE) BUILD_DIR=$(INIT_TEST_DIR) PROFILE=headless SPLIT_BOOT=1 test-boot
	@cmp $(INIT_TEST_KERNEL) $(INIT_TEST_KERNEL).ref
	+$(MAKE) BUILD_DIR=$(INIT_TEST_DIR) PROFILE=bare test-boot
	@cmp $(INIT_TEST_KERNEL) $(INIT_TEST_KERNEL).ref
	+MUPIX_INIT_PROBE=1 $(MAKE) BUILD_DIR=$(INIT_TEST_DIR) PROFILE=bare \
		INIT_ELF=$(INIT_TEST_DIR)/$(ARCH)/init-probe test-boot
	@cmp $(INIT_TEST_KERNEL) $(INIT_TEST_KERNEL).ref
	@echo "$(ARCH): default, headless, rescue and custom init booted with byte-identical kernels"

# Isolate the test bus from production kernels, even after incremental builds.
test-drivers:
	+MUPIX_TEST_DRIVERS=1 $(MAKE) ARCH=$(ARCH) PROFILE=full BUILD_DIR=$(BUILD_DIR)/driver-tests test-boot

ifeq ($(MUPIX_TEST_DRIVERS),1)
$(BARCH)/kernel/device/device.o: CFLAGS += -DCONFIG_DRIVER_TEST
endif
ifeq ($(ARCH),riscv64)
run run-headless: kernel initrd
	qemu-system-riscv64 $(QEMU_ACCEL) -M virt -m 128M -nographic -kernel $(CORE_BIN) -initrd $(INITRD)

ifneq ($(filter bare,$(PROFILE))$(filter 1,$(SPLIT_BOOT)),)
test-boot: kernel initrd
	python3 -B scripts/test_boot.py qemu-system-riscv64 $(QEMU_ACCEL) -M virt -m 128M -smp $(QEMU_SMP) \
		$(if $(QEMU_BOOT_APPEND),-append "$(QEMU_BOOT_APPEND)") \
		-kernel $(CORE_BIN) -initrd $(INITRD) -display none -serial stdio -no-reboot
else
test-boot: all
	python3 -B scripts/test_boot.py qemu-system-riscv64 $(QEMU_ACCEL) -M virt -m 128M -smp $(QEMU_SMP) \
		$(if $(QEMU_BOOT_APPEND),-append "$(QEMU_BOOT_APPEND)") \
		-kernel $(KERNEL_BIN) -display none -serial stdio -no-reboot
endif
else ifeq ($(ARCH),amd64)
.PHONY: test-ist test-hardware
test-hardware:
	+MUPIX_TEST_HARDWARE=1 $(MAKE) ARCH=amd64 PROFILE=full BUILD_DIR=$(BUILD_DIR)/hardware-tests test-boot

run run-headless test-boot test-ist: uefi-img
	python3 -B scripts/run_amd64.py $@ "$(UEFI_IMG)"
else
run: all
	qemu-system-i386 $(QEMU_ACCEL) -kernel $(KERNEL_BIN) -initrd $(INITRD) -serial stdio -display none

test-boot: all
	python3 -B scripts/test_boot.py --test-ldt qemu-system-i386 $(QEMU_ACCEL) -smp $(QEMU_SMP) -kernel $(KERNEL_BIN) \
		$(if $(QEMU_BOOT_APPEND),-append "$(QEMU_BOOT_APPEND)") \
		-initrd $(INITRD) -serial stdio -display none -no-reboot

run-headless: all
	qemu-system-i386 $(QEMU_ACCEL) -kernel $(KERNEL_BIN) -initrd $(INITRD) -serial stdio -display none -no-reboot

# Display terminal: virtio-gpu with a headless host display, serial mirror.
test-display: all
	python3 -B tests/test_display_term.py qemu-system-i386 $(KERNEL_BIN) $(INITRD) $(QEMU_ACCEL)
endif

# ISO & UEFI disk images
ISO_DIR      = $(BUILD_DIR)/iso
UEFI_EFI     = $(BARCH)/BOOTX64.EFI
UEFI_IMG     = $(BARCH)/mupix-uefi.img
UEFI_IMG_MB ?= 40

GRUB_EFI_MODS = part_gpt part_msdos fat normal multiboot2 all_video efi_gop search search_fs_file configfile
GRUB_EFI_INST = $(GRUB_EFI_MODS) terminal echo sleep halt reboot videoinfo

ifeq ($(ARCH),amd64)
# The amd64 boot path gets its command line from GRUB's multiboot2 line,
# not from QEMU.  The config is generated so BOOT_CMDLINE (empty by
# default, set by bootargstest) reaches the image; a content stamp makes
# sure switching back to an empty command line rebuilds it.
GRUB_CFG_SRC = iso/boot/grub/grub_amd64.cfg
GRUB_CFG ?= $(BUILD_DIR)/grub/grub_amd64.cfg
BOOT_CMDLINE ?=
GRUB_CFG_STAMP = $(BUILD_DIR)/grub/.cmdline
ifneq ($(file <$(GRUB_CFG_STAMP)),$(BOOT_CMDLINE))
GRUB_CFG_CHANGED := FORCE_GRUB_CFG
endif
.PHONY: FORCE_GRUB_CFG
$(GRUB_CFG): $(GRUB_CFG_CHANGED) $(GRUB_CFG_SRC)
	@mkdir -p $(dir $@)
	@sed 's|^\([[:space:]]*multiboot2 /boot/kernel.bin\).*|\1 $(BOOT_CMDLINE)|' $(GRUB_CFG_SRC) > $@
	@printf '%s' '$(BOOT_CMDLINE)' > $(GRUB_CFG_STAMP)

$(UEFI_EFI): $(GRUB_CFG)
	@mkdir -p $(dir $@)
	@if command -v grub-mkstandalone >/dev/null 2>&1; then \
		grub-mkstandalone -O x86_64-efi \
			--locales="" --themes="" --fonts="" \
			--modules="$(GRUB_EFI_MODS)" \
			--install-modules="$(GRUB_EFI_INST)" \
			-o $@ "boot/grub/grub.cfg=$(GRUB_CFG)"; \
	elif command -v grub2-mkstandalone >/dev/null 2>&1; then \
		grub2-mkstandalone -O x86_64-efi \
			--locales="" --themes="" --fonts="" \
			--modules="$(GRUB_EFI_MODS)" \
			--install-modules="$(GRUB_EFI_INST)" \
			-o $@ "boot/grub/grub.cfg=$(GRUB_CFG)"; \
	else \
		echo "Error: grub-mkstandalone (grub-efi-amd64-bin) is required for uefi-img"; \
		exit 1; \
	fi

uefi-img: $(UEFI_EFI) $(KERNEL_BIN) $(INITRD) scripts/mk_uefi_img.py
	python3 scripts/mk_uefi_img.py $(UEFI_IMG) $(UEFI_IMG_MB) \
		EFI/BOOT/BOOTX64.EFI=$(UEFI_EFI) \
		boot/grub/grub.cfg=$(GRUB_CFG) \
		boot/kernel.bin=$(KERNEL_BIN) \
		boot/mupixfs.img=$(INITRD)

iso: $(KERNEL_BIN) $(INITRD)
	@rm -rf $(ISO_DIR)
	@mkdir -p $(ISO_DIR)/boot/grub
	@cp $(KERNEL_BIN) $(ISO_DIR)/boot/kernel.bin
	@cp $(INITRD) $(ISO_DIR)/boot/mupixfs.img
	@cp iso/boot/grub/grub_amd64.cfg $(ISO_DIR)/boot/grub/grub.cfg
	@if command -v grub-mkrescue >/dev/null 2>&1; then \
		grub-mkrescue -o mupix.iso $(ISO_DIR); \
	elif command -v grub2-mkrescue >/dev/null 2>&1; then \
		grub2-mkrescue -o mupix.iso $(ISO_DIR); \
	else \
		echo "Error: grub-mkrescue (or grub2-mkrescue) is required to build the ISO"; \
		exit 1; \
	fi
else ifeq ($(ARCH),i386)
# With both EFI and BIOS modules installed, grub-mkrescue normally builds
# an EFI partition too. A BIOS-only i386 ISO needs no mtools.
GRUB_PC_DIR ?= $(firstword $(wildcard /usr/lib/grub/i386-pc /usr/local/lib/grub/i386-pc))
ifeq ($(shell command -v mformat 2>/dev/null),)
GRUB_RESCUE_FLAGS ?= $(if $(GRUB_PC_DIR),-d "$(GRUB_PC_DIR)")
endif

uefi-img:
	@echo "uefi-img is only supported for ARCH=amd64"
	@exit 1

iso: $(KERNEL_BIN) $(INITRD)
	@rm -rf $(ISO_DIR)
	@mkdir -p $(ISO_DIR)/boot/grub
	@cp $(KERNEL_BIN) $(ISO_DIR)/boot/notakrnl.img
	@cp $(INITRD) $(ISO_DIR)/boot/notarfs.img
	@cp iso/boot/grub/grub.cfg $(ISO_DIR)/boot/grub/grub.cfg
	@if command -v grub-mkrescue >/dev/null 2>&1; then \
		grub-mkrescue $(GRUB_RESCUE_FLAGS) -o mupix.iso $(ISO_DIR); \
	elif command -v grub2-mkrescue >/dev/null 2>&1; then \
		grub2-mkrescue $(GRUB_RESCUE_FLAGS) -o mupix.iso $(ISO_DIR); \
	else \
		echo "Error: grub-mkrescue (or grub2-mkrescue) is required to build the ISO"; \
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

# Raw FAT32 disk image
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

# FAT32 test images for root-selection scenarios (plan 0.10-03 B8).
.PHONY: diskimages
diskimages:
	@scripts/mkdisk.sh $(BUILD_DIR)/diskimages

ifeq ($(ARCH),i386)
run-disk: disk
	qemu-system-i386 $(QEMU_ACCEL) -kernel $(KERNEL_BIN) -initrd $(INITRD) \
		-drive file=$(DISK_IMG),format=raw,if=ide \
		-serial stdio -display none -no-reboot
else
run-disk: disk
	qemu-system-riscv64 $(QEMU_ACCEL) -M virt -m 128M -nographic -kernel $(KERNEL_BIN) \
		-drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
		-device virtio-blk-device,drive=hd0
endif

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

# Test & build targets
test: test-build test-host
build: all

test-build: all
	@echo "Build test passed"

test-host:
	@./scripts/run_tests.sh

test-profiles:
	+@./scripts/test_profiles.sh

blocktest:
	@BUILD_DIR=$(BUILD_DIR) ./scripts/run_blocktest.sh $(ARCH)

fstest:
	@BUILD_DIR=$(BUILD_DIR) ./scripts/run_fstest.sh $(ARCH)

# Root/usr boot-argument scenarios (plan 0.10-03 B6).
rootmounttest:
	@BUILD_DIR=$(BUILD_DIR) ./scripts/run_rootmounttest.sh $(ARCH)

# Shutdown filesystem primitives, guest fsynctest (plan 0.10-03 B6c).
fsynctest:
	@BUILD_DIR=$(BUILD_DIR) ./scripts/run_fsynctest.sh $(ARCH)

# Shutdown coordinator end to end: poweroff, quiesce, persistence, reboot
# (plan 0.10-03 B6d).
shutdowntest:
	@BUILD_DIR=$(BUILD_DIR) ./scripts/run_shutdowntest.sh $(ARCH)

nettest:
	@BUILD_DIR=$(BUILD_DIR) ./scripts/run_nettest.sh $(ARCH)

querytest:
	+@./scripts/run_querytest.sh $(ARCH)

# SDK staging & examples
SDK_DIR      = $(BUILD_DIR)/sdk
SDK_BUILD    = $(BARCH)/sdk-examples
SDK_PROGRAMS = hello file-io abi_check sample-driver
SDK_IPC_OBJS = ipc-server ipc-client

sdk:
	@rm -rf $(SDK_DIR)
	@mkdir -p $(SDK_DIR)/include $(SDK_DIR)/include/sys $(SDK_DIR)/examples
	@cp libc/include/*.h $(SDK_DIR)/include/
	@cp libc/include/sys/*.h $(SDK_DIR)/include/sys/
	@cp sdk/ABI.md sdk/VERSION $(SDK_DIR)/
	@cp sdk/examples/*.c $(SDK_DIR)/examples/
	@echo "SDK staged in $(SDK_DIR)"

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

# musl port
musl:
	@./musl/build.sh

musl-run: musl
	@./musl/build.sh --run

musl-i386:
	@./musl/build.sh --arch=i386

musl-run-i386: musl-i386
	@./musl/build.sh --arch=i386 --run

check:
	@echo "make check is not supported with out-of-tree builds; use clang-tidy directly."

.PHONY: all build clean distclean run run-headless run-disk disk iso uefi-img usb \
	version profile-info drivers test test-build test-host test-profiles \
	blocktest fstest rootmounttest fsynctest shutdowntest nettest querytest \
	diskimages check sdk sdk-examples \
	musl musl-run musl-i386 musl-run-i386
