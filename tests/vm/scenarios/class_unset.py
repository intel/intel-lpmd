# SPDX-License-Identifier: GPL-2.0-or-later
"""A class <ClassDefaults> does not set has no CPUs: its processes are
left exactly as they are, the other classes are placed as usual."""

import os
import sys
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "lib"))
from platforms import placement  # noqa: E402

PLATFORM = placement(
    class_defaults={"Background": None},
    process_cpuset_user=[
        {"Name": "lpmdbg", "Classification": "background"},
        {"Name": "lpmdutil", "Classification": "utility"},
    ])


def run(g):
    bg = g.spawn("lpmdbg")
    util = g.spawn("lpmdutil")
    g.control("PROCESS-PRECONFIG")
    g.check_affinity(util, "ActiveEcores, ActiveLcores", "utility placed")
    g.check_affinity(bg, g.all_cpus, "background (unset) left alone")
    out = g.describe(bg)
    g.expect("bound: no" in out, f"report says not bound:\n{out}")
