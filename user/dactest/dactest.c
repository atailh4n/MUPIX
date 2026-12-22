// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <cred.h>
#include <device.h>
#include <errno.h>
#include <fcntl.h>
#include <mupix_ids.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/*
 * user/dactest/dactest.c - real-credential DAC boundary (Auth-A A11).
 *
 * Runs from the administrator shell and mints two ONE_SHOT tokens with the
 * same identity the real services get (services.policy): a net-server
 * credential (uid net, gid svc-net, supplementary group net) and a
 * block-server credential (uid block, gid svc-block, group disk).  Each
 * child applies its token and then has no capabilities at all, so every
 * result below is plain DAC, never a uid-0 or capability shortcut.
 *
 *   net credential:
 *     - a block device node is EACCES
 *     - the net device node opens (its own class)
 *     - writing services.policy / devices.policy is EACCES
 *     - reading a policy file still works
 *   disk credential:
 *     - the block device node opens
 *     - the net device node is EACCES
 *
 * Device-class checks are skipped when the machine has no device of that
 * class; the policy-file checks always run.  The boot test looks for
 * "dactest: PASS".
 */

static char g_block_name[DEVICE_NAME_MAX];
static char g_net_name[DEVICE_NAME_MAX];

static int failures;

#define CHECK(cond, msg)                                                      \
    do                                                                        \
    {                                                                         \
        if (cond)                                                             \
            printf("dactest: PASS: %s\n", msg);                                \
        else                                                                  \
        {                                                                     \
            printf("dactest: FAIL: %s\n", msg);                                \
            failures++;                                                       \
        }                                                                     \
    } while (0)

typedef struct test_identity
{
    const char *label;
    uid_t uid;
    gid_t gid;
    gid_t group;
} test_identity_t;

static const test_identity_t net_identity = {
    "net", MUPIX_UID_NET, MUPIX_GID_SVC_NET, MUPIX_GID_NET,
};
static const test_identity_t disk_identity = {
    "disk", MUPIX_UID_BLOCK, MUPIX_GID_SVC_BLOCK, MUPIX_GID_DISK,
};

/* Open a device node with read+write access; returns the fd or -1. */
static int open_device(const char *name)
{
    if (!name[0])
        return -1;
    return device_open(name, DEVICE_ACCESS_READ | DEVICE_ACCESS_WRITE);
}

static int open_policy(const char *name, int flags)
{
    static const char prefix[] = "/etc/mupix/";
    char path[64];
    size_t n = 0;

    while (prefix[n] && n + 1 < sizeof(path)) {
        path[n] = prefix[n];
        n++;
    }
    for (size_t i = 0; name[i] && n + 1 < sizeof(path); i++)
        path[n++] = name[i];
    path[n] = '\0';
    return open(path, flags);
}

static int check_identity(const test_identity_t *id)
{
    cred_info_t info;

    if (getcred(&info) < 0)
        return 0;
    if (info.uid != id->uid || info.euid != id->uid ||
        info.gid != id->gid || info.egid != id->gid)
        return 0;
    if (info.cap_effective != 0 || info.cap_permitted != 0)
        return 0;
    return info.ngroups == 1 && info.groups[0] == id->group;
}

static int net_child(void)
{
    int fd;

    CHECK(check_identity(&net_identity),
          "net credential is uid/gid/groups with no capabilities");

    if (g_block_name[0]) {
        errno = 0;
        fd = open_device(g_block_name);
        CHECK(fd < 0 && errno == EACCES,
              "net credential cannot open a block device node");
        if (fd >= 0)
            close(fd);
    } else {
        printf("dactest: SKIP: no block device on this machine\n");
    }

    if (g_net_name[0]) {
        fd = open_device(g_net_name);
        CHECK(fd >= 0, "net credential opens its own net device node");
        if (fd >= 0)
            close(fd);
    } else {
        printf("dactest: SKIP: no net device on this machine\n");
    }

    errno = 0;
    fd = open_policy("services.policy", O_WRONLY);
    CHECK(fd < 0 && errno == EACCES,
          "net credential cannot write services.policy");
    if (fd >= 0)
        close(fd);

    errno = 0;
    fd = open_policy("devices.policy", O_WRONLY);
    CHECK(fd < 0 && errno == EACCES,
          "net credential cannot write devices.policy");
    if (fd >= 0)
        close(fd);

    fd = open_policy("devices.policy", O_RDONLY);
    CHECK(fd >= 0, "net credential can read the policy metadata");
    if (fd >= 0)
        close(fd);

    return failures ? 1 : 0;
}

static int disk_child(void)
{
    int fd;

    CHECK(check_identity(&disk_identity),
          "disk credential is uid/gid/groups with no capabilities");

    if (g_block_name[0]) {
        fd = open_device(g_block_name);
        CHECK(fd >= 0, "disk credential opens the block device node");
        if (fd >= 0)
            close(fd);
    } else {
        printf("dactest: SKIP: no block device on this machine\n");
    }

    if (g_net_name[0]) {
        errno = 0;
        fd = open_device(g_net_name);
        CHECK(fd < 0 && errno == EACCES,
              "disk credential cannot open the net device node");
        if (fd >= 0)
            close(fd);
    } else {
        printf("dactest: SKIP: no net device on this machine\n");
    }

    return failures ? 1 : 0;
}

/* Mint @id as a capless ONE_SHOT token and run @fn under it. */
static int run_as(const test_identity_t *id, int (*fn)(void))
{
    cred_spec_t spec;
    int fd;
    int pid;
    int status = 0;

    memset(&spec, 0, sizeof(spec));
    spec.uid = spec.euid = spec.suid = id->uid;
    spec.gid = spec.egid = spec.sgid = id->gid;
    spec.ngroups = 1;
    spec.groups[0] = id->group;

    fd = token_create(&spec, TOKEN_ONE_SHOT, 0);
    if (fd < 0) {
        printf("dactest: token_create(%s) failed errno=%d\n", id->label,
               errno);
        return -1;
    }

    pid = fork();
    if (pid == 0) {
        if (token_apply(fd) < 0)
            exit(126);
        close(fd);
        exit(fn());
    }
    close(fd);
    if (pid < 0)
        return -1;
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        printf("dactest: %s credential case failed\n", id->label);
        return -1;
    }
    return 0;
}

static void find_devices(void)
{
    static mupix_device_info_t devices[DEVICE_MAX];
    const int n = device_list(devices, DEVICE_MAX, NULL);
    g_block_name[0] = '\0';
    g_net_name[0] = '\0';
    for (int i = 0; i < n; i++) {
        const mupix_device_info_t *d = &devices[i];

        if (d->kind == DEVICE_KIND_BLOCK && !g_block_name[0])
            strcpy(g_block_name, d->name);
        if (d->kind == DEVICE_KIND_NET && !g_net_name[0])
            strcpy(g_net_name, d->name);
    }
}

int main(void)
{
    find_devices();

    printf("dactest: identities net=%u/%u+%u disk=%u/%u+%u block=%s net=%s\n",
           (unsigned)net_identity.uid, (unsigned)net_identity.gid,
           (unsigned)net_identity.group, (unsigned)disk_identity.uid,
           (unsigned)disk_identity.gid, (unsigned)disk_identity.group,
           g_block_name[0] ? g_block_name : "-",
           g_net_name[0] ? g_net_name : "-");

    if (run_as(&net_identity, net_child) < 0)
        failures++;
    if (run_as(&disk_identity, disk_child) < 0)
        failures++;
    printf("dactest: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
