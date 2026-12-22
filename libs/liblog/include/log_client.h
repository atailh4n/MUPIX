// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libs/liblog/include/log_client.h
#ifndef _MUPIX_LOG_CLIENT_H
#define _MUPIX_LOG_CLIENT_H

#include <log.h>
#include <stddef.h>
#include <stdint.h>

/*
 * liblog - logd IPC client (plan 00, L2).
 *
 * One handle owns the /services/log endpoint and one shared page used for
 * LOG_WRITE and LOG_STATS payloads.  LOG_QUERY allocates its larger buffer
 * per call because it is rare and its size is caller-controlled.
 *
 * A handle is NOT thread-safe: use one handle per thread, or serialize
 * calls yourself.  Every function returns 0 on success, or -1 with errno
 * set (the libc convention).  LOG_WRITE is a one-way non-blocking send, so
 * its success only means the message was queued.
 */

typedef struct log_client
{
    int ep;        /* /services/log endpoint */
    int buf_fd;    /* shared page for LOG_WRITE / LOG_STATS */
    void *buf;     /* mapping of buf_fd */
    size_t buf_size;
    int owns_ep;   /* close ep in log_client_destroy() */
} log_client_t;

/* Open /services/log and allocate the client page. */
int log_client_init(log_client_t *client);

/* Adopt an already-open endpoint (client does not own it). */
int log_client_init_ep(log_client_t *client, int ep);

void log_client_destroy(log_client_t *client);

/*
 * Send one record.  component and message are clipped to the wire limits;
 * a clipped message sets LOG_F_TRUNCATED in the request.
 */
int log_write(log_client_t *client, uint8_t severity, uint16_t event_id,
              int32_t error, const char *component, const char *message);

/*
 * Send a pre-built payload (log_write_req_t + message, payload_len bytes),
 * e.g. from log_write_init().  The payload is copied into the client page.
 */
int log_write_payload(log_client_t *client, const log_write_req_t *req,
                      size_t payload_len);

/*
 * Fetch a page of records.  On success *response describes the reply and
 * up to records_cap bytes of whole records are copied to records_out.
 */
int log_query(log_client_t *client, const log_filter_t *filter, uint32_t index,
              uint32_t max_records, void *records_out, size_t records_cap,
              log_query_resp_t *response);

/* Read the server counters into *stats. */
int log_stats(log_client_t *client, log_stats_t *stats);

/* Hand the storage directory to logd, or take it back. */
int log_attach_storage(log_client_t *client, int dir_fd);
int log_detach_storage(log_client_t *client);

#endif /* _MUPIX_LOG_CLIENT_H */
