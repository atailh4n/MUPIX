# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# mk/user.mk - Modular userspace libc & component build rules (MUPIX 0.7-F).
#
# Components are grouped by functional tier and selected by the active profile
# in profiles/$(PROFILE).mk (bare | minimal | headless | default | full).

LIBC_USER_OBJS = \
	$(LIBC_CRT0) \
	libc/src/string.o \
	libc/src/security.o \
	libc/src/stdlib.o \
	libc/src/heap.o \
	libc/src/stack_chk.o \
	libc/src/font8x8.o \
	$(LIBC_SYSCALL) \
	libc/src/errno.o \
	libc/src/stdio.o \
	libc/src/console.o \
	libc/src/unistd.o \
	libc/src/signal.o \
	$(LIBC_SIGNAL) \
	libc/src/thread.o \
	libc/src/registry.o \
	libc/src/time.o \
	libc/src/mman.o \
	libc/src/net.o \
	libc/src/device.o \
	libc/src/driver_sdk.o \
	libc/src/input.o \
	libc/src/keymap.o \
	libc/src/display.o \
	libc/src/blockclient.o \
	libc/src/fsclient.o \
	libc/src/procclient.o \
	libc/src/probe.o \
	libc/src/netclient.o \
	libc/src/usb_core.o \
	libc/src/ids.o \
	libc/src/devfs.o

# Always compile libc for user mode, including the shared primitives.
USER_LIBC_BUILD = $(BARCH)/userlibc
BUILD_LIBC = $(addprefix $(USER_LIBC_BUILD)/, $(LIBC_USER_OBJS))

$(USER_LIBC_BUILD)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(TARGET) -c $< -o $@

