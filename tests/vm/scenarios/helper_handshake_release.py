# SPDX-License-Identifier: GPL-2.0-or-later
"""A focus helper registering or withdrawing moves user_initiated processes
between user_interactive's CPUs and their own; OFF still gives them back
their own mask afterwards (0a01ddc)."""

import os
import sys
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "lib"))
from platforms import placement  # noqa: E402

PLATFORM = placement(process_cpuset_user=[
    {"Name": "lpmdinit", "Classification": "user_initiated"},
])


def run(g):
    a = g.spawn("lpmdinit")
    g.control("PROCESS-PRECONFIG")
    g.check_affinity(a, "ActivePcores", "no helper: user_initiated on user_interactive's CPUs")

    g.check(g.dbus("LPM_FOCUS_HELPER_READY", "i", 1) == (0,), "helper registers")
    g.check_affinity(a, "ActiveEcores", "helper registered: user_initiated on its own CPUs")
    g.control("OFF")
    g.check_affinity(a, g.all_cpus, "OFF after the helper registered: own mask")

    g.control("PROCESS-PRECONFIG")
    g.check_affinity(a, "ActiveEcores", "placed again")
    g.check(g.dbus("LPM_FOCUS_HELPER_READY", "i", 0) == (0,), "helper withdraws")
    g.check_affinity(a, "ActivePcores", "helper withdrew: back on user_interactive's CPUs")
    g.control("OFF")
    g.check_affinity(a, g.all_cpus, "OFF after the helper withdrew: own mask")

    # A helper that exits without withdrawing is withdrawn by lpmd.
    g.control("PROCESS-PRECONFIG")
    g.check(g.dbus("LPM_FOCUS_HELPER_READY", "i", 1) == (0,), "helper registers again")
    g.check_affinity(a, "ActiveEcores", "user_initiated on its own CPUs")
    g.helper_disconnect()
    g.check_affinity(a, "ActivePcores", "helper exits: back on user_interactive's CPUs")
