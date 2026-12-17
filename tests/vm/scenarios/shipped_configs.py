# SPDX-License-Identifier: GPL-2.0-or-later
"""Every shipped platform config: lpmd, on a faked CPU of that family and
model, picks that file, reads it, finds the core groups, answers on D-Bus,
switches modes and exits 0. A CPU with no file of its own gets the generic
intel_lpmd_config.xml. Catches a config edit that lpmd cannot load."""

import glob
import os
import re

PLATFORM = {"autostart": False, "timeout": 400}

# Messages from hardware the VM does not have; anything else at [ERR] or
# [CRIT] fails the scenario.
EXPECTED_ERRORS = re.compile(
    r"intel_pstate|WLT|gfx|hfi|HFI|irqbalance|MSR|msr|powercap|rapl|RAPL|"
    r"energy_perf|epp|EPP|epb|EPB|thermal|upower|UPower|itmt|ITMT|"
    r"cpufreq|uevent|netlink|ignore_adaptive|aperf_mperf")


def run(g):
    files = sorted(glob.glob(os.path.join(os.environ["LPMD_REPO"],
                                          "data/intel_lpmd_config_F*_M*.xml")))
    g.check(len(files) >= 5, f"{len(files)} shipped platform configs")
    cases = []
    for f in files:
        fam, model = map(int, re.search(r"_F(\d+)_M(\d+)\.xml$", f).groups())
        cases.append((f"family={fam} model={model} P=0-1 E=2-5 L=6-7",
                      os.path.basename(f), []))
    # No file of its own: the generic config, past the platform check.
    cases.append(("model=153 P=0-1 E=2-5 L=6-7", "intel_lpmd_config.xml",
                  ["--ignore-platform-check"]))

    for topo, want_file, extra in cases:
        g.set_topology(topo)
        g.start_lpmd(["--no-daemon", "--loglevel=debug", "--dbus-enable", *extra],
                     wait=False)
        g.wait_until(lambda: g.lpmd.poll() is not None or
                     g.control("STATUS", check=False)[0] == 0, 20, "lpmd up or gone")
        log = g.log_since_start()
        g.expect(re.search(rf"(config file|configuration file) \S*{re.escape(want_file)}", log),
                 f"{topo}: uses {want_file}")
        g.expect("Detected 2 Pcores, 4 Ecores, 2 Lcores" in log,
                 f"{topo}: core groups detected")
        if g.lpmd.poll() is not None and "cgroup mode unusable" in log:
            # <Mode> 1 (systemd slices) with no systemd in the VM: lpmd
            # must say so and stop, which it does.
            g.expect(g.lpmd.returncode == 1,
                     f"{topo}: slice mode without systemd: exits 1 "
                     f"(got {g.lpmd.returncode})")
            continue
        for mode in ("ON", "AUTO", "OFF"):
            rc, out = g.control(mode, check=False)
            g.expect(rc == 0, f"{topo}: {mode}: exit {rc} {out}")
        rc = g.stop_lpmd()
        g.expect(rc == 0, f"{topo}: exits 0 (got {rc})")
        bad = [line for line in g.log_since_start().splitlines()
               if re.search(r"\[(ERR|CRIT)\]|CRITICAL", line)
               and not EXPECTED_ERRORS.search(line)]
        g.expect(not bad, f"{topo}: no unexpected errors" +
                 ("" if not bad else ":\n  " + "\n  ".join(bad[:10])))