$(USER_LIBC_BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(TARGET) $(DEPFLAGS) -c $< -o $@

# Functional component groups (source-relative binary paths).
USER_CORE_PROGS ?= \
	user/logd/logd \
	user/consrv/consrv \
	user/drvmgr/drvmgr \
	user/drvctl/drvctl \
	user/svcctl/svcctl \
	user/kbdctl/kbdctl \
	user/dmesg/dmesg \
	user/logread/logread \
	user/logctl/logctl \
	user/ps/ps \
	user/mem/mem \
	user/ls/ls \
	user/cat/cat \
	user/id/id \
	user/kill/kill \
	user/mount/mount \
	user/umount/umount

USER_SHELL_PROGS   = user/shell/shell
USER_SERVICE_PROGS = user/blksrv/blksrv user/fssrv/fssrv user/netsrv/netsrv user/procsrv/procsrv
USER_TOOLS_PROGS   = user/ed/ed user/install/install user/ping/ping user/httpget/httpget user/lsusb/lsusb user/lspci/lspci user/powerctl/powerctl user/probe/probe user/stty/stty
USER_DISPLAY_PROGS = user/dispsrv/dispsrv user/term/term
USER_TEST_PROGS    = \
	user/thtest/thtest \
	user/credtest/credtest \
	user/captest/captest \
	user/tokentest/tokentest \
	user/ipccredtest/ipccredtest \
	user/policytest/policytest \
	user/tlstest/tlstest \
	user/futextest/futextest \
	user/vmtest/vmtest \
	user/eptest/eptest \
	user/devtest/devtest \
	user/drvtest/drvtest \
	user/blktest/blktest \
	user/fstest/fstest \
	user/nettest/nettest \
	user/mounttest/mounttest \
	user/roottest/roottest \
	user/userfstest/userfstest \
	user/svctest/svctest \
	user/sigcoretest/sigcoretest \
	user/jobtest/jobtest \
	user/historytest/historytest \
	user/ttytest/ttytest \
	user/dmesgtest/dmesgtest \
	user/boottest/boottest \
	user/fsynctest/fsynctest \
	user/logdtest/logdtest \
	user/logstoretest/logstoretest \
	user/audittest/audittest \
	user/dactest/dactest \
	user/svcauthztest/svcauthztest \
	user/argvtest/argvtest

# Compose USER_PROGRAMS_SRC strictly from the active profile flags.
USER_PROGRAMS_SRC = $(USER_CORE_PROGS)
ifeq ($(PROFILE_INCLUDE_SHELL),1)
USER_PROGRAMS_SRC += $(USER_SHELL_PROGS)
endif
ifeq ($(PROFILE_INCLUDE_SERVICES),1)
USER_PROGRAMS_SRC += $(USER_SERVICE_PROGS)
endif
ifeq ($(PROFILE_INCLUDE_TOOLS),1)
USER_PROGRAMS_SRC += $(USER_TOOLS_PROGS)
endif
ifeq ($(PROFILE_INCLUDE_DISPLAY),1)
USER_PROGRAMS_SRC += $(USER_DISPLAY_PROGS)
endif
ifeq ($(PROFILE_INCLUDE_TESTS),1)
ifeq ($(TEST_MODE),1)
USER_PROGRAMS_SRC += $(USER_TEST_PROGS)
endif
endif

BUILD_USER = $(addprefix $(BARCH)/, $(USER_PROGRAMS_SRC))

# Single-object userspace programs built via the generic template below.
SIMPLE_USER_PROGS = \
	user/rescue/rescue \
	user/ps/ps \
	user/mem/mem \
	user/ls/ls \
	user/cat/cat \
	user/id/id \
	user/ed/ed \
	user/install/install \
	user/credtest/credtest \
	user/captest/captest \
	user/tokentest/tokentest \
	user/ipccredtest/ipccredtest \
	user/policytest/policytest \
	user/thtest/thtest \
	user/tlstest/tlstest \
	user/futextest/futextest \
	user/vmtest/vmtest \
	user/ping/ping \
	user/httpget/httpget \
	user/eptest/eptest \
	user/devtest/devtest \
	user/drvtest/drvtest \
	user/blktest/blktest \
	user/fstest/fstest \
	user/nettest/nettest \
	user/mounttest/mounttest \
	user/roottest/roottest \
	user/userfstest/userfstest \
	user/procsrv/procsrv \
	user/kill/kill \
	user/mount/mount \
	user/umount/umount \
	user/svctest/svctest \
	user/svcctl/svcctl \
	user/drvctl/drvctl \
	user/kbdctl/kbdctl \
	user/lsusb/lsusb \
	user/lspci/lspci \
	user/powerctl/powerctl \
	user/probe/probe \
	user/stty/stty \
	user/querytest/querytest \
	user/sigcoretest/sigcoretest \
	user/jobtest/jobtest \
	user/dactest/dactest \
	user/dmesgtest/dmesgtest \
	user/fsynctest/fsynctest \
	user/svcauthztest/svcauthztest \
	user/argvtest/argvtest

define MUPIX_SIMPLE_USER_PROG
$(BARCH)/$(1): $(BARCH)/$(1).o $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $$(dir $$@)
	$$(LD) $$(USER_LDFLAGS) -o $$@ $$(BUILD_LIBC) $$<
endef

$(foreach prog,$(SIMPLE_USER_PROGS),$(eval $(call MUPIX_SIMPLE_USER_PROG,$(prog))))

# argvtest diffs PID 1's argv against BOOTARGS_TEST_CMDLINE, the exact
# string the Makefile hands to the boot loader (QEMU -append on
# i386/riscv64, the GRUB multiboot2 line on amd64).
$(BARCH)/user/argvtest/argvtest.o: private USER_CFLAGS_EFF += \
	-DARGVTEST_CMDLINE='"$(BOOTARGS_TEST_CMDLINE)"'

# Log reader tools (L4): dmesg, logread and logctl speak the LOG_* protocol
# through liblog (client + pure helpers).
LOGTOOL_PROGS = user/dmesg/dmesg user/logread/logread user/logctl/logctl
$(addprefix $(BARCH)/,$(addsuffix .o,$(LOGTOOL_PROGS))): private USER_CFLAGS_EFF += -Ilibs/liblog/include
define MUPIX_LOG_USER_PROG
$(BARCH)/$(1): $(BARCH)/$(1).o $(USER_LOG_LIBS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $$(dir $$@)
	$$(LD) $$(USER_LDFLAGS) -o $$@ $$(BUILD_LIBC) $$< $$(USER_LOG_LIBS)
endef
$(foreach prog,$(LOGTOOL_PROGS),$(eval $(call MUPIX_LOG_USER_PROG,$(prog))))

# Multi-object & special-include userspace services.

# ttytest exercises the console tty and a local libtty instance (T5).
TTYTEST_OBJS = $(BARCH)/user/ttytest/ttytest.o
$(BARCH)/user/ttytest/ttytest.o: private USER_CFLAGS_EFF += -Ilibs/libtty/include
$(BARCH)/user/ttytest/ttytest: $(TTYTEST_OBJS) $(USER_TTY_LIBS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(TTYTEST_OBJS) $(USER_TTY_LIBS)

# historytest checks the persistent history file across a "shell restart"
# and two concurrent writers; it links the real history module (H1-H3).
HISTORYTEST_OBJS = $(BARCH)/user/historytest/historytest.o \
	$(BARCH)/user/shell/history.o
$(BARCH)/user/historytest/historytest.o: private USER_CFLAGS_EFF += -Iuser/shell
$(BARCH)/user/historytest/historytest: $(HISTORYTEST_OBJS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(HISTORYTEST_OBJS)

# consrv owns the console terminal through libtty (plan 00 T5).
CONSRV_OBJS = $(BARCH)/user/consrv/consrv.o
$(BARCH)/user/consrv/consrv.o: private USER_CFLAGS_EFF += -Ilibs/libtty/include -Ilibs/libconsole/include -Ilibs/liblog/include
$(BARCH)/user/consrv/consrv: $(CONSRV_OBJS) $(USER_TTY_LIBS) $(USER_CONSOLE_LIBS) $(USER_LOG_LIBS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(CONSRV_OBJS) $(USER_TTY_LIBS) $(USER_CONSOLE_LIBS) $(USER_LOG_LIBS)

# The demo session belongs only to the stock init. Track flag changes
# independently of the kernel and the other userspace programs.
INIT_FLAGS = $(BARCH)/user/init/.display_demo
ifneq ($(file <$(INIT_FLAGS)),$(ENABLE_DISPLAY_DEMO))
$(INIT_FLAGS): FORCE_PROFILE_STAMP
endif
$(INIT_FLAGS):
	@mkdir -p $(dir $@)
	@printf '%s' '$(ENABLE_DISPLAY_DEMO)' > $@
$(BARCH)/user/init/init.o: private USER_CFLAGS_EFF += -DCONFIG_DISPLAY_DEMO=$(ENABLE_DISPLAY_DEMO) -Ilibs/liblog/include
$(BARCH)/user/init/init.o: $(INIT_FLAGS)
$(BARCH)/user/init/shutdown.o: private USER_CFLAGS_EFF += -Ilibs/liblog/include

INIT_OBJS = $(BARCH)/user/init/registry.o $(BARCH)/user/init/init.o $(BARCH)/user/init/svcmgr.o $(BARCH)/user/init/policy.o $(BARCH)/user/init/rootmount.o $(BARCH)/user/init/shutdown.o
$(BARCH)/user/init/init: $(INIT_OBJS) $(USER_LOG_LIBS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(INIT_OBJS) $(USER_LOG_LIBS)

# logd (L3): the service plus the shared-ring implementation, linked with
# liblog's pure protocol helpers (the client object is not referenced).
LOGD_OBJS = $(BARCH)/user/logd/logd.o $(BARCH)/user/logd/logd_ring.o \
	$(BARCH)/user/logd/logd_store.o
$(LOGD_OBJS): private USER_CFLAGS_EFF += -Ilibs/liblog/include
$(BARCH)/user/logd/logd: $(LOGD_OBJS) $(USER_LOG_LIBS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(LOGD_OBJS) $(USER_LOG_LIBS)

# boottest checks the boot service order and the logd crash/restart path
# against the live system (B6b): it reads the READY records through liblog,
# kills logd, and drives the kernel ring with dmesg -k while logd is down.
BOOTTEST_OBJS = $(BARCH)/user/boottest/boottest.o
$(BOOTTEST_OBJS): private USER_CFLAGS_EFF += -Ilibs/liblog/include
$(BARCH)/user/boottest/boottest: $(BOOTTEST_OBJS) $(USER_LOG_LIBS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(BOOTTEST_OBJS) $(USER_LOG_LIBS)

# logdtest drives the service through the real liblog client (L3).
LOGDTEST_OBJS = $(BARCH)/user/logdtest/logdtest.o
$(LOGDTEST_OBJS): private USER_CFLAGS_EFF += -Ilibs/liblog/include
$(BARCH)/user/logdtest/logdtest: $(LOGDTEST_OBJS) $(USER_LOG_LIBS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(LOGDTEST_OBJS) $(USER_LOG_LIBS)

# logstoretest drives file storage, rotation and restart safety (L4).
LOGSTORETEST_OBJS = $(BARCH)/user/logstoretest/logstoretest.o
$(LOGSTORETEST_OBJS): private USER_CFLAGS_EFF += -Ilibs/liblog/include
$(BARCH)/user/logstoretest/logstoretest: $(LOGSTORETEST_OBJS) $(USER_LOG_LIBS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(LOGSTORETEST_OBJS) $(USER_LOG_LIBS)

# audittest checks the L12 audit sources, the rate limit and record privacy (L5).
AUDITTEST_OBJS = $(BARCH)/user/audittest/audittest.o
$(AUDITTEST_OBJS): private USER_CFLAGS_EFF += -Ilibs/liblog/include
$(BARCH)/user/audittest/audittest: $(AUDITTEST_OBJS) $(USER_LOG_LIBS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(AUDITTEST_OBJS) $(USER_LOG_LIBS)

SHELL_OBJS = $(BARCH)/user/shell/shell.o $(BARCH)/user/shell/line.o \
	$(BARCH)/user/shell/history.o $(BARCH)/user/shell/jobs.o \
	$(BARCH)/user/shell/parse.o $(BARCH)/user/shell/exec.o
$(BARCH)/user/shell/shell: $(SHELL_OBJS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(SHELL_OBJS)

DRVMGR_OBJS = $(BARCH)/user/drvmgr/drvmgr.o $(BARCH)/user/drvmgr/drvmgr_core.o
$(BARCH)/user/drvmgr/drvmgr.o: private USER_CFLAGS_EFF += -Ilibs/liblog/include
$(BARCH)/user/drvmgr/drvmgr: $(DRVMGR_OBJS) $(USER_LOG_LIBS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(DRVMGR_OBJS) $(USER_LOG_LIBS)

# Block server links its arch backend: ATA PIO on x86, virtio-blk on riscv64.
ifneq ($(filter i386 amd64,$(ARCH)),)
BLKSRV_BACKEND = $(BARCH)/user/blksrv/ata.o
else
BLKSRV_BACKEND = $(BARCH)/user/blksrv/virtio_blk.o
endif

# The partition scanner and the /dev block windows come from libblock.
BLKSRV_LIBS = $(ULIB_DIR)/libblock.a
$(BARCH)/user/blksrv/blksrv.o: private USER_CFLAGS_EFF += -Ilibs -Ilibs/liblog/include
$(BARCH)/user/blksrv/blksrv: $(BARCH)/user/blksrv/blksrv.o $(BLKSRV_BACKEND) $(BLKSRV_LIBS) $(USER_LOG_LIBS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(BARCH)/user/blksrv/blksrv.o $(BLKSRV_BACKEND) $(BLKSRV_LIBS) $(USER_LOG_LIBS)

# Display library + display server + terminal client.
DISPLIB_OBJS = $(BARCH)/user/displib/displib.o $(BARCH)/user/displib/disp_draw.o

$(BARCH)/user/displib/displib.o: user/displib/displib.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -Iuser/displib $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/displib/disp_draw.o: user/displib/disp_draw.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -Iuser/displib $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/dispsrv/dispsrv.o: user/dispsrv/dispsrv.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -Iuser/displib -Ilibs/libtty/include -Ilibs/libconsole/include $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/term/term.o: user/term/term.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -Iuser/displib $(USER_DEPFLAGS) -c $< -o $@

$(BARCH)/user/dispsrv/dispsrv: $(BARCH)/user/dispsrv/dispsrv.o $(DISPLIB_OBJS) $(USER_TTY_LIBS) $(USER_CONSOLE_LIBS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(DISPLIB_OBJS) $< $(USER_TTY_LIBS) $(USER_CONSOLE_LIBS)

$(BARCH)/user/term/term: $(BARCH)/user/term/term.o $(DISPLIB_OBJS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	@mkdir -p $(dir $@)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(DISPLIB_OBJS) $<

# Services use only the public library interfaces and the userspace ABI.
$(BARCH)/user/fssrv/fssrv.o $(BARCH)/user/fssrv/fssrv_core.o $(BARCH)/user/netsrv/netsrv.o $(BARCH)/user/netsrv/netsrv_core.o: private USER_CFLAGS_EFF += -Ilibs
$(BARCH)/user/fssrv/fssrv.o $(BARCH)/user/netsrv/netsrv.o: private USER_CFLAGS_EFF += -Ilibs/liblog/include
$(BARCH)/user/fssrv/fssrv.o $(BARCH)/user/fssrv/fssrv_core.o $(BARCH)/user/netsrv/netsrv.o $(BARCH)/user/netsrv/netsrv_core.o: mk/user.mk

FSSRV_OBJS = $(BARCH)/user/fssrv/fssrv.o $(BARCH)/user/fssrv/fssrv_core.o
$(BARCH)/user/fssrv/fssrv: $(FSSRV_OBJS) $(USER_FS_LIBS) $(USER_LOG_LIBS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	$(LD) $(USER_LDFLAGS) -o $@ $(BUILD_LIBC) $(FSSRV_OBJS) $(USER_FS_LIBS) $(USER_LOG_LIBS)

# The server provides net_ping itself, so omit the client libc/src/net.o wrappers.
NETSRV_OBJS = $(BARCH)/user/netsrv/netsrv.o $(BARCH)/user/netsrv/netsrv_core.o $(BARCH)/drivers/virtio_net/virtio_net_core.o
$(BARCH)/user/netsrv/netsrv: $(NETSRV_OBJS) $(USER_NET_LIBS) $(USER_LOG_LIBS) $(BUILD_LIBC) $(USER_LDSCRIPT)
	$(LD) $(USER_LDFLAGS) -o $@ $(filter-out %/libc/src/net.o,$(BUILD_LIBC)) $(NETSRV_OBJS) $(USER_NET_LIBS) $(USER_LOG_LIBS)

# Generic pattern rule for all standard userspace C sources.
$(BARCH)/user/%.o: user/%.c
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) $(USER_DEPFLAGS) -c $< -o $@

USER_DEPFILES = \
	$(BUILD_LIBC:.o=.d) \
	$(addsuffix .d,$(BUILD_USER)) \
	$(BARCH)/user/init/init.d $(BARCH)/user/init/svcmgr.d \
	$(BARCH)/user/init/shutdown.d $(BARCH)/user/rescue/rescue.d \
	$(BARCH)/user/logd/logd_ring.d \
	$(BARCH)/user/logd/logd_store.d \
	$(BARCH)/user/logstoretest/logstoretest.d \
	$(BARCH)/user/audittest/audittest.d \
	$(BARCH)/user/drvmgr/drvmgr_core.d \
	$(BARCH)/user/shell/line.d $(BARCH)/user/shell/history.d \
	$(BARCH)/user/shell/jobs.d \
	$(BARCH)/user/shell/parse.d $(BARCH)/user/shell/exec.d \
	$(BARCH)/user/querytest/querytest.d \
	$(BARCH)/user/blksrv/ata.d $(BARCH)/user/blksrv/virtio_blk.d \
	$(BARCH)/user/fssrv/fssrv_core.d \
	$(BARCH)/user/netsrv/netsrv_core.d \
	$(BARCH)/user/displib/displib.d $(BARCH)/user/displib/disp_draw.d
