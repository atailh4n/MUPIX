// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test: the L2 logging protocol (plan 00 §3.4).
 *
 * Compiles the real libs/liblog/proto.c against libc/include/log.h and
 * checks the ABI contract every producer/consumer shares: struct
 * sizes/offsets, record framing and validation, message/component
 * truncation, filter encoding and matching, the authority rules, the event
 * ID space and the privacy redaction helper.
 */
#include <log.h>
#include <log_proto.h>

#include <stddef.h>
#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(desc, cond)                                                      \
    do                                                                         \
    {                                                                          \
        if (cond)                                                              \
            printf("  ok   %s\n", desc);                                        \
        else                                                                   \
        {                                                                      \
            printf("  FAIL %s\n", desc);                                        \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static void test_abi_layout(void)
{
    printf("ABI layout:\n");

    CHECK("log_hdr_t is 56 bytes", sizeof(log_hdr_t) == 56);
    CHECK("log_hdr_t is 8-byte aligned", _Alignof(log_hdr_t) == 8);
    CHECK("log_hdr_t seq at 0", __builtin_offsetof(log_hdr_t, seq) == 0);
    CHECK("log_hdr_t mono_ns at 8", __builtin_offsetof(log_hdr_t, mono_ns) == 8);
    CHECK("log_hdr_t pid at 16", __builtin_offsetof(log_hdr_t, pid) == 16);
    CHECK("log_hdr_t generation at 20",
          __builtin_offsetof(log_hdr_t, generation) == 20);
    CHECK("log_hdr_t error at 24", __builtin_offsetof(log_hdr_t, error) == 24);
    CHECK("log_hdr_t event_id at 28", __builtin_offsetof(log_hdr_t, event_id) == 28);
    CHECK("log_hdr_t severity at 30", __builtin_offsetof(log_hdr_t, severity) == 30);
    CHECK("log_hdr_t component_len at 31",
          __builtin_offsetof(log_hdr_t, component_len) == 31);
    CHECK("log_hdr_t msg_len at 32", __builtin_offsetof(log_hdr_t, msg_len) == 32);
    CHECK("log_hdr_t flags at 34", __builtin_offsetof(log_hdr_t, flags) == 34);
    CHECK("log_hdr_t reserved at 36", __builtin_offsetof(log_hdr_t, reserved) == 36);
    CHECK("log_hdr_t component at 40", __builtin_offsetof(log_hdr_t, component) == 40);

    CHECK("log_write_req_t is 40 bytes", sizeof(log_write_req_t) == 40);
    CHECK("log_write_req_t msg at 40", __builtin_offsetof(log_write_req_t, msg) == 40);
    CHECK("log_write_req_t component at 24",
          __builtin_offsetof(log_write_req_t, component) == 24);
    CHECK("log_write_req_t flags at 16",
          __builtin_offsetof(log_write_req_t, flags) == 16);

    CHECK("log_filter_t is 48 bytes", sizeof(log_filter_t) == 48);
    CHECK("log_filter_t since_ns at 0", __builtin_offsetof(log_filter_t, since_ns) == 0);
    CHECK("log_filter_t until_ns at 8", __builtin_offsetof(log_filter_t, until_ns) == 8);
    CHECK("log_filter_t pid at 16", __builtin_offsetof(log_filter_t, pid) == 16);
    CHECK("log_filter_t generation at 20",
          __builtin_offsetof(log_filter_t, generation) == 20);
    CHECK("log_filter_t event_id at 24",
          __builtin_offsetof(log_filter_t, event_id) == 24);
    CHECK("log_filter_t min_severity at 26",
          __builtin_offsetof(log_filter_t, min_severity) == 26);
    CHECK("log_filter_t source at 27", __builtin_offsetof(log_filter_t, source) == 27);
    CHECK("log_filter_t component_len at 28",
          __builtin_offsetof(log_filter_t, component_len) == 28);
    CHECK("log_filter_t component at 32",
          __builtin_offsetof(log_filter_t, component) == 32);

    CHECK("log_query_req_t is 64 bytes", sizeof(log_query_req_t) == 64);
    CHECK("log_query_req_t filter at 16",
          __builtin_offsetof(log_query_req_t, filter) == 16);
    CHECK("log_query_resp_t is 16 bytes", sizeof(log_query_resp_t) == 16);
    CHECK("log_query_resp_t used_bytes at 12",
          __builtin_offsetof(log_query_resp_t, used_bytes) == 12);
    CHECK("log_stats_t is 80 bytes", sizeof(log_stats_t) == 80);
    CHECK("log_stats_t capacity_records at 64",
          __builtin_offsetof(log_stats_t, capacity_records) == 64);
    CHECK("log_stats_t degraded at 72",
          __builtin_offsetof(log_stats_t, degraded) == 72);

    CHECK("LOG_QUERY_BUF_SIZE is response + 256 KiB",
          LOG_QUERY_BUF_SIZE == 16 + 256u * 1024u);
    CHECK("LOG_WRITE_BUF_SIZE is header + 512", LOG_WRITE_BUF_SIZE == 552);
    CHECK("LOG_RECORD_MAX is 568", LOG_RECORD_MAX == 568);
}

static void test_record_framing(void)
{
    printf("record framing:\n");

    CHECK("empty message is one header", log_record_size(0) == 56);
    CHECK("1 byte rounds to 64", log_record_size(1) == 64);
    CHECK("8 bytes stay 64", log_record_size(8) == 64);
    CHECK("9 bytes round to 72", log_record_size(9) == 72);
    CHECK("max message is 568", log_record_size(LOG_MSG_MAX) == 568);

    uint8_t buf[LOG_RECORD_MAX];
    memset(buf, 0, sizeof(buf));
    log_hdr_t *hdr = (log_hdr_t *)buf;

    hdr->severity = LOG_SEV_INFO;
    hdr->component_len = 3;
    memcpy(hdr->component, "net", 3);
    hdr->msg_len = 10;
    memcpy((uint8_t *)buf + sizeof(*hdr), "0123456789", 10);

    CHECK("message follows the header",
          log_record_msg(hdr) == (const char *)buf + sizeof(*hdr));
    CHECK("valid record fits exactly", log_record_valid(hdr, 72) == 1);
    CHECK("valid record accepts extra room", log_record_valid(hdr, 200) == 1);
    CHECK("record without its message is rejected",
          log_record_valid(hdr, 71) == 0);
    CHECK("short buffer is rejected", log_record_valid(hdr, 20) == 0);

    hdr->component_len = LOG_COMP_MAX + 1;
    CHECK("component_len over the field is rejected",
          log_record_valid(hdr, 72) == 0);
    hdr->component_len = 3;
    hdr->msg_len = LOG_MSG_MAX + 1;
    CHECK("msg_len over the field is rejected", log_record_valid(hdr, 600) == 0);
    hdr->msg_len = 10;
    hdr->severity = LOG_SEV_MAX + 1;
    CHECK("unknown severity is rejected", log_record_valid(hdr, 72) == 0);
    hdr->severity = LOG_SEV_INFO;

    hdr->pid = 0;
    CHECK("pid 0 is a kernel record", log_record_source(hdr) == LOG_SRC_KERNEL);
    hdr->pid = 42;
    CHECK("pid != 0 is a user record", log_record_source(hdr) == LOG_SRC_USER);
}

static void test_truncation(void)
{
    printf("truncation:\n");

    char dst[LOG_MSG_MAX];
    int truncated = -1;
    char longmsg[LOG_MSG_MAX + 2];

    memset(longmsg, 'x', sizeof(longmsg));
    longmsg[LOG_MSG_MAX] = '\0';

    CHECK("short message fits",
          log_message_copy(dst, sizeof(dst), "hello", &truncated) == 5 &&
              truncated == 0);
    CHECK("exactly LOG_MSG_MAX fits",
          log_message_copy(dst, sizeof(dst), longmsg, &truncated) ==
                  LOG_MSG_MAX &&
              truncated == 0);

    longmsg[LOG_MSG_MAX] = 'y';
    longmsg[LOG_MSG_MAX + 1] = '\0';
    CHECK("one byte over is cut to LOG_MSG_MAX",
          log_message_copy(dst, sizeof(dst), longmsg, &truncated) ==
                  LOG_MSG_MAX &&
              truncated == 1);
    CHECK("a smaller destination cap is honored",
          log_message_copy(dst, 8, longmsg, &truncated) == 8 && truncated == 1);
    CHECK("NULL source is an empty message",
          log_message_copy(dst, sizeof(dst), NULL, &truncated) == 0 &&
              truncated == 0);

    /* Component field: 16 valid bytes, zero padded, never NUL terminated. */
    char comp[LOG_COMP_MAX];
    memset(comp, 0xA5, sizeof(comp));
    CHECK("17-byte component keeps 16",
          log_component_copy(comp, "0123456789abcdefg") == LOG_COMP_MAX);
    CHECK("component bytes are the first 16",
          memcmp(comp, "0123456789abcdef", LOG_COMP_MAX) == 0);

    char text[LOG_COMP_MAX + 1];
    log_component_text(text, comp, LOG_COMP_MAX);
    CHECK("display helper is NUL terminated at 15",
          strlen(text) == LOG_COMP_MAX - 1);

    memset(comp, 0xA5, sizeof(comp));
    CHECK("short component is copied",
          log_component_copy(comp, "net") == 3);
    CHECK("short component is zero padded",
          comp[0] == 'n' && comp[2] == 't' && comp[3] == '\0' &&
              comp[LOG_COMP_MAX - 1] == '\0');
    CHECK("NULL component is empty",
          log_component_copy(comp, NULL) == 0 && comp[0] == '\0');

    /* LOG_WRITE payload. */
    uint8_t payload[LOG_WRITE_BUF_SIZE];
    memset(payload, 0, sizeof(payload));
    log_write_req_t *req = (log_write_req_t *)payload;

    memset(longmsg, 'z', sizeof(longmsg));
    longmsg[LOG_MSG_MAX + 1] = '\0';

    size_t len = log_write_init(req, sizeof(payload), LOG_SEV_WARN,
                                LOG_EVENT_NET_ERROR, -5, "netsrv", longmsg);
    CHECK("write payload is header + max message", len == LOG_WRITE_BUF_SIZE);
    CHECK("write payload reports the cut",
          req->msg_len == LOG_MSG_MAX && (req->flags & LOG_F_TRUNCATED));
    CHECK("write payload keeps severity/event/error",
          req->severity == LOG_SEV_WARN && req->event_id == LOG_EVENT_NET_ERROR &&
              req->error == -5);
    CHECK("write payload keeps the component",
          req->component_len == 6 && memcmp(req->component, "netsrv", 6) == 0);
    CHECK("write payload size field", req->size == sizeof(log_write_req_t));

    len = log_write_init(req, sizeof(payload), LOG_SEV_INFO, 0, 0, "init", "ok");
    CHECK("short write payload length", len == sizeof(log_write_req_t) + 2);
    CHECK("short write payload is not flagged",
          req->msg_len == 2 && req->flags == 0);
    CHECK("invalid severity is refused",
          log_write_init(req, sizeof(payload), LOG_SEV_MAX + 1, 0, 0, "x",
                         "y") == 0);
    CHECK("too small a buffer is refused",
          log_write_init(req, sizeof(log_write_req_t) - 1, LOG_SEV_INFO, 0, 0,
                         "x", "y") == 0);
}

static void test_filter(void)
{
    printf("filter:\n");

    log_filter_t f;
    memset(&f, 0xA5, sizeof(f));
    log_filter_init(&f);
    CHECK("init clears the filter",
          f.since_ns == 0 && f.until_ns == 0 && f.pid == 0 &&
              f.generation == 0 && f.event_id == 0 && f.component_len == 0);
    CHECK("init keeps every source and the lowest severity",
          f.source == LOG_SRC_ALL && f.min_severity == LOG_SEV_TRACE);
    CHECK("default filter is valid", log_filter_valid(&f) == 1);

    f.min_severity = LOG_SEV_MAX + 1;
    CHECK("bad severity is invalid", log_filter_valid(&f) == 0);
    f.min_severity = LOG_SEV_INFO;
    f.source = 0x80;
    CHECK("unknown source bit is invalid", log_filter_valid(&f) == 0);
    f.source = LOG_SRC_KERNEL;
    f.component_len = LOG_COMP_MAX + 1;
    CHECK("component_len over the field is invalid",
          log_filter_valid(&f) == 0);
    f.component_len = 0;
    f.since_ns = 20;
    f.until_ns = 10;
    CHECK("inverted time bounds are invalid", log_filter_valid(&f) == 0);
    f.since_ns = 10;
    f.until_ns = 20;
    CHECK("ordered time bounds are valid", log_filter_valid(&f) == 1);

    /* Authority: no CAP_SYSLOG only sees itself. */
    memset(&f, 0, sizeof(f));
    log_filter_init(&f);
    CHECK("own defaults are allowed",
          log_filter_check(&f, 7, 3, 0) == LOG_FILTER_OK);
    f.pid = 7;
    f.generation = 3;
    CHECK("explicit own pid+generation is allowed",
          log_filter_check(&f, 7, 3, 0) == LOG_FILTER_OK);
    f.pid = 8;
    CHECK("another pid is denied", log_filter_check(&f, 7, 3, 0) ==
                                       LOG_FILTER_DENIED);
    f.pid = 7;
    f.generation = 2;
    CHECK("another generation is denied",
          log_filter_check(&f, 7, 3, 0) == LOG_FILTER_DENIED);
    f.source = LOG_SRC_KERNEL;
    CHECK("kernel-only source is denied without CAP_SYSLOG",
          log_filter_check(&f, 7, 3, 0) == LOG_FILTER_DENIED);
    CHECK("kernel-only source is allowed with CAP_SYSLOG",
          log_filter_check(&f, 7, 3, 1) == LOG_FILTER_OK);
    f.source = LOG_SRC_ALL;
    CHECK("CAP_SYSLOG may target anyone",
          log_filter_check(&f, 7, 3, 1) == LOG_FILTER_OK);
    f.min_severity = LOG_SEV_MAX + 1;
    CHECK("an invalid filter is reported before authority",
          log_filter_check(&f, 7, 3, 1) == LOG_FILTER_INVALID);

    /* Matching. */
    log_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.seq = 9;
    hdr.mono_ns = 100;
    hdr.pid = 7;
    hdr.generation = 3;
    hdr.event_id = LOG_EVENT_NET_ERROR;
    hdr.severity = LOG_SEV_ERROR;
    hdr.component_len = 6;
    memcpy(hdr.component, "netsrv", 6);

    log_filter_init(&f);
    CHECK("default filter matches", log_filter_match(&f, &hdr) == 1);

    f.min_severity = LOG_SEV_ERROR;
    CHECK("min severity is inclusive", log_filter_match(&f, &hdr) == 1);
    f.min_severity = LOG_SEV_FATAL;
    CHECK("higher min severity rejects", log_filter_match(&f, &hdr) == 0);
    f.min_severity = LOG_SEV_TRACE;

    f.source = LOG_SRC_KERNEL;
    CHECK("kernel source filter rejects a user record",
          log_filter_match(&f, &hdr) == 0);
    hdr.pid = 0;
    CHECK("kernel source filter accepts a kernel record",
          log_filter_match(&f, &hdr) == 1);
    hdr.pid = 7;
    f.source = LOG_SRC_ALL;

    f.pid = 8;
    CHECK("pid mismatch rejects", log_filter_match(&f, &hdr) == 0);
    f.pid = 7;
    f.generation = 2;
    CHECK("generation mismatch rejects", log_filter_match(&f, &hdr) == 0);
    f.generation = 3;
    f.event_id = LOG_EVENT_NET_LINK;
    CHECK("event mismatch rejects", log_filter_match(&f, &hdr) == 0);
    f.event_id = LOG_EVENT_NET_ERROR;
    CHECK("event match accepts", log_filter_match(&f, &hdr) == 1);

    f.since_ns = 101;
    CHECK("since is inclusive-low", log_filter_match(&f, &hdr) == 0);
    f.since_ns = 100;
    f.until_ns = 99;
    CHECK("until is inclusive-high", log_filter_match(&f, &hdr) == 0);
    f.until_ns = 100;
    CHECK("exact time bounds accept", log_filter_match(&f, &hdr) == 1);
    f.since_ns = 0;
    f.until_ns = 0;

    f.component_len = 3;
    memcpy(f.component, "net", 3);
    CHECK("component is a prefix match", log_filter_match(&f, &hdr) == 1);
    f.component_len = 7;
    memcpy(f.component, "netsrv2", 7);
    CHECK("longer component rejects", log_filter_match(&f, &hdr) == 0);
    f.component_len = 4;
    memcpy(f.component, "srv", 4);
    CHECK("non-prefix rejects", log_filter_match(&f, &hdr) == 0);
}

static void test_query_encoding(void)
{
    printf("query encoding:\n");

    log_filter_t f;
    log_filter_init(&f);
    f.min_severity = LOG_SEV_WARN;
    f.pid = 7;
    f.generation = 3;
    f.event_id = LOG_EVENT_VFS_MOUNT;
    f.component_len = 3;
    memcpy(f.component, "vfs", 3);

    log_query_req_t req;
    memset(&req, 0xA5, sizeof(req));
    log_query_init(&req, &f, 12, 5000, LOG_QUERY_MAX_BYTES + 1);

    CHECK("query size field", req.size == sizeof(log_query_req_t));
    CHECK("query index", req.index == 12);
    CHECK("query record cap is clamped",
          req.max_records == LOG_QUERY_MAX_RECORDS);
    CHECK("query byte cap is clamped", req.max_bytes == LOG_QUERY_MAX_BYTES);
    CHECK("query embeds the filter bytes",
          memcmp(&req.filter, &f, sizeof(f)) == 0);
    CHECK("query filter offset is where the server reads it",
          (const uint8_t *)&req.filter - (const uint8_t *)&req == 16);

    log_query_init(&req, NULL, 0, 0, 0);
    CHECK("NULL filter means defaults",
          req.filter.min_severity == LOG_SEV_TRACE &&
              req.filter.source == LOG_SRC_ALL);

    log_query_resp_t rep;
    memset(&rep, 0, sizeof(rep));
    rep.total = 100;
    rep.count = 8;
    rep.next_index = 20;
    rep.used_bytes = 400;
    CHECK("response fields are plain uint32",
          rep.total == 100 && rep.count == 8 && rep.next_index == 20 &&
              rep.used_bytes == 400);
}

static void test_event_and_status(void)
{
    printf("event space and status:\n");

    CHECK("event space mask", log_event_space(LOG_EVENT_NET_ERROR) ==
                                  LOG_EVENT_SPACE_NET);
    CHECK("kernel space", log_event_space(LOG_EVENT_KERNEL_PANIC) ==
                              LOG_EVENT_SPACE_KERNEL);
    CHECK("auth space", log_event_space(LOG_EVENT_AUTH_DENIED) ==
                            LOG_EVENT_SPACE_AUTH);
    CHECK("vfs space", log_event_space(LOG_EVENT_VFS_MOUNT) ==
                           LOG_EVENT_SPACE_VFS);
    CHECK("device space", log_event_space(LOG_EVENT_DEV_CLAIM) ==
                              LOG_EVENT_SPACE_DEVICE);
    CHECK("boot space", log_event_space(LOG_EVENT_SERVICE_START) ==
                            LOG_EVENT_SPACE_BOOT);
    CHECK("block space", log_event_space(LOG_EVENT_BLOCK_IO_ERROR) ==
                             LOG_EVENT_SPACE_BLOCK);

    CHECK("event spaces have names",
          strcmp(log_event_space_name(LOG_EVENT_NET_ERROR), "net") == 0 &&
              strcmp(log_event_space_name(LOG_EVENT_VFS_MOUNT), "vfs") == 0 &&
              strcmp(log_event_space_name(0x7700), "unknown") == 0);

    CHECK("known events have names",
          strcmp(log_event_name(LOG_EVENT_AUTH_DENIED), "auth.denied") == 0 &&
              strcmp(log_event_name(LOG_EVENT_NONE), "none") == 0);
    CHECK("unknown events return NULL", log_event_name(0x00FE) == NULL);

    CHECK("audit events are the L12 sources",
          log_event_is_audit(LOG_EVENT_AUTH_DENIED) &&
              log_event_is_audit(LOG_EVENT_VFS_ACCESS_ERROR) &&
              log_event_is_audit(LOG_EVENT_DEV_CLAIM) &&
              log_event_is_audit(LOG_EVENT_DEV_RELEASE) &&
              log_event_is_audit(LOG_EVENT_DEV_QUARANTINE) &&
              log_event_is_audit(LOG_EVENT_SERVICE_CRASH) &&
              log_event_is_audit(LOG_EVENT_SERVICE_RESTART));
    CHECK("ordinary events are not rate limited",
          !log_event_is_audit(LOG_EVENT_NONE) &&
              !log_event_is_audit(LOG_EVENT_BOOT_STAGE) &&
              !log_event_is_audit(LOG_EVENT_SERVICE_START) &&
              !log_event_is_audit(LOG_EVENT_NET_LINK));
    CHECK("audit window is one second", LOG_AUDIT_WINDOW_NS == 1000000000ull);

    CHECK("denials warn, faults and crashes error",
          log_event_severity(LOG_EVENT_AUTH_DENIED, 0) == LOG_SEV_WARN &&
              log_event_severity(LOG_EVENT_DEV_QUARANTINE, 0) ==
                  LOG_SEV_ERROR &&
              log_event_severity(LOG_EVENT_SERVICE_CRASH, 0) ==
                  LOG_SEV_ERROR &&
              log_event_severity(LOG_EVENT_KERNEL_PANIC, 0) == LOG_SEV_FATAL);
    CHECK("lifecycle events are informational",
          log_event_severity(LOG_EVENT_SERVICE_START, 0) == LOG_SEV_INFO &&
              log_event_severity(LOG_EVENT_DEV_CLAIM, 0) == LOG_SEV_INFO);
    CHECK("unclassified events follow their error",
          log_event_severity(0, 0) == LOG_SEV_INFO &&
              log_event_severity(0, -5) == LOG_SEV_ERROR);

    CHECK("severity names",
          strcmp(log_severity_name(LOG_SEV_TRACE), "TRACE") == 0 &&
              strcmp(log_severity_name(LOG_SEV_FATAL), "FATAL") == 0 &&
              strcmp(log_severity_name(LOG_SEV_MAX + 1), "UNKNOWN") == 0);

    CHECK("status word round-trips", log_status(log_status_word(-13)) == -13);
    CHECK("positive status round-trips", log_status(log_status_word(7)) == 7);
    CHECK("status only occupies the low 32 bits",
          log_status_word(-13) == 0x00000000FFFFFFF3ull);
    CHECK("protocol tag spells LOG1", LOG_IPC_PROTO == 0x4c4f4731u);
    CHECK("opcodes are distinct and ordered",
          LOG_OP_WRITE == 1u && LOG_OP_QUERY == 2u && LOG_OP_STATS == 3u &&
              LOG_OP_ATTACH_STORAGE == 4u && LOG_OP_DETACH_STORAGE == 5u);
    CHECK("envelope word roles are pinned",
          LOG_OP_WORD_OP == 0 && LOG_OP_WORD_LEN == 1 &&
              LOG_REP_WORD_STATUS == 0 && LOG_REP_WORD_LEN == 1);
}

static void test_message_format(void)
{
    printf("message formatting:\n");

    char out[64];
    size_t n = log_format(out, sizeof(out), "a%sb%c%d%u%x", "X", '!', -5, 7u,
                          0xABu);
    CHECK("printf subset formats", strcmp(out, "aXb!-57ab") == 0 && n == 9);

    n = log_format(out, sizeof(out), "pid=%u gen=%llu size=%zu", 42u,
                   7ull, (size_t)1234);
    CHECK("length modifiers format",
          strcmp(out, "pid=42 gen=7 size=1234") == 0);

    n = log_format(out, 8, "%s", "0123456789");
    CHECK("truncation is reported and terminated", n == 10 && out[7] == '\0');
    CHECK("truncated text is a prefix", memcmp(out, "0123456", 7) == 0);

    n = log_format(out, sizeof(out), "100%%");
    CHECK("percent escapes", strcmp(out, "100%") == 0 && n == 4);

    n = log_format(out, sizeof(out), "%p", (void *)0x1234);
    CHECK("pointer formats", strcmp(out, "0x1234") == 0 && n == 6);

    n = log_format(out, sizeof(out), "%s", (const char *)0);
    CHECK("NULL string is safe", strcmp(out, "(null)") == 0 && n == 6);
}

static void test_redaction(void)
{
    printf("privacy redaction:\n");

    char out[128];

    log_redact(out, sizeof(out), "password=hunter2");
    CHECK("password value is masked",
          strcmp(out, "password=[REDACTED]") == 0);

    log_redact(out, sizeof(out), "user=alice token=abc123 cmd=ls");
    CHECK("only the secret is masked",
          strcmp(out, "user=alice token=[REDACTED] cmd=ls") == 0);

    log_redact(out, sizeof(out), "\"token\": \"abc\"");
    CHECK("quoted JSON pair is masked",
          strcmp(out, "\"token\": \"[REDACTED]\"") == 0);

    log_redact(out, sizeof(out), "secret_key=xyz");
    CHECK("secret suffix is masked",
          strcmp(out, "secret_key=[REDACTED]") == 0);

    log_redact(out, sizeof(out), "monkey=bob");
    CHECK("a name merely containing a key is untouched",
          strcmp(out, "monkey=bob") == 0);

    log_redact(out, sizeof(out), "event_id=5 severity=INFO msg=hello");
    CHECK("ordinary fields are untouched",
          strcmp(out, "event_id=5 severity=INFO msg=hello") == 0);

    log_redact(out, sizeof(out), "$6$salt$hashvalue");
    CHECK("crypt hash is masked", strcmp(out, "[REDACTED]") == 0);

    log_redact(out, sizeof(out),
               "$argon2id$v=19$m=65536,t=3,p=4$c2FsdA$aGFzaA");
    CHECK("PHC string is masked", strcmp(out, "[REDACTED]") == 0);

    log_redact(out, sizeof(out), "authorization: Bearer abc123\nnext");
    CHECK("authorization masks the whole line",
          strcmp(out, "authorization: [REDACTED]\nnext") == 0);

    log_redact(out, sizeof(out), "password=hunter2");
    log_redact(out, 8, "password=hunter2");
    CHECK("small destination stays NUL terminated", out[7] == '\0');

    CHECK("empty destination is safe", log_redact(out, 0, "secret=x") == 0);
    CHECK("NULL source is an empty string",
          log_redact(out, sizeof(out), NULL) == 0 && out[0] == '\0');
}

int main(void)
{
    printf("log protocol\n");
    printf("------------\n");

    test_abi_layout();
    test_record_framing();
    test_truncation();
    test_filter();
    test_query_encoding();
    test_event_and_status();
    test_message_format();
    test_redaction();

    printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "PASSED", failures,
           failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
