# SPDX-License-Identifier: GPL-2.0-or-later
"""Per-process placement binds each class to its CPUs, leaves what it must
not touch alone, and gives every process back its own mask on OFF and when
lpmd exits."""

import sys
import os
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "lib"))
from platforms import placement  # noqa: E402

PLATFORM = placement(process_cpuset_user=[
    {"Name": "lpmdbg", "Classification": "background"},
    {"Name": "lpmdutil", "Classification": "utility"},
    {"Name": "lpmdinit", "Classification": "user_initiated"},
    {"Name": "lpmdui", "Classification": "user_interactive"},
    {"Name": "lpmdsysbg", "Classification": "background"},
    {"Name": "lpmdsessbg", "Classification": "background"},
])


def run(g):
    all_cpus = g.all_cpus
    want = {
        g.spawn("lpmdbg"): "ActiveLcores",
        g.spawn("lpmdutil"): "ActiveEcores, ActiveLcores",
        # No focus helper: user_initiated uses user_interactive's CPUs.
        g.spawn("lpmdinit"): "ActivePcores",
        g.spawn("lpmdui"): "ActivePcores",
        g.spawn("lpmdsysbg", "system"): "ActiveLcores",
    }
    # A login-session PID without <AllowSession> is never placed.
    sess = g.spawn("lpmdsessbg", "session")
    names = {pid: g.comm(pid) for pid in want}

    g.control("PROCESS-PRECONFIG")
    for pid, spec in want.items():
        g.check_affinity(pid, spec, f"{names[pid]} placed")
    g.check_affinity(sess, all_cpus, "login-session process left alone")

    g.control("OFF")
    for pid in want:
        g.check_affinity(pid, all_cpus, f"OFF: {names[pid]} back to its own mask")

    g.control("PROCESS-PRECONFIG")
    for pid, spec in want.items():
        g.check_affinity(pid, spec, f"placed again: {names[pid]}")

    rc = g.stop_lpmd()
    g.check(rc == 0, f"lpmd exits with 0 (got {rc})")
    for pid in want:
        g.check_affinity(pid, all_cpus, f"lpmd exit: {names[pid]} back to its own mask")
