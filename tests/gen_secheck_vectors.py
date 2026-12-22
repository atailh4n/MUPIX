#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
"""
Independent reference model for the Auth-A access check.

This is deliberately a second implementation: it is written from the
design (docs/roadmap/0.10-foundation/01-auth-a.md §3.4-3.6), not from the
C source.  It emits tests/vectors/secheck.json; tests/test_secheck.c feeds
every vector through the real libc/src/security.c and compares the result.

Usage: python3 tests/gen_secheck_vectors.py [output.json]
"""

import json
import os
import sys

# Requested rights.
R_READ, R_WRITE, R_EXEC, R_SETATTR = 1, 2, 4, 8

# Mount flags (libc/include/mount.h).
MS_RDONLY, MS_NOSUID, MS_NODEV, MS_NOEXEC = 1, 2, 4, 8

# ACL tags and permissions (libc/include/security.h).
ACL_USER_OBJ, ACL_USER, ACL_GROUP_OBJ, ACL_GROUP, ACL_MASK, ACL_OTHER = (
    1, 2, 4, 8, 16, 32)
ACL_READ, ACL_WRITE, ACL_EXEC = 4, 2, 1

# Capabilities (libc/include/cred.h).
CAP_DAC_OVERRIDE = 1 << 0
CAP_DAC_READ_SEARCH = 1 << 1
CAP_FOWNER = 1 << 2
CAP_CHOWN = 1 << 3
CAP_SETUID = 1 << 4
CAP_SETGID = 1 << 5
CAP_ALL = (1 << 15) - 1 - (1 << 9)

# Errno values.
EPERM, EACCES, EINVAL, EROFS = -1, -13, -22, -30

SEC_SETUID, SEC_SETEUID, SEC_SETGID, SEC_SETEGID = 0, 1, 2, 3


def acl_entry(acl, tag, qual=0):
    for entry in acl:
        if entry[0] == tag and entry[2] == qual:
            return entry
    return None


def masked(acl, entry):
    """Entry permissions with MASK applied (named user/group, group obj)."""
    perm = entry[1]
    mask = acl_entry(acl, ACL_MASK)
    if mask is not None:
        perm &= mask[1]
    return perm


def need_bits(want):
    need = 0
    if want & R_READ:
        need |= ACL_READ
    if want & R_WRITE:
        need |= ACL_WRITE
    if want & R_EXEC:
        need |= ACL_EXEC
    return need


def dac(uid, gid, groups, acl, owner_uid, owner_gid, mode, want):
    need = need_bits(want)
    if need == 0:
        return True

    if acl is None:
        if uid == owner_uid:
            bits = (mode >> 6) & 7
        elif gid == owner_gid or owner_gid in groups:
            bits = (mode >> 3) & 7
        else:
            bits = mode & 7
        return (bits & need) == need

    # Owner: USER_OBJ only.
    if uid == owner_uid:
        entry = acl_entry(acl, ACL_USER_OBJ)
        return entry is not None and (entry[1] & need) == need

    # Named user for this uid: that entry only, masked.
    entry = acl_entry(acl, ACL_USER, uid)
    if entry is not None:
        return (masked(acl, entry) & need) == need

    # Group class: GROUP_OBJ plus every matching named GROUP entry.  Each
    # entry must carry all requested bits by itself.
    matched = False
    if gid == owner_gid or owner_gid in groups:
        matched = True
        entry = acl_entry(acl, ACL_GROUP_OBJ)
        if entry is not None and (masked(acl, entry) & need) == need:
            return True
    for entry in acl:
        if entry[0] != ACL_GROUP:
            continue
        if entry[2] != gid and entry[2] not in groups:
            continue
        matched = True
        if (masked(acl, entry) & need) == need:
            return True
    if matched:
        return False  # no fallback to OTHER, no OR across entries

    entry = acl_entry(acl, ACL_OTHER)
    return entry is not None and (entry[1] & need) == need


def check_security(v, real=False):
    want = v["want"]
    flags = v["mnt_flags"]
    is_dir = bool(v["is_dir"])
    caps = v["caps"]

    if want & (R_WRITE | R_SETATTR) and flags & MS_RDONLY:
        return EROFS
    if want & R_EXEC and not is_dir and flags & MS_NOEXEC:
        return EACCES
    if (want & R_SETATTR and v["euid"] != v["owner_uid"]
            and not caps & CAP_FOWNER):
        return EPERM

    dac_want = want & (R_READ | R_WRITE | R_EXEC)
    if dac_want == 0:
        return 0

    uid = v["uid"] if real else v["euid"]
    gid = v["gid"] if real else v["egid"]
    if dac(uid, gid, v["groups"], v["acl"], v["owner_uid"], v["owner_gid"],
           v["mode"], dac_want):
        return 0

    remaining = dac_want
    if caps & CAP_DAC_OVERRIDE:
        remaining &= ~(R_READ | R_WRITE)
        if remaining & R_EXEC and (is_dir or v["mode"] & 0o111):
            remaining &= ~R_EXEC
    if remaining and caps & CAP_DAC_READ_SEARCH:
        remaining &= ~R_READ
        if remaining & R_EXEC and is_dir:
            remaining &= ~R_EXEC
    return 0 if remaining == 0 else EACCES


