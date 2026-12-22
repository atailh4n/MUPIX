// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
// libs/liblog/client.c
#include <log_client.h>
#include <log_proto.h>

#include <errno.h>
#include <fcntl.h>
#include <ipc.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * liblog - client side of the LOG_* protocol (plan 00, L2).
 *
 * Envelope layout and payload structures are documented in
 * libc/include/log.h; this file only does the IPC plumbing.  The client
 * page is one 4 KiB SHM object, enough for the largest LOG_WRITE payload
 * (LOG_WRITE_BUF_SIZE) and for LOG_STATS.
 */

#define LOG_CLIENT_PAGE     4096u
#define LOG_CLIENT_TIMEOUT_NS (5ull * 1000ull * 1000ull * 1000ull)
/* Attach may reconcile the whole ring into storage (one fsync per record),
 * so it gets a much longer deadline than a query. */
#define LOG_STORAGE_TIMEOUT_NS (120ull * 1000ull * 1000ull * 1000ull)

/* A page-aligned hint gives shm_map an address that is free by definition. */
static void *log_map_shm(int fd, size_t size)
{
    void *hint = mmap(0, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (hint == MAP_FAILED)
        return 0;
    if (munmap(hint, size) < 0)
        return 0;
    if (shm_map(fd, hint, SHM_WRITABLE) < 0)
        return 0;
    return hint;
}

static int log_reply_status(const mupix_ipc_msg_t *msg)
{
    const int32_t status = log_status(msg->words[LOG_REP_WORD_STATUS]);

    if (status < 0)
    {
        errno = (int)-status;
        return -1;
    }
    return 0;
}

int log_client_init_ep(log_client_t *client, int ep)
{
    if (!client || ep < 0)
    {
        errno = EINVAL;
        return -1;
    }

    memset(client, 0, sizeof(*client));
    client->ep = ep;
    client->buf_fd = -1;
    client->buf_size = LOG_CLIENT_PAGE;

    client->buf_fd = shm_create(LOG_CLIENT_PAGE);
    if (client->buf_fd < 0)
        return -1;
    fcntl(client->buf_fd, F_SETFD, FD_CLOEXEC);

    client->buf = log_map_shm(client->buf_fd, client->buf_size);
    if (!client->buf)
    {
        const int err = errno;
        close(client->buf_fd);
        client->buf_fd = -1;
        errno = err;
        return -1;
    }
    return 0;
}

int log_client_init(log_client_t *client)
{
    if (!client)
    {
        errno = EINVAL;
        return -1;
    }

    const int ep = service_open(LOG_SERVICE_NAME,
                                ACCESS_IPC_CALL | ACCESS_IPC_SEND);
    if (ep < 0)
        return -1;
    fcntl(ep, F_SETFD, FD_CLOEXEC);

    if (log_client_init_ep(client, ep) < 0)
    {
        const int err = errno;
        close(ep);
        errno = err;
        return -1;
    }
    client->owns_ep = 1;
    return 0;
}

void log_client_destroy(log_client_t *client)
{
    if (!client)
        return;
    if (client->buf)
    {
        shm_unmap(client->buf);
        client->buf = 0;
    }
    if (client->buf_fd >= 0)
    {
        close(client->buf_fd);
        client->buf_fd = -1;
    }
    if (client->owns_ep && client->ep >= 0)
    {
        close(client->ep);
        client->ep = -1;
        client->owns_ep = 0;
    }
}

/*
 * LOG_WRITE is one-way and non-blocking, so there is no reply that could
 * tell the sender when logd has consumed the payload.  Reusing the client
 * page would therefore race the server (it can overwrite the record before
 * logd copies it).  Hand every write its own page instead: the transferred
 * capability keeps it alive until logd closes it.
 */
static int log_send_write(log_client_t *client, const log_write_req_t *req,
                          size_t payload_len)
{
    if (!client || !req || payload_len < sizeof(*req) ||
        payload_len > LOG_WRITE_BUF_SIZE)
    {
        errno = EINVAL;
        return -1;
    }

    const int fd = shm_create(LOG_CLIENT_PAGE);
    if (fd < 0)
        return -1;
    void *page = log_map_shm(fd, LOG_CLIENT_PAGE);
    if (!page)
    {
        const int err = errno;
        close(fd);
        errno = err;
        return -1;
    }

    memcpy(page, req, payload_len);

    mupix_ipc_msg_t msg;
    ipc_msg_init(&msg, LOG_IPC_PROTO);
    msg.flags = IPC_FLAG_NONBLOCK;
    msg.cap_fd = fd;
    msg.cap_rights = ACCESS_READ;
    msg.words[LOG_OP_WORD_OP] = LOG_OP_WRITE;
    msg.words[LOG_OP_WORD_LEN] = payload_len;

    const int rc = ipc_send_v2(client->ep, &msg);
    const int err = errno;
    shm_unmap(page);
    close(fd);
    errno = err;
    return rc;
}

int log_write_payload(log_client_t *client, const log_write_req_t *req,
                      size_t payload_len)
{
    if (!client || !client->buf || !req || payload_len < sizeof(*req) ||
        payload_len < sizeof(*req) + req->msg_len ||
        payload_len > LOG_WRITE_BUF_SIZE || payload_len > client->buf_size ||
        req->msg_len > LOG_MSG_MAX ||
        req->component_len > LOG_COMP_MAX ||
        !log_severity_valid(req->severity))
    {
        errno = EINVAL;
        return -1;
    }

    if (client->buf != (void *)req)
        memcpy(client->buf, req, payload_len);
    return log_send_write(client, client->buf, payload_len);
}

int log_write(log_client_t *client, uint8_t severity, uint16_t event_id,
              int32_t error, const char *component, const char *message)
{
    if (!client || !client->buf)
    {
        errno = EINVAL;
        return -1;
    }

    const size_t len = log_write_init(client->buf, client->buf_size, severity,
                                      event_id, error, component, message);
    if (len == 0)
    {
        errno = EINVAL;
        return -1;
    }
    return log_send_write(client, client->buf, len);
}

int log_query(log_client_t *client, const log_filter_t *filter, uint32_t index,
              uint32_t max_records, void *records_out, size_t records_cap,
              log_query_resp_t *response)
{
    if (!client || !response || (!records_out && records_cap))
    {
        errno = EINVAL;
        return -1;
    }

    size_t max_bytes = records_cap;
    if (max_bytes > LOG_QUERY_MAX_BYTES)
        max_bytes = LOG_QUERY_MAX_BYTES;

    const size_t need = sizeof(log_query_resp_t) + max_bytes;
    const size_t size =
        (need + LOG_CLIENT_PAGE - 1) & ~(size_t)(LOG_CLIENT_PAGE - 1);

    const int fd = shm_create((unsigned int)size);
    if (fd < 0)
        return -1;

    void *page = log_map_shm(fd, size);
    if (!page)
    {
        const int err = errno;
        close(fd);
        errno = err;
        return -1;
    }

    log_query_init((log_query_req_t *)page, filter, index, max_records,
                   (uint32_t)max_bytes);

    mupix_ipc_msg_t msg;
    ipc_msg_init(&msg, LOG_IPC_PROTO);
    msg.cap_fd = fd;
    msg.cap_rights = ACCESS_READ | ACCESS_WRITE;
    msg.deadline_ns = LOG_CLIENT_TIMEOUT_NS;
    msg.words[LOG_OP_WORD_OP] = LOG_OP_QUERY;
    msg.words[LOG_OP_WORD_LEN] = size;

    int rc = ipc_call_v2(client->ep, &msg);
    if (rc == 0)
        rc = log_reply_status(&msg);
    if (rc == 0)
    {
        const log_query_resp_t *rep = page;

        if (rep->used_bytes > max_bytes ||
            rep->count > LOG_QUERY_MAX_RECORDS)
        {
            errno = EIO;
            rc = -1;
        }
        else
        {
            *response = *rep;
            if (rep->used_bytes && records_out)
                memcpy(records_out, (const uint8_t *)page + sizeof(*rep),
                       rep->used_bytes);
        }
    }

    const int err = errno;
    shm_unmap(page);
    close(fd);
    errno = err;
    return rc;
}

int log_stats(log_client_t *client, log_stats_t *stats)
{
    if (!client || !client->buf || !stats || client->buf_size < sizeof(*stats))
    {
        errno = EINVAL;
        return -1;
    }

    mupix_ipc_msg_t msg;
    ipc_msg_init(&msg, LOG_IPC_PROTO);
    msg.cap_fd = client->buf_fd;
    msg.cap_rights = ACCESS_READ | ACCESS_WRITE;
    msg.deadline_ns = LOG_CLIENT_TIMEOUT_NS;
    msg.words[LOG_OP_WORD_OP] = LOG_OP_STATS;
    msg.words[LOG_OP_WORD_LEN] = sizeof(log_stats_t);

    int rc = ipc_call_v2(client->ep, &msg);
    if (rc == 0)
        rc = log_reply_status(&msg);
    if (rc == 0)
        memcpy(stats, client->buf, sizeof(*stats));
    return rc;
}

int log_attach_storage(log_client_t *client, int dir_fd)
{
    if (!client || dir_fd < 0)
    {
        errno = EINVAL;
        return -1;
    }

    mupix_ipc_msg_t msg;
    ipc_msg_init(&msg, LOG_IPC_PROTO);
    msg.cap_fd = dir_fd;
    msg.deadline_ns = LOG_STORAGE_TIMEOUT_NS;
    msg.words[LOG_OP_WORD_OP] = LOG_OP_ATTACH_STORAGE;

    if (ipc_call_v2(client->ep, &msg) < 0)
        return -1;
    return log_reply_status(&msg);
}

int log_detach_storage(log_client_t *client)
{
    if (!client)
    {
        errno = EINVAL;
        return -1;
    }

    mupix_ipc_msg_t msg;
    ipc_msg_init(&msg, LOG_IPC_PROTO);
    msg.deadline_ns = LOG_STORAGE_TIMEOUT_NS;
    msg.words[LOG_OP_WORD_OP] = LOG_OP_DETACH_STORAGE;

    if (ipc_call_v2(client->ep, &msg) < 0)
        return -1;
    return log_reply_status(&msg);
}
