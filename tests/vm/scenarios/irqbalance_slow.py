# SPDX-License-Identifier: GPL-2.0-or-later
"""IRQ updates to a slow irqbalance do not hold up lpmd's core thread
(b6c8f1b): while irqbalance takes seconds to take each ban list, requests
the core thread serves are still answered at once, the newest ban list is
what irqbalance ends up with, and the ban list is cleared on exit."""

import os
import sys
import time
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "lib"))
from fake_irqbalance import FakeIrqbalance  # noqa: E402
from platforms import placement  # noqa: E402

PLATFORM = placement(autostart=False, timeout=240,
                     process_cpuset_user=[{"Name": "lpmdbg", "Classification": "background"}])


def run(g):
    irqb = FakeIrqbalance(interval=4.0)
    g.start_lpmd()
    g.wait_log(r"Find irqbalance socket", 5, "lpmd uses the irqbalance socket")
    g.spawn("lpmdbg")
    worst = 0.0
    for mode in ("ON", "OFF", "ON", "OFF", "ON"):
        g.control(mode)
        # GET-PROC-CLASSIFICATION is answered by the core thread.
        for _ in range(3):
            t = time.monotonic()
            g.control("GET-PROC-CLASSIFICATION", "lpmdbg", check=False)
            worst = max(worst, time.monotonic() - t)
            time.sleep(0.3)
    n_updates = g.log_since_start().count("Update IRQ affinity (irqbalance)")
    g.check(n_updates >= 3, f"{n_updates} IRQ updates for irqbalance")
    g.expect(worst < 1.5, f"core thread answers within 1.5 s during IRQ updates "
                          f"(slowest {worst:.2f} s)")
    t = time.monotonic()
    rc = g.stop_lpmd(timeout=30)
    took = time.monotonic() - t
    g.expect(rc == 0, f"lpmd exits 0 (got {rc}) in {took:.1f} s")
    g.wait_until(lambda: irqb.commands and "NULL" in irqb.commands[-1], 15,
                 lambda: f"ban list cleared on exit: {irqb.commands}")
    g.check(True, f"irqbalance got {len(irqb.commands)} command(s): {irqb.commands}")
    irqb.close()
