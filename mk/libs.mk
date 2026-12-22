# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Userspace library builds (MUPIX 0.9-D: kernel links zero libs/ archives).
BLOCK_OBJS = libblock/block.o libblock/partition.o
FAT32_OBJS = libfat32/fat32.o
NET_OBJS = $(addprefix libnet/,net.o ethernet.o arp.o ipv4.o icmp.o udp.o tcp.o dns.o)
TTY_OBJS = libtty/src/termios.o libtty/src/tty.o libtty/src/ldisc.o \
           libtty/src/vt.o libtty/src/keys.o
CONSOLE_OBJS = libconsole/src/ctl.o
LOG_OBJS = liblog/proto.o liblog/client.o liblog/service.o
LIB_OBJS = $(BLOCK_OBJS) $(FAT32_OBJS) $(NET_OBJS) $(TTY_OBJS) $(CONSOLE_OBJS) $(LOG_OBJS)

ULIB_DIR = $(BARCH)/libs/user

define MUPIX_ARCHIVES
$(1)/libfat32.a: $(addprefix $(1)/,$(FAT32_OBJS))
$(1)/libblock.a: $(addprefix $(1)/,$(BLOCK_OBJS))
$(1)/libnet.a: $(addprefix $(1)/,$(NET_OBJS))
$(1)/libtty.a: $(addprefix $(1)/,$(TTY_OBJS))
$(1)/libconsole.a: $(addprefix $(1)/,$(CONSOLE_OBJS))
$(1)/liblog.a: $(addprefix $(1)/,$(LOG_OBJS))
endef

$(eval $(call MUPIX_ARCHIVES,$(ULIB_DIR)))
USER_FS_LIBS = $(ULIB_DIR)/libfat32.a $(ULIB_DIR)/libblock.a
USER_NET_LIBS = $(ULIB_DIR)/libnet.a
USER_TTY_LIBS = $(ULIB_DIR)/libtty.a
USER_CONSOLE_LIBS = $(ULIB_DIR)/libconsole.a
USER_LOG_LIBS = $(ULIB_DIR)/liblog.a
DEPFILES += $(addprefix $(ULIB_DIR)/,$(LIB_OBJS:.o=.d))

# L2 ships the log client before its first server consumer (logd, L3), so
# build the archive with every userspace image instead of letting it rot
# unbuilt.  It links nothing by itself.
ifneq ($(USER_GOALS),)
all: $(USER_LOG_LIBS)
endif

$(ULIB_DIR)/%.o: libs/%.c mk/libs.mk arch/$(ARCH)/make.config
	@mkdir -p $(dir $@)
	$(USER_CC_CMD) $(USER_CFLAGS_EFF) -Ilibs $(USER_DEPFLAGS) -c $< -o $@

# libtty's public header lives in libs/libtty/include/tty.h.
$(ULIB_DIR)/libtty/%.o: private USER_CFLAGS_EFF += -Ilibs/libtty/include

# libconsole's public header lives in libs/libconsole/include.
$(ULIB_DIR)/libconsole/%.o: private USER_CFLAGS_EFF += -Ilibs/libconsole/include -Ilibs/libtty/include

# liblog's public headers live in libs/liblog/include.
$(ULIB_DIR)/liblog/%.o: private USER_CFLAGS_EFF += -Ilibs/liblog/include

$(USER_FS_LIBS) $(USER_NET_LIBS) $(USER_TTY_LIBS) $(USER_CONSOLE_LIBS) $(USER_LOG_LIBS): mk/libs.mk
	$(AR) rcs $@.tmp $(filter %.o,$^)
	mv $@.tmp $@
