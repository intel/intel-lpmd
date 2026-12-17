# SPDX-License-Identifier: GPL-2.0-or-later
"""SET-FOCUS promotes the focused process and its children to
user_interactive's CPUs and gives them back their class's CPUs when focus
moves or is cleared."""

import os
import sys
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "lib"))
from platforms import placement  # noqa: E402

PLATFORM = placement(process_cpuset_user=[
    {"Name": "lpmdfocus", "Classification": "background"},
    {"Name": "lpmdother", "Classification": "utility"},
])


def children(pid):
    try:
        return [int(c) for c in open(f"/proc/{pid}/task/{pid}/children").read().split()]
    except OSError:
        return []


def run(g):
    a = g.spawn("lpmdfocus", args=["fork", "2"])
    b = g.spawn("lpmdother")
    g.wait_until(lambda: len(children(a)) == 2, 5, "children started")
    kids = children(a)
    g.control("PROCESS-PRECONFIG")
    g.check_affinity(a, "ActiveLcores", "focus candidate placed as background")
    for k in kids:
        g.check_affinity(k, "ActiveLcores", f"child {k} placed as background")

    g.control("SET-FOCUS", a)
    g.check_affinity(a, "ActivePcores", "focused: promoted to user_interactive")
    for k in kids:
        g.check_affinity(k, "ActivePcores", f"focused: child {k} promoted too")
    out = g.describe(a)
    g.check("focus: focused window, promoted" in out, f"GET-PID-CLASSIFICATION shows focus:\n{out}")

    g.control("SET-FOCUS", b)
    g.check_affinity(a, "ActiveLcores", "focus moved: demoted to background")
    for k in kids:
        g.check_affinity(k, "ActiveLcores", f"focus moved: child {k} demoted")
    g.check_affinity(b, "ActivePcores", "new focus promoted")

    g.control("SET-FOCUS", 0)
    g.check_affinity(b, "ActiveEcores, ActiveLcores", "focus cleared: back to utility")
