// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libs/liblog/include/log_service.h
#ifndef _MUPIX_LOG_SERVICE_H
#define _MUPIX_LOG_SERVICE_H

#include <log.h>
#include <log_client.h>
#include <stdarg.h>
#include <stdint.h>

/*
 * liblog - best-effort logging for services (plan 00 L5/L12).
 *
 * A service must never block on, or die because of, the log.  A
 * log_service_t therefore starts inactive when logd is not reachable yet
 * and retries at most once per second from the next event; every call
 * returns -1 silently while the log is unavailable.  Console output stays
 * the caller's business: these helpers only mirror events into logd.
 *
 * Messages are formatted with log_format(), redacted with log_redact()
 * (L13) and sent as one LOG_WRITE record.  The component name is set once
 * at open and carried by every record.
 */
typedef struct log_service
{
    log_client_t client;
    uint64_t retry_ns;  /* no reopen attempt before this monotonic time */
    uint8_t component_len;
    uint8_t active;     /* logd client usable */
    char component[LOG_COMP_MAX + 1]; /* NUL terminated copy */
} log_service_t;

/* Open /services/log.  Returns 0 when records can be sent, -1 otherwise
 * (the service keeps running). */
int log_service_open(log_service_t *svc, const char *component);

/* Adopt an already-open /services/log endpoint (e.g. init's capability). */
int log_service_open_ep(log_service_t *svc, const char *component, int ep);

void log_service_close(log_service_t *svc);

/* Emit one record with the event's default severity (log_event_severity). */
int log_service_event(log_service_t *svc, uint16_t event_id, int32_t error,
                      const char *fmt, ...);

/* Emit one record with an explicit severity. */
int log_service_note(log_service_t *svc, uint8_t severity, uint16_t event_id,
                     int32_t error, const char *fmt, ...);

#endif /* _MUPIX_LOG_SERVICE_H */
