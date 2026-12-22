// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/*
 * Host test for the init policy parser (Auth-A A10,
 * user/init/policy.c).  Pure parsing: the same source is linked into init
 * and into this test.
 */
#include <stdio.h>
#include <string.h>

#include <mupix_ids.h>

#include "policy.h"

static int passed, failed;

#define CHECK(cond, msg)                                                      \
    do                                                                        \
    {                                                                         \
        if (cond)                                                             \
        {                                                                     \
            printf("  PASS: %s\n", msg);                                       \
            passed++;                                                         \
        }                                                                     \
        else                                                                  \
        {                                                                     \
            printf("  FAIL: %s\n", msg);                                       \
            failed++;                                                         \
        }                                                                     \
    } while (0)

static void test_services(void)
{
    policy_table_t t;
    static const char text[] =
        "# comment\n"
        "\n"
        "service=fs path=/fssrv uid=0 gid=0 groups=20,10,10 "
        "caps=none inherit=none endpoint_mode=0600\n"
        "service=shell path=/shell uid=1 gid=2 groups=7 "
        "caps=SETUID,KILL inherit=SETUID endpoint_mode=0660\n";

    memset(&t, 0, sizeof(t));
    CHECK(policy_parse_services(&t, text, sizeof(text) - 1) == 0,
          "a valid service policy parses");
    CHECK(t.service_count == 2, "both services are registered");

    const service_policy_t *fs = policy_find_service(&t, "fs");
    CHECK(fs != NULL && strcmp(fs->path, "/fssrv") == 0,
          "path is stored");
    CHECK(fs != NULL && fs->caps == 0 && fs->inherit == 0,
          "none is the empty capability set");
    CHECK(fs != NULL && fs->endpoint_mode == 0600,
          "octal endpoint mode");
    CHECK(fs != NULL && fs->ngroups == 2 && fs->groups[0] == 10 &&
              fs->groups[1] == 20,
          "groups are sorted and deduplicated");

    const service_policy_t *sh = policy_find_service(&t, "shell");
    CHECK(sh != NULL && sh->uid == 1 && sh->gid == 2, "ids are stored");
    CHECK(sh != NULL && sh->caps == (CAP_SETUID | CAP_KILL),
          "capability names map to bits");
    CHECK(sh != NULL && sh->inherit == CAP_SETUID,
          "inherit is independent of caps");
    CHECK(sh != NULL && sh->endpoint_mode == 0660, "07777 mode is kept");

    CHECK(policy_find_service(&t, "nope") == NULL, "unknown service is NULL");
}

static void test_defaults_and_errors(void)
{
    policy_table_t t;
    static const char defaults[] =
        "service=a path=/a caps=SETUID\n";
    static const char unknown_cap[] =
        "service=a path=/a caps=NO_SUCH_CAP\n";
    static const char wide_inherit[] =
        "service=a path=/a caps=SETUID inherit=KILL\n";
    static const char no_path[] = "service=a caps=none\n";
    static const char dup[] =
        "service=a path=/a caps=none\nservice=a path=/b caps=none\n";
    static const char bad_key[] = "service=a path=/a mystery=1\n";
    static const char bad_mode[] =
        "service=a path=/a endpoint_mode=0999\n";

    memset(&t, 0, sizeof(t));
    CHECK(policy_parse_services(&t, defaults, sizeof(defaults) - 1) == 0 &&
              t.services[0].inherit == CAP_SETUID,
          "inherit defaults to caps");

    CHECK(policy_parse_services(&t, unknown_cap, sizeof(unknown_cap) - 1) < 0,
          "an unknown capability name is rejected");
    CHECK(policy_parse_services(&t, wide_inherit, sizeof(wide_inherit) - 1) <
              0,
          "inherit must be within caps");
    CHECK(policy_parse_services(&t, no_path, sizeof(no_path) - 1) < 0,
          "path is required");
    CHECK(policy_parse_services(&t, dup, sizeof(dup) - 1) < 0,
          "a duplicate service is rejected");
    CHECK(policy_parse_services(&t, bad_key, sizeof(bad_key) - 1) < 0,
          "an unknown key is rejected");
    CHECK(policy_parse_services(&t, bad_mode, sizeof(bad_mode) - 1) < 0,
          "a non-octal mode is rejected");
}

static void test_devices(void)
{
    policy_table_t t;
    static const char text[] =
        "# devices\n"
        "match=* owner=0 group=0 mode=0600\n"
        "match=block owner=1 group=2 mode=0660\n"
        "match=net owner=0 group=net mode=0660\n";

    memset(&t, 0, sizeof(t));
    CHECK(policy_parse_devices(&t, text, sizeof(text) - 1) == 0,
          "a valid device policy parses");
    CHECK(t.device_count == 3, "every rule is registered");
    CHECK(strcmp(t.devices[0].match, "*") == 0 && t.devices[0].mode == 0600,
          "wildcard rule");
    CHECK(strcmp(t.devices[1].match, "block") == 0 &&
              t.devices[1].uid == 1 && t.devices[1].gid == 2 &&
              t.devices[1].mode == 0660,
          "class rule keeps owner/group/mode");
    CHECK(strcmp(t.devices[2].match, "net") == 0 &&
              t.devices[2].gid == MUPIX_GID_NET,
          "a symbolic class group resolves through the identity table");

    static const char missing_mode[] = "match=block owner=0\n";
    CHECK(policy_parse_devices(&t, missing_mode, sizeof(missing_mode) - 1) < 0,
          "mode is required");

    static const char unknown_group[] = "match=block group=nope mode=0660\n";
    CHECK(policy_parse_devices(&t, unknown_group, sizeof(unknown_group) - 1) <
              0,
          "an unknown group name is rejected");
}

