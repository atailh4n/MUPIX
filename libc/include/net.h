#ifndef LIBC_NET_H
#define LIBC_NET_H

#include <stdint.h>

/*
 * Minimal network interface for userland.
 *
 * IPv4 addresses are host-order 32-bit values: 10.0.2.15 is 0x0a00020f
 * (the kernel's NET_IP4 convention), so they can be compared and passed
 * straight to net_ping().
 *
 * net_resolve() and net_ping() are syscalls 70 and 71, a temporary
 * interface until MUPIX grows a socket API (see sdk/ABI.md).  Like every
 * libc wrapper they return -1 and set errno on failure:
 *
 *   net_resolve: ENOENT (name does not exist), ETIMEDOUT (DNS timeout),
 *                ENODEV (no network device), EINVAL (bad name)
 *   net_ping:    ETIMEDOUT (no reply), ENODEV (no network device)
 */

/* Parse "a.b.c.d" into @ip_out.  Returns 0 or -1 (malformed / not full). */
int net_aton(const char *s, uint32_t *ip_out);

/* Format @ip as "a.b.c.d" into @buf (at least 16 bytes); returns @buf. */
const char *net_ntoa(uint32_t ip, char *buf);

/* Resolve @name with DNS and store the A record in @ip_out.  0 or -1. */
int net_resolve(const char *name, uint32_t *ip_out);

/*
 * Send one ICMP echo request to @ip and wait for the reply.  @seq is
 * truncated to 16 bits; @rtt_ticks_out (may be NULL) receives the round
 * trip in 100 Hz kernel ticks.  Returns 0 or -1.
 */
int net_ping(uint32_t ip, uint32_t seq, uint32_t *rtt_ticks_out);

#endif /* LIBC_NET_H */
