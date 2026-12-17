# SPDX-License-Identifier: GPL-2.0-or-later
"""Random D-Bus calls to lpmd built with ASan + UBSan.

Every method in src/intel_lpmd_dbus_interface.xml except Terminate, with
arguments of the declared types: real PIDs (bound, unbound, system, a login
session, lpmd itself), missing ones, 0, -1, INT_MIN/INT_MAX; names and
classifications that are real, empty, long, non-ASCII, XML and printf
syntax, path traversal. ADD-PROCESS writes them into
process_cpuset_user.xml, so the overlay parser reads them back.

Mode changes are limited to one per 2 s: the fuzzer makes one whenever the
limit allows, so lpmd moves through ON, OFF, AUTO, PRECONFIG and UNBIND
while the other calls arrive. lpmd must answer every call, keep running,
exit 0, and report no sanitizer error or leak.

LPMD_DBUS_FUZZ_SEED and LPMD_DBUS_FUZZ_CALLS choose another run.
"""

import os
import random
import sys
import time
import xml.etree.ElementTree as ET

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "lib"))
from platforms import placement  # noqa: E402

PLATFORM = placement(
    asan=True,
    timeout=400,
    config={"AllowUserFocusHelper": 1},
    process_cpuset_user=[
        {"Name": "lpmdfz", "Classification": "background"},
        {"Name": "lpmdfzsys", "Classification": "utility"},
    ])

PRIVILEGED = {"LPM_FORCE_ON", "LPM_FORCE_OFF", "LPM_AUTO",
              "LPM_PROCESS_PRECONFIG", "LPM_UNBIND_ALL"}
SKIP = {"Terminate"}

STRINGS = [
    "", "lpmdfz", "lpmdfzsys", "firefox", "*", "?", "a" * 15, "a" * 16,
    "a" * 255, "a" * 4096, "x" * 70000, "%s%s%s%n", "%x" * 50, "../../etc/passwd",
    "/proc/self/mem", "<Process>", "</ProcessCpusetConfig>", "&amp;", "&#0;",
    "]]>", "<!ENTITY x SYSTEM 'file:///etc/shadow'>", "é中�",
    "\U0001F600", "name with spaces", "tab\there", "new\nline",
    "background", "utility", "user_initiated", "user_interactive", "realtime",
    "Unclassified", "GameProfileCPU", "GameProfileGPU", "GameProfileMixed",
    "BACKGROUND", "unknown_class", "0-1023", "-1", ",,,", "Pcores",
]
INTS = [0, 1, -1, 2, 2**31 - 1, -2**31, 4000000, 32768, 65535]


def methods():
    path = os.path.join(os.environ["LPMD_REPO"], "src/intel_lpmd_dbus_interface.xml")
    out = []
    for m in ET.parse(path).getroot().iter("method"):
        name = m.get("name")
        sig = "".join(a.get("type") for a in m.iter("arg")
                      if a.get("direction", "in") == "in")
        if name not in SKIP:
            out.append((name, sig))
    return out


def run(g):
    from gi.repository import GLib

    seed = int(os.environ.get("LPMD_DBUS_FUZZ_SEED", "1"))
    calls = int(os.environ.get("LPMD_DBUS_FUZZ_CALLS", "3000"))
    rnd = random.Random(seed)
    pids = [g.spawn("lpmdfz"), g.spawn("lpmdfz", "session"),
            g.spawn("lpmdfzsys", "system"), g.spawn("lpmdunbound"),
            g.spawn("lpmdfz", args=["fork", "3"]), g.lpmd.pid, 1, os.getpid()]
    g.control("PROCESS-PRECONFIG")
    ms = methods()
    g.check(len(ms) >= 15, f"{len(ms)} methods from the interface XML")
    plain = [m for m in ms if m[0] not in PRIVILEGED]
    priv = [m for m in ms if m[0] in PRIVILEGED]
    last_priv = 0.0
    errors = {}
    log = open(os.path.join(os.environ["LPMD_OUT"], "dbus_calls.log"), "w")

    def arg(t):
        if t == "i":
            return rnd.choice(INTS + pids * 2 + [rnd.randint(-2**31, 2**31 - 1)])
        return rnd.choice(STRINGS)

    for n in range(calls):
        if time.monotonic() - last_priv > 2.05:
            name, sig = rnd.choice(priv)
            last_priv = time.monotonic()
        else:
            name, sig = rnd.choice(plain)
        args = tuple(arg(t) for t in sig)
        log.write(f"{n} {name}{args!r}\n"[:400])
        try:
            g.dbus(name, sig, *args, timeout=20)
            kind = "ok"
        except GLib.Error as e:
            kind = e.message.split(":")[0]
            if "Timeout" in e.message or "NoReply" in e.message or \
               "ServiceUnknown" in e.message or "Disconnected" in e.message:
                log.flush()
                g.check(False, f"call {n} {name}{args!r:.200}: {e.message}")
        errors[kind] = errors.get(kind, 0) + 1
        if g.lpmd.poll() is not None:
            log.flush()
            g.check(False, f"lpmd exited ({g.lpmd.returncode}) after call {n} {name}")
    log.close()
    g.check(True, f"{calls} calls (seed {seed}): " +
            ", ".join(f"{k} {v}" for k, v in sorted(errors.items())))
    rc, out = g.control("STATUS", check=False)
    g.check(rc == 0, f"lpmd still answers: {out}")