static void test_identity_table(void)
{
    policy_table_t t;
    static const char text[] =
        "service=net path=/netsrv uid=105 gid=205 groups=net,tty "
        "caps=none inherit=none\n";

    memset(&t, 0, sizeof(t));
    CHECK(policy_parse_services(&t, text, sizeof(text) - 1) == 0,
          "symbolic groups parse in a service policy");
    CHECK(t.service_count == 1 && t.services[0].ngroups == 2 &&
              t.services[0].groups[0] == MUPIX_GID_NET &&
              t.services[0].groups[1] == MUPIX_GID_TTY,
          "class names map to sorted gids");

    CHECK(mupix_uid_from_name("logd") == MUPIX_UID_LOGD,
          "the uid table names logd");
    CHECK(mupix_gid_from_name("disk") == MUPIX_GID_DISK,
          "the gid table names disk");
    CHECK(mupix_uid_from_name("no-such-service") == MUPIX_ID_NONE,
          "an unknown uid name is MUPIX_ID_NONE");
    CHECK(mupix_gid_from_name("no-such-class") == MUPIX_ID_NONE,
          "an unknown gid name is MUPIX_ID_NONE");

    CHECK(policy_meta_trusted((uid_t)MUPIX_UID_BOOT, 0444),
          "a root-owned 0444 policy file is trusted");
    CHECK(policy_meta_trusted((uid_t)MUPIX_UID_BOOT, 0555),
          "a root-owned file without a write bit is trusted");
    CHECK(!policy_meta_trusted((uid_t)MUPIX_UID_BOOT, 0755),
          "an owner write bit is refused too");
    CHECK(!policy_meta_trusted((uid_t)MUPIX_UID_BOOT, 0644),
          "any write bit is refused");
    CHECK(!policy_meta_trusted((uid_t)MUPIX_UID_LOGD, 0444),
          "a non-root owner is refused");
}

static long read_policy_text(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "rb");
    size_t n;
    int extra;

    if (!f)
        return -1;
    /* Mirror init's read_file_all: at most cap-1 bytes, then one extra
     * byte decides whether the file overflowed the boot buffer. */
    n = fread(buf, 1, cap - 1, f);
    extra = fgetc(f);
    fclose(f);
    if (extra != EOF)
        return -2; /* larger than the boot buffer */
    buf[n] = '\0';
    return (long)n;
}

/* The real files that init loads must stay within POLICY_TEXT_MAX. */
static void test_shipped_policies(void)
{
    static char text[POLICY_TEXT_MAX + 1];
    policy_table_t t;
    long n;

    n = read_policy_text("profiles/services.policy", text, POLICY_TEXT_MAX);
    CHECK(n > 0, "the shipped services policy fits the boot buffer");
    memset(&t, 0, sizeof(t));
    if (n > 0)
        CHECK(policy_parse_services(&t, text, (size_t)n) == 0,
              "the shipped services policy parses");
    else
        CHECK(0, "the shipped services policy parses");

    const service_policy_t *shell = policy_find_service(&t, "shell");
    const service_policy_t *logd = policy_find_service(&t, "logd");
    const service_policy_t *net = policy_find_service(&t, "net");
    const service_policy_t *drvmgr = policy_find_service(&t, "drvmgr");
    CHECK(shell != NULL && shell->uid == MUPIX_UID_SHELL,
          "shell has its own uid");
    CHECK(logd != NULL && logd->uid == MUPIX_UID_LOGD,
          "logd has its own uid");
    CHECK(net != NULL && net->uid == MUPIX_UID_NET &&
              net->ngroups == 1 && net->groups[0] == MUPIX_GID_NET,
          "net runs with the net class group only");
    CHECK(drvmgr != NULL && drvmgr->uid == MUPIX_UID_DRVMGR,
          "drvmgr has its own uid");

    n = read_policy_text("profiles/devices.policy", text, POLICY_TEXT_MAX);
    CHECK(n > 0, "the shipped devices policy fits the boot buffer");
    memset(&t, 0, sizeof(t));
    if (n > 0)
        CHECK(policy_parse_devices(&t, text, (size_t)n) == 0,
              "the shipped devices policy parses");
    else
        CHECK(0, "the shipped devices policy parses");

    gid_t block = MUPIX_ID_NONE, netdev = MUPIX_ID_NONE, input = MUPIX_ID_NONE;
    for (uint32_t i = 0; i < t.device_count; i++)
    {
        if (strcmp(t.devices[i].match, "block") == 0)
            block = t.devices[i].gid;
        if (strcmp(t.devices[i].match, "net") == 0)
            netdev = t.devices[i].gid;
        if (strcmp(t.devices[i].match, "input") == 0)
            input = t.devices[i].gid;
    }
    CHECK(block == MUPIX_GID_DISK, "block nodes belong to disk");
    CHECK(netdev == MUPIX_GID_NET, "net nodes belong to net");
    CHECK(input == MUPIX_GID_INPUT, "input nodes belong to input");
}

int main(void)
{
    printf("init policy parser (Auth-A A10)\n");
    printf("===============================\n");
    test_services();
    test_defaults_and_errors();
    test_devices();
    test_identity_table();
    test_shipped_policies();
    printf("%d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
