# SPDX-License-Identifier: GPL-2.0-or-later
"""A focus report for a PID lpmd has not bound yet is kept and applied when
the PID gets bound, as after lpmd restarts under a running focus helper;
OFF and lpmd's exit give the focused process back its own mask, and focus
is applied again when placement resumes (4992103)."""

import os
import sys
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "lib"))
from platforms import placement  # noqa: E402

PLATFORM = placement(process_cpuset_user=[
    {"Name": "lpmdfocus", "Classification": "background"},
])


def run(g):
    a = g.spawn("lpmdfocus")
    # The helper registers and reports before placement has started.
    g.check(g.dbus("LPM_FOCUS_HELPER_READY", "i", 1) == (0,), "helper registers")
    g.check(g.dbus("LPM_SET_FOCUS_PID", "i", a) == (0,), "focus reported")
    g.check_affinity(a, g.all_cpus, "not bound yet: untouched")
    out = g.describe(a)
    g.expect("not promoted until lpmd binds it" in out,
            f"GET-PID-CLASSIFICATION shows the pending report:\n{out}")

    g.control("PROCESS-PRECONFIG")
    g.check_affinity(a, "ActivePcores", "promoted once bound, with no new report")

    g.control("OFF")
    g.check_affinity(a, g.all_cpus, "OFF while focused: back to its own mask")
    g.control("PROCESS-PRECONFIG")
    g.check_affinity(a, "ActivePcores", "placement resumes: promoted again")

    g.dbus("LPM_SET_FOCUS_PID", "i", 0)
    g.check_affinity(a, "ActiveLcores", "focus cleared: background")
    g.control("OFF")
    g.control("PROCESS-PRECONFIG")
    g.check_affinity(a, "ActiveLcores", "a cleared report is not replayed")

    g.dbus("LPM_SET_FOCUS_PID", "i", a)
    g.check_affinity(a, "ActivePcores", "focused again")
    rc = g.stop_lpmd()
    g.check(rc == 0, f"lpmd exits with 0 (got {rc})")
    g.check_affinity(a, g.all_cpus, "lpmd exit while focused: back to its own mask")
