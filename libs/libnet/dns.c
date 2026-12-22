// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <errno.h>
#include <libnet/net.h>
#include <libnet/platform.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/*
 * A minimal DNS stub resolver (RFC 1035): A records over UDP, one
 * question, recursion desired, two bounded attempts.
 *
 * The message code is split into pure helpers - dns_build_query() and
 * dns_parse_response() - that touch no kernel state and are compiled
 * straight into the host test.  dns_resolve() is the only part that uses
 * the network: it binds an ephemeral UDP port, sends the query and pumps
 * the device until a matching answer arrives or the deadline passes.
 *
 * Names are handled as lowercase, dot-separated text without a trailing
 * dot.  Compression pointers are the dangerous part of DNS parsing: they
 * can point anywhere, including at themselves.  name_decode() therefore
 * checks every byte against the real message length, requires each
 * pointer to point strictly backwards (so every jump makes progress
 * towards offset 0 and a loop is impossible) and caps the number of
 * jumps anyway.
 */

#define DNS_HDR_LEN 12

#define DNS_FLAG_QR  0x8000u
#define DNS_FLAG_RD  0x0100u
#define DNS_RCODE_MASK 0x000fu

#define DNS_TYPE_A     1
#define DNS_TYPE_CNAME 5
#define DNS_CLASS_IN   1

#define DNS_DEFAULT_SERVER  NET_IP4(10, 0, 2, 3)
#define DNS_EPHEMERAL_FIRST 49152u
#define DNS_EPHEMERAL_COUNT 16384u

static uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/* Lowercase, strip trailing dots.  Returns 0 or -1 (empty / too long). */
static int name_normalize(const char *in, char *out, size_t cap)
{
    size_t n = 0;

    if (!in)
        return -1;
    while (in[n])
        n++;
    while (n > 0 && in[n - 1] == '.')
        n--;
    if (n == 0 || n >= cap)
        return -1;

    for (size_t i = 0; i < n; i++)
    {
        const char c = in[i];

        out[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    out[n] = '\0';
    return 0;
}

/* Encode a text name as length-prefixed labels plus the root byte. */
static int name_encode(const char *name, uint8_t *buf, size_t cap)
{
    size_t n = 0, start = 0, out = 0, wire = 0;

    if (!name || !buf)
        return -1;
    while (name[n])
        n++;
    while (n > 0 && name[n - 1] == '.')
        n--;
    if (n == 0)
        return -1;

    for (size_t i = 0; i <= n; i++)
    {
        if (i != n && name[i] != '.')
            continue;

        const size_t llen = i - start;

        if (llen == 0 || llen > 63)
            return -1;
        wire += 1 + llen;
        if (wire + 1 > 255) /* labels plus the root byte */
            return -1;
        if (out + 1 + llen > cap)
            return -1;

        buf[out++] = (uint8_t)llen;
        for (size_t k = 0; k < llen; k++)
            buf[out++] = (uint8_t)name[start + k];
        start = i + 1;
    }

    if (out + 1 > cap)
        return -1;
    buf[out++] = 0; /* root */
    return (int)out;
}

/*
 * Read a possibly compressed name at @off into @out (lowercase labels
 * joined with dots, no trailing dot).  *next is the offset just past the
 * name at its original position.  Returns 0 or -1.
 */
static int name_decode(const uint8_t *msg, size_t len, size_t off, char *out,
                       size_t outcap, size_t *next)
{
    size_t pos = off, outn = 0, jumps = 0;
    int first = 1;

    if (!msg || !out || outcap < 2)
        return -1;

    for (;;)
    {
        if (pos >= len)
            return -1;

        const uint8_t c = msg[pos];

        if ((c & 0xc0u) == 0xc0u)
        {
            if (pos + 1 >= len)
                return -1;
            const size_t target = ((size_t)(c & 0x3fu) << 8) | msg[pos + 1];

            /* Strictly backwards: a self or forward pointer is a loop. */
            if (target >= pos)
                return -1;
            if (++jumps > NET_DNS_MAX_JUMPS)
                return -1;
            if (first)
            {
                *next = pos + 2;
                first = 0;
            }
            pos = target;
            continue;
        }
        if (c & 0xc0u) /* reserved label type */
            return -1;
        if (c == 0)
        {
            if (first)
                *next = pos + 1;
            out[outn] = '\0';
            return 0;
        }

        if (pos + 1 + c > len)
            return -1;
        if (outn != 0)
        {
            if (outn + 1 >= outcap)
                return -1;
            out[outn++] = '.';
        }
        if (outn + c >= outcap)
            return -1;
        for (size_t i = 0; i < c; i++)
        {
            const uint8_t ch = msg[pos + 1 + i];

            out[outn++] = (ch >= 'A' && ch <= 'Z')
                              ? (char)(ch - 'A' + 'a')
                              : (char)ch;
        }
        pos += 1 + c;
    }
}

int dns_build_query(const char *name, uint16_t id, uint8_t *buf, size_t cap)
{
    size_t off = DNS_HDR_LEN;
    int n;

    if (!buf || cap < DNS_HDR_LEN + 4 + 1)
        return -1;

    memset(buf, 0, DNS_HDR_LEN);
    put_be16(buf + 0, id);
    put_be16(buf + 2, DNS_FLAG_RD); /* standard query, recursion desired */
    put_be16(buf + 4, 1);           /* one question */

    n = name_encode(name, buf + off, cap - off - 4);
    if (n < 0)
        return -1;
    off += (size_t)n;

    put_be16(buf + off, DNS_TYPE_A);
    off += 2;
    put_be16(buf + off, DNS_CLASS_IN);
    off += 2;

    return (int)off;
}

int dns_parse_response(const uint8_t *msg, size_t len, uint16_t id,
                       const char *name, uint32_t *ip_out)
{
    char query[NET_DNS_MAX_NAME];
    char target[NET_DNS_MAX_NAME];
    char owner[NET_DNS_MAX_NAME];
    char alias[NET_DNS_MAX_NAME];
    uint16_t flags, qdcount, ancount;
    size_t off = DNS_HDR_LEN;

    if (!msg || !name || !ip_out || len < DNS_HDR_LEN)
        return -EINVAL;
    if (get_be16(msg) != id)
        return -EINVAL;

    flags = get_be16(msg + 2);
    if (!(flags & DNS_FLAG_QR)) /* a query, not a response */
        return -EINVAL;

    qdcount = get_be16(msg + 4);
    ancount = get_be16(msg + 6);
    if (qdcount == 0)
        return -EINVAL;

    if (name_normalize(name, query, sizeof(query)) != 0)
        return -EINVAL;

    /* The question section must echo exactly what was asked. */
    for (uint16_t i = 0; i < qdcount; i++)
    {
        if (name_decode(msg, len, off, owner, sizeof(owner), &off) != 0)
            return -EINVAL;
        if (off + 4 > len)
            return -EINVAL;
        if (strcmp(owner, query) != 0 || get_be16(msg + off) != DNS_TYPE_A ||
            get_be16(msg + off + 2) != DNS_CLASS_IN)
            return -EINVAL;
        off += 4;
    }

    switch (flags & DNS_RCODE_MASK)
    {
    case 0:
        break;
    case 3: /* NXDOMAIN */
        return -ENOENT;
    default:
        return -EIO;
    }

    strcpy(target, query);

    for (uint16_t i = 0; i < ancount; i++)
    {
        uint16_t type, dns_class, rdlength;

        if (name_decode(msg, len, off, owner, sizeof(owner), &off) != 0)
            return -EINVAL;
        if (off + 10 > len)
            return -EINVAL;

        type = get_be16(msg + off);
        dns_class = get_be16(msg + off + 2);
        rdlength = get_be16(msg + off + 8);
        off += 10;

        if (off + rdlength > len)
            return -EINVAL; /* truncated answer */

        if (dns_class == DNS_CLASS_IN)
        {
            if (type == DNS_TYPE_A && rdlength == 4 &&
                strcmp(owner, target) == 0)
            {
                *ip_out = get_be32(msg + off);
                return 0;
            }
            if (type == DNS_TYPE_CNAME)
            {
                size_t next;

                if (name_decode(msg, len, off, alias, sizeof(alias), &next) != 0)
                    return -EINVAL;
                if (strcmp(owner, target) == 0)
                    strcpy(target, alias);
            }
            /* AAAA and every other type are ignored. */
        }

        off += rdlength;
    }

    return -ENOENT; /* no A record for the name */
}

/* ------------------------------------------------------------------ */
/* Live resolver                                                       */
/* ------------------------------------------------------------------ */

static uint32_t dns_server_ip = DNS_DEFAULT_SERVER;
static uint16_t dns_server_port_val = NET_DNS_PORT;

void dns_set_server(uint32_t ip)
{
    dns_server_ip = ip ? ip : DNS_DEFAULT_SERVER;
}

uint32_t dns_server(void)
{
    return dns_server_ip;
}

void dns_set_server_port(uint16_t port)
{
    dns_server_port_val = port ? port : NET_DNS_PORT;
}

uint16_t dns_server_port(void)
{
    return dns_server_port_val;
}

typedef struct dns_wait
{
    uint16_t id;
    uint32_t server_ip;
    uint16_t server_port;
    const char *name;
    int done;
    int rc;
    uint32_t ip;
} dns_wait_t;

static void dns_udp_handler(uint32_t src_ip, uint16_t src_port,
                            uint16_t dst_port, const uint8_t *data,
                            size_t len, void *ctx)
{
    dns_wait_t *w = ctx;

    (void)dst_port;
    if (!w || src_ip != w->server_ip || src_port != w->server_port)
        return;
    if (len < DNS_HDR_LEN || get_be16(data) != w->id)
        return;

    w->rc = dns_parse_response(data, len, w->id, w->name, &w->ip);
    w->done = 1;
}

int dns_resolve_server(const char *name, uint32_t server_ip,
                       uint16_t server_port, uint32_t *ip_out)
{
    uint8_t query[NET_DNS_MAX_MSG];
    netdev_t *dev = net_first();
    const uint32_t target_ip = server_ip ? server_ip : dns_server_ip;
    const uint16_t target_port = server_port ? server_port : dns_server_port_val;
    uint16_t id;
    int qlen;

    if (!name || !ip_out)
        return -EINVAL;
    if (!dev)
        return -ENODEV;

    id = (uint16_t)net_random_u32();
    qlen = dns_build_query(name, id, query, sizeof(query));
    if (qlen < 0)
        return -EINVAL;

    for (int attempt = 0; attempt < NET_DNS_RETRIES; attempt++)
    {
        dns_wait_t wait;
        uint16_t port = 0;
        int bound = 0;

        memset(&wait, 0, sizeof(wait));
        wait.id = id;
        wait.server_ip = target_ip;
        wait.server_port = target_port;
        wait.name = name;
        wait.rc = -ETIMEDOUT;

        /* An ephemeral source port; retry on the rare collision. */
        for (int tries = 0; tries < 8 && !bound; tries++)
        {
            port = (uint16_t)(DNS_EPHEMERAL_FIRST +
                              net_random_u32() % DNS_EPHEMERAL_COUNT);
            if (udp_bind(port, dns_udp_handler, &wait) == 0)
                bound = 1;
        }
        if (!bound)
            return -EAGAIN;

        if (udp_send(target_ip, port, target_port, query,
                     (size_t)qlen) != 0)
        {
            udp_unbind(port);
            return -EIO;
        }

        const uint64_t deadline = net_ticks() + NET_DNS_TIMEOUT_TICKS;

        for (uint32_t i = 0; !wait.done && i < NET_WAIT_ITERS; i++)
        {
            net_poll(dev);
            if (net_ticks() >= deadline)
                break;
        }
        udp_unbind(port);

        if (wait.done)
        {
            if (wait.rc == 0)
            {
                *ip_out = wait.ip;
                return 0;
            }
            return wait.rc; /* NXDOMAIN and friends: retrying is pointless */
        }
    }

    return -ETIMEDOUT;
}

int dns_resolve(const char *name, uint32_t *ip_out)
{
    return dns_resolve_server(name, 0, 0, ip_out);
}
