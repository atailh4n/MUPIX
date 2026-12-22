// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_IDS_H
#define MUPIX_IDS_H

#include <stdint.h>

/*
 * System identity table (Auth-A A11).
 *
 * This is the ONE table for the numeric identities used by the service
 * policy (/etc/mupix/services.policy), the device policy
 * (/etc/mupix/devices.policy) and the fssrv mount options.  The uid and gid
 * spaces are independent: uid 101 is logd while gid 101 is the net class.
 *
 * Reserved
 *   0            boot identity; init (PID 1) is the only process that
 *                keeps it.  It also owns the policy files.
 *   1..99        reserved for future system identities.
 *
 * Service uids (100..199)
 *   100  shell        /shell      administrator session
 *   101  logd         /logd       log server and log storage writer
 *   102  console      /consrv     console server
 *   103  block        /blksrv     block server
 *   104  fs           /fssrv      filesystem server
 *   105  net          /netsrv     network server
 *   106  proc         /procsrv    process server
 *   107  drvmgr       /drvmgr     driver manager
 *   108  display      /dispsrv    display server
 *   109  term         /term       display terminal client
 *   110  driver       /drv_*      driver instances
 *   111  policytest   /policytest boot policy self-test
 *   112  svcctl       /svcctl     service control client
 *   113  drvctl       /drvctl     driver control client
 *   114  powerctl     /powerctl   power request client (no capabilities)
 *
 * Device/terminal class gids (100..199)
 *   100  disk         block devices
 *   101  net          network devices
 *   102  input        input devices (PS/2, virtio-input, ...)
 *   103  tty          console and terminal endpoints
 *   104  display      display/GPU devices
 *   105  audio        audio devices
 *   106  usb          USB controllers
 *
 * Service private gids (200..299), one per service:
 *   200 shell   201 logd    202 console  203 block   204 fs
 *   205 net     206 proc    207 drvmgr   208 display 209 term
 *   210 driver  211 policytest  212 svcctl  213 drvctl  214 powerctl
 *
 * In a policy file a gid may be written as a name: a device/terminal class
 * ("net", "disk", ...) or a service private group ("svc-net", "svc-drvmgr").
 */
#define MUPIX_UID_BOOT 0u
#define MUPIX_GID_BOOT 0u

#define MUPIX_GID_DISK    100u
#define MUPIX_GID_NET     101u
#define MUPIX_GID_INPUT   102u
#define MUPIX_GID_TTY     103u
#define MUPIX_GID_DISPLAY 104u
#define MUPIX_GID_AUDIO   105u
#define MUPIX_GID_USB     106u

#define MUPIX_UID_SHELL      100u
#define MUPIX_UID_LOGD       101u
#define MUPIX_UID_CONSOLE    102u
#define MUPIX_UID_BLOCK      103u
#define MUPIX_UID_FS         104u
#define MUPIX_UID_NET        105u
#define MUPIX_UID_PROC       106u
#define MUPIX_UID_DRVMGR     107u
#define MUPIX_UID_DISPLAY    108u
#define MUPIX_UID_TERM       109u
#define MUPIX_UID_DRIVER     110u
#define MUPIX_UID_POLICYTEST 111u
#define MUPIX_UID_SVCCTL     112u
#define MUPIX_UID_DRVCTL     113u
#define MUPIX_UID_POWERCTL   114u

#define MUPIX_GID_SVC_SHELL      200u
#define MUPIX_GID_SVC_LOGD       201u
#define MUPIX_GID_SVC_CONSOLE    202u
#define MUPIX_GID_SVC_BLOCK      203u
#define MUPIX_GID_SVC_FS         204u
#define MUPIX_GID_SVC_NET        205u
#define MUPIX_GID_SVC_PROC       206u
#define MUPIX_GID_SVC_DRVMGR     207u
#define MUPIX_GID_SVC_DISPLAY    208u
#define MUPIX_GID_SVC_TERM       209u
#define MUPIX_GID_SVC_DRIVER     210u
#define MUPIX_GID_SVC_POLICYTEST 211u
#define MUPIX_GID_SVC_SVCCTL     212u
#define MUPIX_GID_SVC_DRVCTL     213u
#define MUPIX_GID_SVC_POWERCTL   214u

/* Sentinel for an unknown name. */
#define MUPIX_ID_NONE 0xFFFFFFFFu

/* Resolve a symbolic uid/gid used in policy files; MUPIX_ID_NONE if unknown. */
uint32_t mupix_uid_from_name(const char *name);
uint32_t mupix_gid_from_name(const char *name);

#endif /* MUPIX_IDS_H */
