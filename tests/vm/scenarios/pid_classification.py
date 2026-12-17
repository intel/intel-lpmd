# SPDX-License-Identifier: GPL-2.0-or-later
"""GET-PID-CLASSIFICATION describes a running process: what lpmd bound it
as and why, focus, what the config says now, an ancestor's binding for a
child lpmd did not bind, and the threads' affinity (54ad7f4)."""

import os
import sys
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "lib"))
from platforms import placement  # noqa: E402

PLATFORM = placement(process_cpuset_user=[
    {"Name": "lpmdbg", "Classification": "background"},
    {"Name": "lpmdsess", "Classification": "background"},
])


def run(g):
    off = g.describe(g.spawn("lpmdbg"))
    g.expect("lpmd is OFF" in off, f"OFF is reported:\n{off}")
    g.control("PROCESS-PRECONFIG")
    bg = [p for p in (int(x) for x in os.listdir("/proc") if x.isdigit())
          if g.comm(p) == "lpmdbg"][0]
    g.check_affinity(bg, "ActiveLcores", "background process placed")

    out = g.describe(bg)
    for want in (f"pid:{bg}", "comm:lpmdbg", "app-lpmdbg.scope",
                 "bound: yes, class background, cpus 6-7, by class",
                 "config:", "affinity:"):
        g.expect(want in out, f"bound process report has {want!r}:\n{out}")

    g.control("SET-FOCUS", bg)
    g.check_affinity(bg, "ActivePcores", "focused")
    out = g.describe(bg)
    g.expect("bound: yes, class background" in out,
             f"focused: bound line keeps the pre-focus class:\n{out}")
    g.expect("focus: focused window, promoted to user_interactive, cpus 0-1" in out,
             f"focused: focus line:\n{out}")
    g.control("SET-FOCUS", 0)

    sess = g.spawn("lpmdsess", "session")
    out = g.describe(sess)
    g.expect("bound: no" in out and "AllowSession" in out,
             f"login-session process: not bound, and why:\n{out}")

    rc, out = g.control("GET-PID-CLASSIFICATION", 4000000, check=False)
    g.expect(rc != 0 and "no such process" in out, f"missing PID: exit {rc}: {out}")
    rc, out = g.control("GET-PID-CLASSIFICATION", "abc", check=False)
    g.expect(rc != 0 and "is not a PID" in out, f"not a PID: exit {rc}: {out}")