def check_chown(v):
    if v["mnt_flags"] & MS_RDONLY:
        return EROFS
    caps = v["caps"]
    if v["new_uid"] != v["owner_uid"] and not caps & CAP_CHOWN:
        return EPERM
    if v["new_gid"] != v["owner_gid"]:
        owner = v["euid"] == v["owner_uid"]
        allowed = owner and (v["new_gid"] == v["egid"] or
                             v["new_gid"] in v["groups"])
        if not allowed and not caps & CAP_CHOWN:
            return EPERM
    return 0


def check_setuid(v):
    caps = v["caps"]
    which = v["which"]
    value = v["value"]
    ids = [v["uid"], v["euid"], v["suid"], v["gid"], v["egid"], v["sgid"]]

    if which == SEC_SETUID:
        if caps & CAP_SETUID:
            ids[0] = ids[1] = ids[2] = value
        elif value == v["uid"] or value == v["suid"]:
            ids[1] = value
        else:
            return EPERM, None
    elif which == SEC_SETEUID:
        if (caps & CAP_SETUID or value == v["uid"] or value == v["suid"]
                or value == v["euid"]):
            ids[1] = value
        else:
            return EPERM, None
    elif which == SEC_SETGID:
        if caps & CAP_SETGID:
            ids[3] = ids[4] = ids[5] = value
        elif value == v["gid"] or value == v["sgid"]:
            ids[4] = value
        else:
            return EPERM, None
    elif which == SEC_SETEGID:
        if (caps & CAP_SETGID or value == v["gid"] or value == v["sgid"]
                or value == v["egid"]):
            ids[4] = value
        else:
            return EPERM, None
    else:
        return EINVAL, None
    return 0, ids


def base(name, check):
    return {
        "name": name, "check": check,
        "uid": 1000, "euid": 1000, "suid": 1000,
        "gid": 1000, "egid": 1000, "sgid": 1000,
        "groups": [], "caps": 0,
        "owner_uid": 1000, "owner_gid": 1000, "mode": 0o640,
        "acl": None, "want": R_READ, "mnt_flags": 0, "is_dir": 0,
        "new_uid": 1000, "new_gid": 1000, "which": 0, "value": 0,
        "expect": 0, "expect_ids": [],
    }


def acl_mode(owner, group, other):
    return [(ACL_USER_OBJ, owner, 0), (ACL_GROUP_OBJ, group, 0),
            (ACL_OTHER, other, 0)]


def acl_full(owner, user, group_obj, group, mask, other, uid=1000, gid=2000):
    return [(ACL_USER_OBJ, owner, 0), (ACL_USER, user, uid),
            (ACL_GROUP_OBJ, group_obj, 0), (ACL_GROUP, group, gid),
            (ACL_MASK, mask, 0), (ACL_OTHER, other, 0)]


