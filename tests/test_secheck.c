// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
/**
 * Host test for the Auth-A access check (libc/src/security.c).
 *
 * Every vector in tests/vectors/secheck.json is replayed through the real
 * security_check(), security_check_access(), security_check_chown() and
 * security_check_setuid_family().  The vectors come from an independent
 * Python reference model (tests/gen_secheck_vectors.py), so the C and the
 * model must agree on the whole truth table: identity classes, ACL masks,
 * named entries, the no-OTHER-fallback/no-OR rules, capabilities, mount
 * flags and directory-search distinctions.
 *
 * The JSON reader below is a deliberately small parser for the fixed,
 * generated schema; it is not a general JSON implementation.
 */

#include <security.h>

#include <mount.h>
#include <errno-num.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Vector model                                                       */
/* ------------------------------------------------------------------ */

#define VEC_NAME_MAX 128
#define VEC_CHECK_MAX 16
#define VEC_ACL_MAX ACL_MAX_ENTRIES
#define VEC_GROUPS_MAX NGROUPS_MAX

typedef struct vector {
    char name[VEC_NAME_MAX];
    char check[VEC_CHECK_MAX];

    uint32_t uid, euid, suid;
    uint32_t gid, egid, sgid;
    uint32_t groups[VEC_GROUPS_MAX];
    int ngroups;
    uint64_t caps;

    uint32_t owner_uid, owner_gid;
    uint32_t mode;
    int has_acl;
    uint32_t acl_tag[VEC_ACL_MAX];
    uint32_t acl_perm[VEC_ACL_MAX];
    uint32_t acl_qual[VEC_ACL_MAX];
    int nacl;

    uint32_t want;
    uint32_t mnt_flags;
    uint32_t is_dir;

    uint32_t new_uid, new_gid;
    uint32_t which;
    uint32_t value;

    int expect;
    uint32_t expect_ids[6];
    int nexpect_ids;
} vector_t;

static void vector_defaults(vector_t *v)
{
    memset(v, 0, sizeof(*v));
    strcpy(v->check, "security");
    v->mode = 0640;
}

/* ------------------------------------------------------------------ */
/* Minimal JSON reader                                                */
/* ------------------------------------------------------------------ */

typedef struct json {
    const char *p;
} json_t;

