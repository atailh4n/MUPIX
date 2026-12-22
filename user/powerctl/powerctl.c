// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * user/powerctl/powerctl.c - thin power request client (plan 0.10-03 B6d).
 *
 * The shutdown coordinator is PID 1 (init, §3.8): it freezes service
 * management, brings sessions down, detaches log storage, syncs and
 * unmounts every filesystem, stops fs and block, unbinds drivers, verifies
 * DMA quiescence and only then powers off or resets.  This tool only sends
 * SVC_OP_POWER to /services/svc and reports the coordinator's answer; it
 * never calls shutdown()/reboot() and never stops or unbinds anything.
 *
 * Usage:
 *   powerctl poweroff [--force]   Request ACPI S5 / SBI shutdown
 *   powerctl reboot [--force]     Request a reset
 *   powerctl quiesce [--dry-run]  Run the chain without powering off;
 *                                 --dry-run only lists the bindings
 */
#include <drv_ipc.h>
#include <errno.h>
#include <ipc.h>
#include <stdio.h>
#include <string.h>
#include <svc_ipc.h>
#include <sys/mman.h>
#include <unistd.h>

static void usage(void)
{
    printf("usage: powerctl <poweroff|reboot|quiesce> [--force|--dry-run]\n");
}

/*
 * Read-only inspection of the driver bindings.  With @verbose the rows are
 * printed; the return value is the number of BOUND/BINDING drivers, or -1.
 */
static int inspect_bindings(int verbose)
{
    int drv_ep = service_open(DRV_SERVICE_NAME, ACCESS_IPC_CALL);
    if (drv_ep < 0)
    {
        printf("powerctl: cannot open /services/%s (errno %d)\n",
               DRV_SERVICE_NAME, errno);
        return -1;
    }

    int shm = shm_create(DRV_LIST_BUF_SZ);
    void *va = MAP_FAILED;
    if (shm < 0)
    {
        close(drv_ep);
        return -1;
    }
    va = mmap(0, DRV_LIST_BUF_SZ, PROT_READ | PROT_WRITE,
              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (va == MAP_FAILED || munmap(va, DRV_LIST_BUF_SZ) < 0 ||
        shm_map(shm, va, SHM_WRITABLE) < 0)
    {
        if (va != MAP_FAILED)
            (void)munmap(va, DRV_LIST_BUF_SZ);
        close(shm);
        close(drv_ep);
        return -1;
    }

    mupix_ipc_msg_t msg;
    ipc_msg_init(&msg, DRV_IPC_PROTO);
    msg.words[0] = (uint64_t)DRV_OP_LIST_BINDINGS |
                   ((uint64_t)DRV_MAX_BINDINGS << 32);
    msg.cap_fd = shm;
    msg.cap_rights = ACCESS_READ | ACCESS_WRITE;
    msg.deadline_ns = 3000ULL * 1000000ULL;

    int rc = -1;
    if (ipc_call_v2(drv_ep, &msg) == 0 && (int64_t)msg.words[0] == 0)
    {
        const uint32_t count = (uint32_t)msg.words[1];
        const mupix_drv_binding_info_t *rows =
            (const mupix_drv_binding_info_t *)va;
        int bound = 0;

        if (verbose)
        {
            printf("powerctl: quiesce dry-run (read-only)\n");
            printf("ID  GEN  STATE  DEVICE  DRIVER  PID\n");
        }
        for (uint32_t i = 0; i < count && i < DRV_MAX_BINDINGS; i++)
        {
            if (rows[i].bind_state == DRV_BIND_BOUND ||
                rows[i].bind_state == DRV_BIND_BINDING)
                bound++;
            if (verbose)
                printf("%u  %u  %s  %s  %s  %d\n", (unsigned)rows[i].dev_id,
                       (unsigned)rows[i].dev_gen,
                       drv_bind_state_str(rows[i].bind_state),
                       rows[i].dev_name, rows[i].driver_name,
                       (int)rows[i].driver_pid);
        }
        if (verbose)
            printf("powerctl: %u binding(s), no state changed\n",
                   (unsigned)count);
        rc = bound;
    }
    else
    {
        printf("powerctl: binding list failed (status %d)\n",
               (int)(int64_t)msg.words[0]);
    }

    (void)shm_unmap(va);
    close(shm);
    close(drv_ep);
    return rc;
}

static int request_power(uint32_t mode, uint32_t flags)
{
    int ep = service_open(SVC_SERVICE_NAME, ACCESS_IPC_CALL);
    if (ep < 0)
    {
        printf("powerctl: cannot open /services/%s (errno %d)\n",
               SVC_SERVICE_NAME, errno);
        return 1;
    }

    mupix_ipc_msg_t msg;
    ipc_msg_init(&msg, SVC_IPC_PROTO);
    msg.words[0] = svc_power_word0(mode);
    msg.words[1] = (uint64_t)flags;
    /* The coordinator's whole budget is 60 s; leave room for its report. */
    msg.deadline_ns = 90ULL * 1000000ULL * 1000ULL;

    const int rc = ipc_call_v2(ep, &msg);
    const int call_errno = errno;
    close(ep);
    if (rc < 0)
    {
        printf("powerctl: %s request failed (errno %d)\n",
               svc_power_mode_str(mode), call_errno);
        return 1;
    }

    const int32_t status = (int32_t)(int64_t)msg.words[0];
    const uint32_t phase = (uint32_t)msg.words[1];
    if (status < 0)
    {
        printf("powerctl: %s aborted at %s (status %d)\n",
               svc_power_mode_str(mode), svc_power_phase_str(phase),
               (int)status);
        return 1;
    }

    printf("powerctl: %s complete at %s: stopped=%u unbound=%u synced=%u "
           "quarantine=%u\n",
           svc_power_mode_str(mode), svc_power_phase_str(phase),
           (unsigned)svc_power_unpack_count_lo(msg.words[2]),
           (unsigned)svc_power_unpack_count_hi(msg.words[2]),
           (unsigned)svc_power_unpack_count_lo(msg.words[3]),
           (unsigned)svc_power_unpack_count_hi(msg.words[3]));

    if (mode == SVC_POWER_QUIESCE)
    {
        /* Read-only confirmation: a quiesced system has no bound driver. */
        const int bound = inspect_bindings(0);
        printf("powerctl: quiesce verify bound=%d\n", bound);
        return bound == 0 ? 0 : 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    uint32_t mode;
    uint32_t flags = 0;
    int dry_run = 0;

    if (argc < 2)
    {
        usage();
        return 1;
    }
    if (strcmp(argv[1], "poweroff") == 0 || strcmp(argv[1], "shutdown") == 0)
        mode = SVC_POWER_OFF;
    else if (strcmp(argv[1], "reboot") == 0)
        mode = SVC_POWER_REBOOT;
    else if (strcmp(argv[1], "quiesce") == 0)
        mode = SVC_POWER_QUIESCE;
    else
    {
        usage();
        return 1;
    }

    for (int i = 2; i < argc; i++)
    {
        if (strcmp(argv[i], "--force") == 0)
            flags |= SVC_POWER_F_FORCE;
        else if (strcmp(argv[i], "--dry-run") == 0 && mode == SVC_POWER_QUIESCE)
            dry_run = 1;
        else
        {
            usage();
            return 1;
        }
    }

    if (dry_run)
        return inspect_bindings(1) < 0 ? 1 : 0;
    return request_power(mode, flags);
}
