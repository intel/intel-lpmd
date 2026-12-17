# SPDX-License-Identifier: GPL-2.0-or-later
"""lpmd starts on a faked Lunar Lake, finds the P-, E- and LP E-cores the
topology has, answers on D-Bus, and exits 0 on SIGTERM."""

PLATFORM = {
    "topology": "model=189 P=0-1 E=2-5 L=6-7",
    "config": {"UseProcessCPUSet": 1},
}


def run(g):
    g.wait_log(r"Detected 2 Pcores, 4 Ecores, 2 Lcores", 5)
    g.wait_log(r"process_cpuset: groups Pcores=\[0-1\] Ecores=\[2-5\] Lcores=\[6-7\]", 5)
    rc, out = g.control("STATUS")
    g.check(rc == 0, f"STATUS answers: {out}")