static void j_ws(json_t *j)
{
    while (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')
        j->p++;
}

static int j_expect(json_t *j, char c)
{
    j_ws(j);
    if (*j->p != c)
        return -1;
    j->p++;
    return 0;
}

static int j_peek(json_t *j)
{
    j_ws(j);
    return (unsigned char)*j->p;
}

static int j_string(json_t *j, char *out, size_t cap)
{
    size_t n = 0;

    j_ws(j);
    if (*j->p != '"')
        return -1;
    j->p++;
    while (*j->p && *j->p != '"')
    {
        char c = *j->p++;

        /* The generated data has no escapes; accept \\" and \\\\ anyway. */
        if (c == '\\' && *j->p)
            c = *j->p++;
        if (out && n + 1 < cap)
            out[n] = c;
        n++;
    }
    if (*j->p != '"')
        return -1;
    j->p++;
    if (out && cap)
        out[n < cap ? n : cap - 1] = '\0';
    return 0;
}

static int j_int(json_t *j, long long *out)
{
    char *end;
    long long v;

    j_ws(j);
    v = strtoll(j->p, &end, 10);
    if (end == j->p)
        return -1;
    j->p = end;
    *out = v;
    return 0;
}

static int j_uint(json_t *j, uint32_t *out)
{
    long long v;

    if (j_int(j, &v) < 0 || v < 0)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

static int j_uint64(json_t *j, uint64_t *out)
{
    char *end;
    unsigned long long v;

    j_ws(j);
    v = strtoull(j->p, &end, 10);
    if (end == j->p)
        return -1;
    j->p = end;
    *out = (uint64_t)v;
    return 0;
}

static int j_is_null(json_t *j)
{
    j_ws(j);
    if (strncmp(j->p, "null", 4) == 0)
    {
        j->p += 4;
        return 1;
    }
    return 0;
}

static int j_uint_array(json_t *j, uint32_t *out, int max, int *count)
{
    int n = 0;

    if (j_expect(j, '[') < 0)
        return -1;
    if (j_peek(j) == ']')
    {
        j->p++;
        *count = 0;
        return 0;
    }
    for (;;)
    {
        if (n >= max || j_uint(j, &out[n]) < 0)
            return -1;
        n++;
        if (j_peek(j) == ',')
        {
            j->p++;
            continue;
        }
        if (j_expect(j, ']') < 0)
            return -1;
        break;
    }
    *count = n;
    return 0;
}

static int j_acl(json_t *j, vector_t *v)
{
    if (j_is_null(j))
    {
        v->has_acl = 0;
        v->nacl = 0;
        return 0;
    }
    if (j_expect(j, '[') < 0)
        return -1;
    if (j_peek(j) == ']')
    {
        j->p++;
        v->has_acl = 1;
        v->nacl = 0;
        return 0;
    }
    for (;;)
    {
        uint32_t triple[3];
        int n = 0;

        if (v->nacl >= VEC_ACL_MAX ||
            j_uint_array(j, triple, 3, &n) < 0 || n != 3)
            return -1;
        v->acl_tag[v->nacl] = triple[0];
        v->acl_perm[v->nacl] = triple[1];
        v->acl_qual[v->nacl] = triple[2];
        v->nacl++;
        if (j_peek(j) == ',')
        {
            j->p++;
            continue;
        }
        if (j_expect(j, ']') < 0)
            return -1;
        break;
    }
    v->has_acl = 1;
    return 0;
}

static int parse_vector(json_t *j, vector_t *v)
{
    char key[64];

    vector_defaults(v);
    if (j_expect(j, '{') < 0)
        return -1;

    for (;;)
    {
        if (j_string(j, key, sizeof(key)) < 0 || j_expect(j, ':') < 0)
            return -1;

        if (strcmp(key, "name") == 0) {
            if (j_string(j, v->name, sizeof(v->name)) < 0) return -1;
        } else if (strcmp(key, "check") == 0) {
            if (j_string(j, v->check, sizeof(v->check)) < 0) return -1;
        } else if (strcmp(key, "uid") == 0) {
            if (j_uint(j, &v->uid) < 0) return -1;
        } else if (strcmp(key, "euid") == 0) {
            if (j_uint(j, &v->euid) < 0) return -1;
        } else if (strcmp(key, "suid") == 0) {
            if (j_uint(j, &v->suid) < 0) return -1;
        } else if (strcmp(key, "gid") == 0) {
            if (j_uint(j, &v->gid) < 0) return -1;
        } else if (strcmp(key, "egid") == 0) {
            if (j_uint(j, &v->egid) < 0) return -1;
        } else if (strcmp(key, "sgid") == 0) {
            if (j_uint(j, &v->sgid) < 0) return -1;
        } else if (strcmp(key, "groups") == 0) {
            if (j_uint_array(j, v->groups, VEC_GROUPS_MAX, &v->ngroups) < 0)
                return -1;
        } else if (strcmp(key, "caps") == 0) {
            if (j_uint64(j, &v->caps) < 0) return -1;
        } else if (strcmp(key, "owner_uid") == 0) {
            if (j_uint(j, &v->owner_uid) < 0) return -1;
        } else if (strcmp(key, "owner_gid") == 0) {
            if (j_uint(j, &v->owner_gid) < 0) return -1;
        } else if (strcmp(key, "mode") == 0) {
            if (j_uint(j, &v->mode) < 0) return -1;
        } else if (strcmp(key, "acl") == 0) {
            if (j_acl(j, v) < 0) return -1;
        } else if (strcmp(key, "want") == 0) {
            if (j_uint(j, &v->want) < 0) return -1;
        } else if (strcmp(key, "mnt_flags") == 0) {
            if (j_uint(j, &v->mnt_flags) < 0) return -1;
        } else if (strcmp(key, "is_dir") == 0) {
            if (j_uint(j, &v->is_dir) < 0) return -1;
        } else if (strcmp(key, "new_uid") == 0) {
            if (j_uint(j, &v->new_uid) < 0) return -1;
        } else if (strcmp(key, "new_gid") == 0) {
            if (j_uint(j, &v->new_gid) < 0) return -1;
        } else if (strcmp(key, "which") == 0) {
            if (j_uint(j, &v->which) < 0) return -1;
        } else if (strcmp(key, "value") == 0) {
            if (j_uint(j, &v->value) < 0) return -1;
        } else if (strcmp(key, "expect") == 0) {
            long long e;
            if (j_int(j, &e) < 0) return -1;
            v->expect = (int)e;
        } else if (strcmp(key, "expect_ids") == 0) {
            if (j_uint_array(j, v->expect_ids, 6, &v->nexpect_ids) < 0)
                return -1;
        } else {
            return -1; /* unknown key: the schema and the test disagree */
        }

        if (j_peek(j) == ',')
        {
            j->p++;
            continue;
        }
        return j_expect(j, '}');
    }
}

static int parse_vectors(const char *text, vector_t **out, size_t *count)
{
    json_t j = { text };
    vector_t *vectors = NULL;
    size_t n = 0;
    size_t cap = 0;
    char key[64];

    if (j_expect(&j, '{') < 0)
        return -1;

    for (;;)
    {
        if (j_string(&j, key, sizeof(key)) < 0 || j_expect(&j, ':') < 0)
            goto fail;

        if (strcmp(key, "generator") == 0)
        {
            char ignored[128];
            if (j_string(&j, ignored, sizeof(ignored)) < 0)
                goto fail;
        }
        else if (strcmp(key, "vectors") == 0)
        {
            if (j_expect(&j, '[') < 0)
                goto fail;
            if (j_peek(&j) == ']')
            {
                j.p++;
            }
            else
            {
                for (;;)
                {
                    if (n == cap)
                    {
                        size_t next_cap = cap ? cap * 2 : 256;
                        vector_t *grown = realloc(vectors,
                                                  next_cap * sizeof(*grown));
                        if (!grown)
                            goto fail;
                        vectors = grown;
                        cap = next_cap;
                    }
                    if (parse_vector(&j, &vectors[n]) < 0)
                        goto fail;
                    n++;
                    if (j_peek(&j) == ',')
                    {
                        j.p++;
                        continue;
                    }
                    if (j_expect(&j, ']') < 0)
                        goto fail;
                    break;
                }
            }
        }
        else
        {
            goto fail;
        }

        if (j_peek(&j) == ',')
        {
            j.p++;
            continue;
        }
        if (j_expect(&j, '}') < 0)
            goto fail;
        break;
    }

    *out = vectors;
    *count = n;
    return 0;

fail:
    free(vectors);
    return -1;
}

/* ------------------------------------------------------------------ */
/* Running one vector                                                 */
/* ------------------------------------------------------------------ */

static void cred_from_vector(cred_t *c, const vector_t *v)
{
    memset(c, 0, sizeof(*c));
    c->refcnt = 1;
    c->uid = v->uid;
    c->euid = v->euid;
    c->suid = v->suid;
    c->gid = v->gid;
    c->egid = v->egid;
    c->sgid = v->sgid;
    c->ngroups = (uint8_t)v->ngroups;
    /* The generator emits sorted, unique groups. */
    for (int i = 0; i < v->ngroups; i++)
        c->groups[i] = v->groups[i];
    c->cap_permitted = v->caps;
    c->cap_effective = v->caps;
    c->cap_inheritable = 0;
}

static void object_from_vector(object_security_t *o, const vector_t *v)
{
    object_security_init(o, v->owner_uid, v->owner_gid, (uint16_t)v->mode);
    if (v->has_acl)
    {
        acl_t *acl = acl_alloc();

        if (!acl)
            return;
        for (int i = 0; i < v->nacl; i++)
            acl_set_entry(acl, (uint8_t)v->acl_tag[i], v->acl_qual[i],
                          (uint8_t)v->acl_perm[i]);
        object_security_set_acl(o, acl);
        acl_put(acl);
    }
}

static int ids_match(const cred_t *c, const vector_t *v)
{
    const uint32_t got[6] = { c->uid, c->euid, c->suid,
                              c->gid, c->egid, c->sgid };

    for (int i = 0; i < 6; i++)
        if (got[i] != v->expect_ids[i])
            return 0;
    return 1;
}

static int run_vector(const vector_t *v)
{
    cred_t c;
    object_security_t o;
    int got;

    cred_from_vector(&c, v);
    object_from_vector(&o, v);

    if (strcmp(v->check, "security") == 0)
    {
        got = security_check(&c, &o, v->want, v->mnt_flags, (int)v->is_dir);
    }
    else if (strcmp(v->check, "access") == 0)
    {
        got = security_check_access(&c, &o, v->want, v->mnt_flags,
                                    (int)v->is_dir);
    }
    else if (strcmp(v->check, "chown") == 0)
    {
        got = security_check_chown(&c, &o, v->new_uid, v->new_gid,
                                   v->mnt_flags);
    }
    else if (strcmp(v->check, "setuid") == 0)
    {
        cred_t out = c;

        got = security_check_setuid_family(&c, (int)v->which, v->value, &out);
        if (got == 0 && v->nexpect_ids == 6 && !ids_match(&out, v))
            got = -999; /* identity mismatch, distinct from every errno */
    }
    else
    {
        got = -998;
    }

    object_security_release(&o);
    return got == v->expect;
}

/* ------------------------------------------------------------------ */
/* Main                                                               */
/* ------------------------------------------------------------------ */

static char *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    long len;

    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) < 0 ||
        fseek(f, 0, SEEK_SET) != 0)
    {
        fclose(f);
        return NULL;
    }
    buf = malloc((size_t)len + 1);
    if (!buf)
    {
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1, (size_t)len, f) != (size_t)len)
    {
        free(buf);
        fclose(f);
        return NULL;
    }
    buf[len] = '\0';
    *size = (size_t)len;
    fclose(f);
    return buf;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "tests/vectors/secheck.json";
    size_t size = 0;
    char *text = read_file(path, &size);
    vector_t *vectors = NULL;
    size_t count = 0;
    size_t passed = 0;
    int failures = 0;

    printf("security_check reference vectors\n");
    printf("================================\n");

    if (!text)
    {
        printf("  FAIL: cannot read %s\n", path);
        return 1;
    }
    if (parse_vectors(text, &vectors, &count) < 0)
    {
        printf("  FAIL: cannot parse %s\n", path);
        free(text);
        return 1;
    }
    free(text);

    if (count == 0)
    {
        printf("  FAIL: the vector file is empty\n");
        free(vectors);
        return 1;
    }

    for (size_t i = 0; i < count; i++)
    {
        if (run_vector(&vectors[i]))
        {
            passed++;
            continue;
        }
        if (failures < 20)
            printf("  FAIL: %s (check %s)\n", vectors[i].name,
                   vectors[i].check);
        failures++;
    }

    free(vectors);

    printf("\n%zu vectors: %zu passed, %d failed\n", count, passed, failures);
    return failures == 0 ? 0 : 1;
}
