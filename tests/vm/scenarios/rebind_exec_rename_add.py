# SPDX-License-Identifier: GPL-2.0-or-later
"""A bound PID is placed again when it stops being what it was bound as
(907f0dd):

  - a launcher that execs the real application in the same PID, as
    gio-launch-desktop and systemd-executor do;
  - an application that renames itself (prctl(PR_SET_NAME));
  - ADD-PROCESS for a process that is already running.

An ADD-PROCESS entry is kept in process_cpuset_user.xml and used after a
restart."""

import os
import sys
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "lib"))
from platforms import placement  # noqa: E402

# Each process is first bound by an entry of its own, on CPUs that show,
# so that being placed again is seen and not mistaken for a first bind.
PLATFORM = placement(process_cpuset_user=[
    {"Name": "lpmdlauncher", "Classification": "user_interactive"},
    {"Name": "lpmdreal", "Classification": "background"},
    {"Name": "lpmdrenamer", "Classification": "user_interactive"},
    {"Name": "lpmdrenamed", "Classification": "utility"},
    {"Name": "lpmdlate", "Classification": "user_interactive"},
])


def run(g):
    g.control("PROCESS-PRECONFIG")

    # Launcher: bound under its own name first, then execs the real app.
    real = g.binary("lpmdreal")
    launcher = g.spawn("lpmdlauncher", args=["exec", "6", real])
    g.check_affinity(launcher, "ActivePcores", "launcher bound as itself", timeout=5)
    g.check(g.comm(launcher) == "lpmdlauncher", "and has not exec'd yet")
    g.wait_until(lambda: g.comm(launcher) == "lpmdreal", 10, "launcher exec'd")
    g.check_affinity(launcher, "ActiveLcores", "after exec, same PID placed as background")

    # Rename.
    r = g.spawn("lpmdrenamer")
    g.check_affinity(r, "ActivePcores", "renamer bound as itself")
    g.rename(r, "lpmdrenamed")
    g.check_affinity(r, "ActiveEcores, ActiveLcores", "after rename, placed as utility")

    # ADD-PROCESS for a running process.
    late = g.spawn("lpmdlate")
    g.check_affinity(late, "ActivePcores", "late process bound by its first entry")
    g.control("ADD-PROCESS", "lpmdlate", "background")
    g.check_affinity(late, "ActiveLcores", "ADD-PROCESS moves the running process")
    rc, out = g.control("GET-PROC-CLASSIFICATION", "lpmdlate")
    g.check("background" in out, f"GET-PROC-CLASSIFICATION: {out}")
    user_xml = open("/etc/intel_lpmd/process_cpuset_user.xml").read()
    g.check("lpmdlate" in user_xml, "entry written to process_cpuset_user.xml")

    # Restart: the persisted entry still applies.
    rc = g.stop_lpmd()
    g.check(rc == 0, f"lpmd exits with 0 (got {rc})")
    g.check_affinity(late, g.all_cpus, "lpmd exit restores it")
    g.start_lpmd()
    g.control("PROCESS-PRECONFIG")
    g.check_affinity(late, "ActiveLcores", "after restart, ADD-PROCESS entry still applies")
