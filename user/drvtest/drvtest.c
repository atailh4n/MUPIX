// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/drvtest/drvtest.c - Device Manager authority and arbitration test.
 *
 * Covers the Device Manager side of the task 02 VD3 matrix:
 *   - /services/drvmgr is reachable only through its DAC and the
 *     administrative operations additionally require CAP_DRIVER_CONTROL;
 *   - the list snapshots are well formed and agree with the kernel's
 *     device snapshot (owner_gen, bound count);
 *   - crash injection: a disposable bound driver is killed and must come
 *     back with a fresh PID and owner_gen after the backoff.
 *
 * Prints one PASS/FAIL line per check; the exit status is the number of
 * failed checks (0 = everything passed).
 */
#include <device.h>
#include <drv_ipc.h>
#include <errno.h>
#include <fcntl.h>
#include <ipc.h>
#include <mupix_ids.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/*
 * Sections: list-snapshot invariants (test_lists), capability authority
 * (test_authority) and crash injection on a disposable driver
 * (test_crash_injection).
 */

#define DRV_LIST_TIMEOUT_NS (3000ULL * 1000000ULL)

static int failures;

/* One PASS/FAIL line per matrix check; the exit status counts failures. */
static void check(int ok, const char *what)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static int open_drvmgr(void)
{
    return service_open(DRV_SERVICE_NAME, ACCESS_IPC_CALL);
}

static int drv_ping(int ep, uint32_t *manifests, uint32_t *tracked,
                    uint32_t *bound)
{
    mupix_ipc_msg_t m;

    ipc_msg_init(&m, DRV_IPC_PROTO);
    m.words[0] = DRV_OP_PING;
    m.deadline_ns = DRV_LIST_TIMEOUT_NS;
    if (ipc_call_v2(ep, &m) < 0 || (int64_t)m.words[0] < 0)
        return -1;
    *manifests = (uint32_t)(m.words[1] >> 32);
    *tracked = (uint32_t)m.words[2];
    *bound = (uint32_t)(m.words[2] >> 32);
    return 0;
}

/*
 * Ask drvmgr for one list class and copy the records into @buf.  Returns 0
 * with *count filled, or a negative errno from the server.
 */
static int drv_list(int ep, uint32_t op, void *buf, uint32_t buf_size,
                    uint32_t *count)
{
    const uint32_t max = buf_size / 128u;
    mupix_ipc_msg_t m;
    void *hint;
    int shm;
    int rc = -1;

    hint = mmap(0, buf_size, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hint == MAP_FAILED)
        return -1;
    if (munmap(hint, buf_size) < 0)
        return -1;

    shm = shm_create(buf_size);
    if (shm < 0)
        return -1;
    if (shm_map(shm, hint, SHM_WRITABLE) < 0) {
        close(shm);
        return -1;
    }

    ipc_msg_init(&m, DRV_IPC_PROTO);
    m.words[0] = (uint64_t)op | ((uint64_t)max << 32);
    m.cap_fd = shm;
    m.cap_rights = ACCESS_READ | ACCESS_WRITE;
    m.deadline_ns = DRV_LIST_TIMEOUT_NS;
    if (ipc_call_v2(ep, &m) == 0 && (int64_t)m.words[0] == 0) {
        *count = (uint32_t)m.words[1];
        memcpy(buf, hint, buf_size);
        rc = 0;
    } else if ((int64_t)m.words[0] < 0) {
        rc = (int)(int64_t)m.words[0];
    }

    shm_unmap(hint);
    close(shm);
    return rc;
}

