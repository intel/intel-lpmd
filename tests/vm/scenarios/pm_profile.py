# SPDX-License-Identifier: GPL-2.0-or-later
"""The ACPI PM profile check on a hybrid CPU with no config file of its
own: lpmd starts on the generic config for a desktop (1), mobile (2) or
tablet (8) platform, and refuses (exit 2) any other profile, such as
unspecified (0), workstation (3) or enterprise server (4). Both a model
from the supported list (Raptor Lake S) and one outside it (Arrow Lake S)
are tried. A platform with a config file of its own skips the check.

/sys/firmware/acpi/pm_profile comes from the VM's ACPI tables, so a tmpfs
over /sys/firmware/acpi supplies each value. lpmd reads nothing else
there."""

import os
import re
import subprocess

PLATFORM = {"autostart": False, "timeout": 300}

ACPI = "/sys/firmware/acpi"
STARTS = (1, 2, 8)
REFUSES = (0, 3, 4)
MODELS = (("Raptor Lake S", 191), ("Arrow Lake S", 198))


def set_pm_profile(value):
    with open(os.path.join(ACPI, "pm_profile"), "w") as f:
        f.write(f"{value}\n")


def try_start(g, topo):
    g.set_topology(topo)
    g.start_lpmd(["--no-daemon", "--loglevel=debug", "--dbus-enable"],
                 wait=False)
    g.wait_until(lambda: g.lpmd.poll() is not None or
                 g.control("STATUS", check=False)[0] == 0, 20,
                 "lpmd up or gone")
    if g.lpmd.poll() is not None:
        return g.lpmd.returncode, g.log_since_start()
    log = g.log_since_start()
    return None, log


def run(g):
    subprocess.run(["mount", "-t", "tmpfs", "lpmd-test-acpi", ACPI], check=True)
    try:
        for name, model in MODELS:
            topo = f"model={model} P=0-1 E=2-5 L=6-7"
            for value in STARTS:
                set_pm_profile(value)
                rc, log = try_start(g, topo)
                g.expect(rc is None, f"{name}, pm_profile {value}: lpmd runs"
                         + ("" if rc is None else f" (exited {rc})"))
                g.expect(re.search(r"Reading configuration file \S*/intel_lpmd_config\.xml", log),
                         f"{name}, pm_profile {value}: uses the generic config")
                if rc is None:
                    rc = g.stop_lpmd()
                    g.expect(rc == 0, f"{name}, pm_profile {value}: exits 0 (got {rc})")
            for value in REFUSES:
                set_pm_profile(value)
                rc, log = try_start(g, topo)
                if rc is None:
                    g.stop_lpmd()
                g.expect(rc == 2, f"{name}, pm_profile {value}: refused with "
                         f"exit 2 (got {'running' if rc is None else rc})")
                g.expect("PM profile detected" in log,
                         f"{name}, pm_profile {value}: says why")

        # A model with a config file of its own runs whatever the profile.
        set_pm_profile(4)
        rc, log = try_start(g, "model=189 P=0-1 E=2-5 L=6-7")
        g.expect(rc is None and "skipping platform check" in log,
                 "Lunar Lake, pm_profile 4: own config, check skipped")
        if rc is None:
            g.stop_lpmd()
    finally:
        subprocess.run(["umount", ACPI])
