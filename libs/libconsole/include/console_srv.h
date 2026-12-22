// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#ifndef MUPIX_LIBCONSOLE_CONSOLE_SRV_H
#define MUPIX_LIBCONSOLE_CONSOLE_SRV_H

#include <stddef.h>
#include <stdint.h>
#include <tty.h>

/*
 * libconsole - server side of the MUPIX console ABI.
 *
 * The CONS control protocol lives in <console.h> and is spoken by libc
 * (the client) and by every terminal owner (consrv for the kernel console,
 * dispsrv for the display terminal).  This library is the one
 * implementation of the request validation and application so the two
 * servers cannot drift apart:
 *
 *   console_ctl_size()   payload size per operation
 *   console_ctl_apply()  validate and apply one mapped request to a tty
 *   console_ctl_pgrp_valid()  existence check for a foreground group
 *   console_tty_defaults()   the raw-mode defaults a session starts with
 *
 * Nothing here touches IPC or shared memory: the caller owns the endpoint,
 * maps the payload page and sends the reply.  That keeps the code pure and
 * host-testable.
 */

/* Payload size of a control operation, 0 for an unknown one. */
size_t console_ctl_size(uint32_t op);

/*
 * Foreground process group validation.  Sessions and controlling
 * terminals are a later feature, so every process is in one implicit
 * session today and a group is "in the tty's session" exactly when it
 * exists.  kill(-pgid, 0) probes that; PID 1's group is accepted
 * explicitly because the -1 form of kill() means "every process".
 */
int console_ctl_pgrp_valid(int32_t pgid);

/*
 * Validate and apply one control request to @tty.  @op, @action and @len
 * are words[0..2] of the request; @payload is the mapped shared page of
 * @len bytes.  Returns 0 or a negative errno (-ENOTTY for an unknown
 * operation, -EINVAL for a bad length or a non-positive group, -EPERM for
 * an unknown group).  The caller serializes tty access around the call.
 */
int console_ctl_apply(tty_t *tty, uint32_t op, uint32_t action, void *payload,
                      uint32_t len);

/*
 * Console defaults for a session terminal: the shell and the other console
 * clients keep their own line editor and echo, so the tty is handed over
 * in raw mode.  ONLCR keeps the screen model and the kernel console in
 * sync for plain "\n" output.
 */
void console_tty_defaults(tty_t *tty);

#endif /* MUPIX_LIBCONSOLE_CONSOLE_SRV_H */