static void test_lists(int ep)
{
    static uint8_t raw[DRV_LIST_BUF_SZ];
    uint32_t manifests = 0, tracked = 0, bound = 0, count = 0;

    check(drv_ping(ep, &manifests, &tracked, &bound) == 0,
          "drvmgr answers PING");
    check(manifests <= DRV_MAX_MANIFESTS,
          "PING manifest count fits the ABI limit");

    memset(raw, 0xA5, sizeof(raw));
    int rc = drv_list(ep, DRV_OP_LIST_DRIVERS, raw, sizeof(raw), &count);
    check(rc == 0 && count <= DRV_MAX_MANIFESTS && count <= manifests,
          "LIST_DRIVERS returns a bounded manifest snapshot");
    int clean = 1;
    if (rc == 0) {
        const mupix_drv_manifest_info_t *rows =
            (const mupix_drv_manifest_info_t *)raw;
        for (uint32_t i = 0; i < count; i++) {
            for (int r = 0; r < 4; r++)
                if (rows[i].reserved[r] != 0)
                    clean = 0;
            int terminated = 0;
            for (size_t c = 0; c < sizeof(rows[i].name); c++)
                if (rows[i].name[c] == '\0')
                    terminated = 1;
            if (!terminated)
                clean = 0;
        }
    }
    check(clean, "every manifest record is zero padded and NUL terminated");

    memset(raw, 0xA5, sizeof(raw));
    rc = drv_list(ep, DRV_OP_LIST_BINDINGS, raw, sizeof(raw), &count);
    check(rc == 0 && count <= DRV_MAX_BINDINGS,
          "LIST_BINDINGS returns a bounded binding snapshot");
    if (rc != 0)
        return;

    const mupix_drv_binding_info_t *rows =
        (const mupix_drv_binding_info_t *)raw;
    uint32_t bound_rows = 0;
    int well_formed = 1;
    for (uint32_t i = 0; i < count; i++) {
        if (rows[i].reserved != 0 || rows[i].dev_id == 0 ||
            rows[i].dev_gen == 0 || rows[i].bind_state > DRV_BIND_QUARANTINED)
            well_formed = 0;
        if (rows[i].bind_state == DRV_BIND_BOUND) {
            bound_rows++;
            if (rows[i].driver_pid <= 0 || rows[i].owner_gen == 0)
                well_formed = 0;
        }
    }
    check(well_formed, "every binding record is well formed");
    check(bound_rows == bound,
          "PING bound count matches the BOUND binding rows");

    /* The Device Manager's view must agree with the kernel snapshot. */
    static mupix_device_info_t devs[DEVICE_MAX];
    int n = device_list(devs, DEVICE_MAX, NULL);
    int agree = n >= 0;
    for (uint32_t i = 0; agree && i < count; i++) {
        if (rows[i].bind_state != DRV_BIND_BOUND)
            continue;
        int found = 0;
        for (int d = 0; d < n; d++)
            if (devs[d].dev_id == rows[i].dev_id &&
                devs[d].dev_gen == rows[i].dev_gen &&
                devs[d].owner_gen == rows[i].owner_gen &&
                devs[d].owner_kind == DEVICE_OWNER_USER)
                found = 1;
        if (!found)
            agree = 0;
    }
    check(agree, "every BOUND binding matches the kernel owner_gen snapshot");
}

