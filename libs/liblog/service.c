// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libs/liblog/service.c
#include <log_service.h>
#include <log_proto.h>

#include <errno.h>
#include <string.h>
#include <time.h>

/*
 * liblog - best-effort service logging (plan 00 L5/L12).
 *
 * The log is never a dependency: a service keeps running while logd is
 * absent and records start flowing once it appears.  Reopen attempts are
 * bounded to one per LOG_AUDIT_WINDOW_NS so a dead logd cannot turn every
 * event into a registry round trip.
 */

static uint64_t service_now_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void service_set_component(log_service_t *svc, const char *component)
{
    size_t len = 0;

    if (component)
    {
        while (len < LOG_COMP_MAX && component[len])
            len++;
    }
    memset(svc->component, 0, sizeof(svc->component));
    if (len)
        memcpy(svc->component, component, len);
    svc->component[LOG_COMP_MAX] = '\0';
    svc->component_len = (uint8_t)len;
}

int log_service_open(log_service_t *svc, const char *component)
{
    if (!svc || !component)
    {
        errno = EINVAL;
        return -1;
    }

    memset(svc, 0, sizeof(*svc));
    svc->client.ep = -1;
    svc->client.buf_fd = -1;
    service_set_component(svc, component);

    if (log_client_init(&svc->client) < 0)
    {
        svc->client.ep = -1;
        svc->client.buf_fd = -1;
        return -1;
    }
    svc->active = 1;
    return 0;
}

int log_service_open_ep(log_service_t *svc, const char *component, int ep)
{
    if (!svc || !component || ep < 0)
    {
        errno = EINVAL;
        return -1;
    }

    memset(svc, 0, sizeof(*svc));
    svc->client.ep = -1;
    svc->client.buf_fd = -1;
    service_set_component(svc, component);

    if (log_client_init_ep(&svc->client, ep) < 0)
    {
        svc->client.ep = -1;
        svc->client.buf_fd = -1;
        return -1;
    }
    svc->active = 1;
    return 0;
}

void log_service_close(log_service_t *svc)
{
    if (!svc)
        return;
    if (svc->active)
        log_client_destroy(&svc->client);
    svc->active = 0;
    svc->client.ep = -1;
    svc->client.buf_fd = -1;
}

static int service_ensure(log_service_t *svc)
{
    const uint64_t now = service_now_ns();

    if (!svc || svc->active)
        return svc ? 0 : -1;
    if (now && now < svc->retry_ns)
        return -1;

    /* log_service_open() clears the struct, so hand it a private copy. */
    char component[LOG_COMP_MAX + 1];
    memcpy(component, svc->component, sizeof(component));

    if (log_service_open(svc, component) < 0)
    {
        svc->retry_ns = now ? now + LOG_AUDIT_WINDOW_NS : 0;
        return -1;
    }
    return 0;
}

static int service_emit(log_service_t *svc, uint8_t severity, uint16_t event_id,
                        int32_t error, const char *fmt, va_list ap)
{
    if (!svc || !fmt || !log_severity_valid(severity))
        return -1;
    if (service_ensure(svc) < 0)
        return -1;

    char raw[LOG_MSG_MAX + 1];
    char safe[LOG_MSG_MAX + 1];

    log_vformat(raw, sizeof(raw), fmt, ap);
    log_redact(safe, sizeof(safe), raw);

    if (log_write(&svc->client, severity, event_id, error, svc->component,
                  safe) < 0)
    {
        /* A full queue is transient; a dead service is retried later. */
        if (errno != EAGAIN && errno != EWOULDBLOCK)
        {
            log_service_close(svc);
            const uint64_t now = service_now_ns();
            svc->retry_ns = now ? now + LOG_AUDIT_WINDOW_NS : 0;
        }
        return -1;
    }
    return 0;
}

int log_service_event(log_service_t *svc, uint16_t event_id, int32_t error,
                      const char *fmt, ...)
{
    va_list ap;
    int rc;

    va_start(ap, fmt);
    rc = service_emit(svc, log_event_severity(event_id, error), event_id,
                      error, fmt, ap);
    va_end(ap);
    return rc;
}

int log_service_note(log_service_t *svc, uint8_t severity, uint16_t event_id,
                     int32_t error, const char *fmt, ...)
{
    va_list ap;
    int rc;

    va_start(ap, fmt);
    rc = service_emit(svc, severity, event_id, error, fmt, ap);
    va_end(ap);
    return rc;
}