def gen_security():
    out = []
    wants = [R_READ, R_WRITE, R_EXEC, R_READ | R_WRITE, R_READ | R_EXEC,
             R_WRITE | R_EXEC, R_READ | R_WRITE | R_EXEC]
    modes = [0o000, 0o400, 0o640, 0o644, 0o755, 0o100]
    flags = [0, MS_RDONLY, MS_NOEXEC]
    acls = {
        "none": None,
        "plain": acl_mode(6, 4, 4),
        "mask": acl_full(6, 4, 4, 4, 4, 4),
        "mask-deny": acl_full(6, 6, 6, 6, 2, 6),
        "union-only": acl_full(0, 2, 2, 2, 7, 0),
        "other": acl_full(0, 0, 0, 0, 0, 6),
    }
    scenarios = [
        ("owner", dict(uid=1000, euid=1000, gid=1000, egid=1000, groups=[])),
        ("group", dict(uid=2000, euid=2000, gid=1000, egid=1000, groups=[])),
        ("named-group", dict(uid=3000, euid=3000, gid=3000, egid=3000,
                             groups=[2000])),
        ("other", dict(uid=3000, euid=3000, gid=3000, egid=3000, groups=[])),
    ]
    capsets = [0, CAP_DAC_OVERRIDE, CAP_DAC_READ_SEARCH,
               CAP_DAC_OVERRIDE | CAP_DAC_READ_SEARCH]
    n = 0
    for acl_name, acl in acls.items():
        for scen_name, ids in scenarios:
            for mode in (modes if acl is None else [0o640]):
                for want in wants:
                    for mnt in (flags if acl is None else [0]):
                        for is_dir in (0, 1):
                            acl_caps = [0, CAP_DAC_OVERRIDE]
                            for caps in (capsets if acl is None
                                         else acl_caps):
                                v = base(
                                    f"sec-{n}-{acl_name}-{scen_name}",
                                    "security")
                                v.update(ids)
                                v.update(owner_uid=1000, owner_gid=1000,
                                         mode=mode, acl=acl, want=want,
                                         mnt_flags=mnt, is_dir=is_dir,
                                         caps=caps)
                                v["expect"] = check_security(v)
                                out.append(v)
                                n += 1

    # Setattr ownership/CAP_FOWNER and read-only precedence.
    for who in ("owner", "other"):
        for caps in (0, CAP_FOWNER):
            for mnt in (0, MS_RDONLY):
                for want in (R_SETATTR, R_SETATTR | R_WRITE):
                    v = base(f"sec-setattr-{len(out)}", "security")
                    v["owner_uid"] = 1000
                    v["euid"] = 1000 if who == "owner" else 2000
                    v["caps"] = caps
                    v["mnt_flags"] = mnt
                    v["want"] = want
                    v["expect"] = check_security(v)
                    out.append(v)
    return out


def gen_access():
    out = []
    wants = [R_READ, R_WRITE, R_EXEC, R_READ | R_WRITE, R_READ | R_EXEC]
    acls = {
        "none": None,
        "plain": acl_mode(6, 4, 0),
        "mask": acl_full(6, 2, 4, 4, 4, 0),
    }
    scenarios = [
        # real uid/gid decide the class, effective ids do not
        ("real-owner-eff-other", dict(uid=1000, gid=1000, euid=3000, egid=3000,
                                      groups=[])),
        ("real-group-eff-other", dict(uid=3000, gid=2000, euid=3000, egid=3000,
                                      groups=[2000])),
        ("real-other-eff-owner", dict(uid=3000, gid=3000, euid=1000, egid=1000,
                                      groups=[])),
    ]
    for acl_name, acl in acls.items():
        for scen_name, ids in scenarios:
            for want in wants:
                for is_dir in (0, 1):
                    for caps in (0, CAP_DAC_OVERRIDE):
                        v = base(f"acc-{len(out)}-{acl_name}-{scen_name}",
                                 "access")
                        v.update(ids)
                        v.update(mode=0o640, acl=acl, want=want,
                                 is_dir=is_dir, caps=caps)
                        v["expect"] = check_security(v, real=True)
                        out.append(v)
    return out


def gen_chown():
    out = []
    for owner in (True, False):
        for caps in (0, CAP_CHOWN):
            for new_uid in (1000, 2000):
                for new_gid in (1000, 1500, 2000):
                    for groups in ([], [1500]):
                        for mnt in (0, MS_RDONLY):
                            v = base(f"chown-{len(out)}", "chown")
                            if not owner:
                                v["euid"] = 2000
                            v["caps"] = caps
                            v["groups"] = groups
                            v["new_uid"] = new_uid
                            v["new_gid"] = new_gid
                            v["mnt_flags"] = mnt
                            v["expect"] = check_chown(v)
                            out.append(v)
    return out


def gen_setuid():
    out = []
    for which in (SEC_SETUID, SEC_SETEUID, SEC_SETGID, SEC_SETEGID):
        for caps in (0, CAP_SETUID, CAP_SETGID, CAP_ALL):
            for value in (1000, 2000, 3000):
                v = base(f"setid-{len(out)}", "setuid")
                v["which"] = which
                v["caps"] = caps
                v["value"] = value
                v["uid"], v["euid"], v["suid"] = 1000, 2000, 1000
                v["gid"], v["egid"], v["sgid"] = 1000, 2000, 1000
                v["expect"], ids = check_setuid(v)
                v["expect_ids"] = ids or []
                out.append(v)
    # Unknown selector.
    v = base("setid-invalid", "setuid")
    v["which"] = 99
    v["expect"] = EINVAL
    out.append(v)
    return out


def all_vectors():
    return gen_security() + gen_access() + gen_chown() + gen_setuid()


def main():
    out_path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(__file__), "vectors", "secheck.json")
    vectors = all_vectors()
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump({"generator": "tests/gen_secheck_vectors.py",
                   "vectors": vectors}, f, indent=0)
        f.write("\n")
    print(f"wrote {len(vectors)} vectors to {out_path}")


if __name__ == "__main__":
    main()