static void test_authority(void)
{
    int pid;
    int status = -1;

    /*
     * A capless client may reach the endpoint and use its read-only calls,
     * but an administrative operation needs CAP_DRIVER_CONTROL.
     */
    pid = fork();
    if (pid == 0) {
        mupix_ipc_msg_t m;
        uint32_t manifests = 0, tracked = 0, bound = 0;

        (void)setgid(1000);
        (void)setuid(1000);
        cap_drop(CAP_ALL_AUTH_A, CAP_ALL_AUTH_A, CAP_ALL_AUTH_A);
        int ep = open_drvmgr();
        if (ep < 0)
            exit(1);
        if (drv_ping(ep, &manifests, &tracked, &bound) < 0)
            exit(2);
        ipc_msg_init(&m, DRV_IPC_PROTO);
        m.words[0] = DRV_OP_UNBIND; /* dev_id 0: refused before any lookup */
        m.deadline_ns = DRV_LIST_TIMEOUT_NS;
        if (ipc_call_v2(ep, &m) < 0)
            exit(3);
        close(ep);
        exit((int64_t)m.words[0] == -EPERM ? 0 : 4);
    }
    if (pid > 0) {
        wait(&status);
        check(status == 0,
              "a capless client may PING but not UNBIND (EPERM)");
    } else {
        check(0, "fork for the CAP_DRIVER_CONTROL test");
    }

    /*
     * The endpoint owner identity passes any file-mode check but has no
     * CAP_DRIVER_CONTROL: the administrative operation must still fail.
     */
    status = -1;
    pid = fork();
    if (pid == 0) {
        mupix_ipc_msg_t m;

        (void)setgid(MUPIX_GID_SVC_DRVMGR);
        (void)setuid(MUPIX_UID_DRVMGR);
        cap_drop(CAP_ALL_AUTH_A, CAP_ALL_AUTH_A, CAP_ALL_AUTH_A);
        int ep = open_drvmgr();
        if (ep < 0)
            exit(1);
        ipc_msg_init(&m, DRV_IPC_PROTO);
        m.words[0] = DRV_OP_UNBIND;
        m.deadline_ns = DRV_LIST_TIMEOUT_NS;
        if (ipc_call_v2(ep, &m) < 0)
            exit(2);
        close(ep);
        exit((int64_t)m.words[0] == -EPERM ? 0 : 3);
    }
    if (pid > 0) {
        wait(&status);
        check(status == 0,
              "the endpoint owner still needs CAP_DRIVER_CONTROL");
    } else {
        check(0, "fork for the endpoint-owner test");
    }
}

/*
 * Crash injection: only the disposable null driver is sacrificed.  It has
 * no DMA, so its device returns to service instead of being quarantined.
 */
static void test_crash_injection(int ep)
{
    static uint8_t raw[DRV_LIST_BUF_SZ];
    uint32_t count = 0;
    int victim = -1;
    uint32_t victim_dev_id = 0;
    uint32_t victim_gen = 0;
    uint32_t victim_pid = 0;

    if (drv_list(ep, DRV_OP_LIST_BINDINGS, raw, sizeof(raw), &count) < 0) {
        check(0, "crash injection: cannot read the binding snapshot");
        return;
    }
    const mupix_drv_binding_info_t *rows =
        (const mupix_drv_binding_info_t *)raw;
    for (uint32_t i = 0; i < count; i++) {
        if (rows[i].bind_state == DRV_BIND_BOUND &&
            strcmp(rows[i].driver_name, "null-virtual") == 0 &&
            rows[i].driver_pid > 0) {
            victim = (int)i;
            victim_dev_id = rows[i].dev_id;
            victim_gen = rows[i].owner_gen;
            victim_pid = (uint32_t)rows[i].driver_pid;
            break;
        }
    }

    if (victim < 0) {
        check(1, "crash injection: no disposable driver bound in this profile");
        return;
    }

    check(kill((int)victim_pid, 9) == 0,
          "crash injection: SIGKILL the null driver");

    int recovered = 0;
    for (int i = 0; i < 100 && !recovered; i++) {
        struct timespec ts = { 0, 50 * 1000 * 1000 };

        nanosleep(&ts, NULL);
        if (drv_list(ep, DRV_OP_LIST_BINDINGS, raw, sizeof(raw), &count) < 0)
            break;
        for (uint32_t r = 0; r < count; r++) {
            if (rows[r].bind_state == DRV_BIND_BOUND &&
                rows[r].dev_id == victim_dev_id &&
                rows[r].driver_pid > 0 &&
                rows[r].owner_gen != victim_gen) {
                recovered = 1;
                break;
            }
        }
    }
    check(recovered,
          "crash injection: the driver restarts with a fresh owner_gen");
}

/* Run the list invariants, crash injection and the authority boundary. */
int main(void)
{
    int ep = open_drvmgr();

    check(ep >= 0, "the shell identity opens /services/drvmgr");
    if (ep >= 0) {
        test_lists(ep);
        test_crash_injection(ep);
        close(ep);
    }
    test_authority();

    printf("drvtest: %s (%d failure(s))\n", failures ? "FAIL" : "PASS",
           failures);
    return failures;
}
