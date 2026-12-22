#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
"""
Fail when tests/vectors/secheck.json is stale.

The vector file is the checked-in output of the independent reference
model (tests/gen_secheck_vectors.py); test_secheck replays it through the
C implementation.  If someone edits the model without regenerating the
file (or edits the file by hand), the C test would validate an outdated
truth table, so the suite checks the two agree.
"""

import importlib.util
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
VECTORS = os.path.join(HERE, "vectors", "secheck.json")


def load_generator():
    path = os.path.join(HERE, "gen_secheck_vectors.py")
    spec = importlib.util.spec_from_file_location("gen_secheck_vectors", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    with open(VECTORS, encoding="utf-8") as f:
        stored = json.load(f)

    expected = load_generator().all_vectors()
    # Compare through JSON: the model uses tuples, the file has lists.
    if json.dumps(stored.get("vectors"), sort_keys=True) != json.dumps(
            expected, sort_keys=True):
        print(f"FAIL: {VECTORS} is stale; regenerate it with "
              f"python3 tests/gen_secheck_vectors.py")
        return 1

    print(f"PASS: {len(expected)} vectors match the reference model")
    return 0


if __name__ == "__main__":
    sys.exit(main())
