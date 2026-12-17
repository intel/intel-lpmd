# SPDX-License-Identifier: GPL-2.0-or-later
"""Run with python3 tests/unit/focus_helper.py [path-to-helper]. Requires PyGObject."""

import errno
import os
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager
from pathlib import Path

from gi.repository import Gio, GLib

HELPER = "org.freedesktop.intel_lpmd_focus_helper"
KWIN = "org.kde.KWin"
LPMD = "org.freedesktop.intel_lpmd"
LOGIN = "org.freedesktop.login1"
READY = "LPM_FOCUS_HELPER_READY"
PID = "LPM_SET_FOCUS_PID"
calls = []
ready_result = 0
pid_result = 0
scripting_ready = False


@contextmanager
def private_bus():
    with subprocess.Popen(["dbus-daemon", "--session", "--nofork", "--print-address"],
                          stdout=subprocess.PIPE, text=True) as daemon:
        try:
            address = daemon.stdout.readline().strip()
            flags = Gio.DBusConnectionFlags
            bus = Gio.DBusConnection.new_for_address_sync(
                address, flags.AUTHENTICATION_CLIENT | flags.MESSAGE_BUS_CONNECTION)
            yield bus, address
            bus.close_sync()
        finally:
            daemon.terminate()


def bus_call(bus, method, args):
    return bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus",
                         "org.freedesktop.DBus", method, args, None, 0, 1000).unpack()[0]


def own(bus, name):
    result = bus_call(bus, "RequestName", GLib.Variant("(su)", (name, 4)))
    assert result == 1


def release(bus, name):
    result = bus_call(bus, "ReleaseName", GLib.Variant("(s)", (name,)))
    assert result == 1


def wait_for(predicate):
    deadline = time.monotonic() + 6
    while not predicate():
        if time.monotonic() > deadline:
            raise AssertionError(f"Timed out with calls {calls}")
        GLib.MainContext.default().iteration(False)
        time.sleep(0.005)


def expect(*expected):
    wait_for(lambda: len(calls) >= len(expected))
    assert calls == list(expected), calls
    calls.clear()


def report(bus, pid):
    replies = []
    bus.call(HELPER, "/Focus", HELPER + ".Focus", "SetPid",
             GLib.Variant("(i)", (pid,)), None, 0, 2000, None,
             lambda connection, result: replies.append(result))
    wait_for(lambda: replies)
    bus.call_finish(replies[0])


def handle(bus, sender, path, interface, method, params, invocation):
    global scripting_ready
    if method == "loadScript":
        calls.append(method)
        if not scripting_ready:
            scripting_ready = True
            invocation.return_dbus_error("org.freedesktop.DBus.Error.UnknownObject",
                                         "Scripting is still starting")
            return
        invocation.return_value(GLib.Variant("(i)", (0,)))
    elif method == "start":
        calls.append(method)
        invocation.return_value(None)
    else:
        calls.append((method, params.unpack()[0]))
        result = ready_result if method == READY else pid_result
        if result == -errno.EACCES:
            invocation.return_dbus_error("org.freedesktop.DBus.Error.AccessDenied",
                                         "Focus request denied")
            return
        invocation.return_value(GLib.Variant("(i)", (result,)))


def test(session, system, env):
    global ready_result, pid_result
    kwin = Gio.DBusNodeInfo.new_for_xml("""
        <node><interface name="org.kde.kwin.Scripting">
          <method name="loadScript"><arg type="s"/><arg type="s"/>
            <arg type="i" direction="out"/></method>
          <method name="start"/>
        </interface></node>""")
    xml = Path(__file__).resolve().parents[2] / "src/intel_lpmd_dbus_interface.xml"
    lpmd = Gio.DBusNodeInfo.new_for_xml(xml.read_text())
    session.register_object("/Scripting", kwin.interfaces[0], handle)
    system.register_object("/org/freedesktop/intel_lpmd", lpmd.interfaces[0], handle)
    own(system, LOGIN)
    exe = sys.argv[1] if len(sys.argv) > 1 else "tools/intel_lpmd_focus_helper"
    with subprocess.Popen([exe], env=env) as helper:
        try:
            wait_for(lambda: bus_call(session, "NameHasOwner",
                                      GLib.Variant("(s)", (HELPER,))))
            own(system, LPMD)
            own(session, KWIN)
            expect("loadScript", "loadScript", "start")
            report(session, 100)
            report(session, 100)
            report(session, 200)
            expect((READY, 1), (PID, 100), (PID, 200))

            release(system, LPMD)
            own(system, LPMD)
            expect((READY, 1), (PID, 200))

            # A rejected PID doesn't invalidate the helper's registration.
            pid_result = -errno.EACCES
            report(session, 300)
            pid_result = 0
            report(session, 300)
            expect((PID, 300), (PID, 300))

            # Withdrawal can hit the same cooldown as registration.
            ready_result = -errno.EBUSY
            release(session, KWIN)
            expect((READY, 0))
            ready_result = 0
            expect((READY, 0))
            own(session, KWIN)
            expect("loadScript", "start")
            # Losing KWin before the script reports focus needs no withdrawal.
            release(session, KWIN)
            own(session, KWIN)
            expect("loadScript", "start")
            report(session, 0)
            report(session, 200)
            expect((READY, 1), (PID, 0), (PID, 200))

            # While registration is rate limited, keep only the latest PID.
            release(system, LPMD)
            ready_result = -errno.EBUSY
            own(system, LPMD)
            expect((READY, 1))
            report(session, 300)
            report(session, 400)
            assert not calls, calls
            ready_result = 0
            expect((READY, 1), (PID, 400))

            # UseProcessCPUSet=0 returns -1, AllowUserFocusHelper=0 denies
            # the method. Neither should generate a call per window switch.
            for ready_result in (-1, -errno.EACCES):
                release(system, LPMD)
                own(system, LPMD)
                expect((READY, 1))
                report(session, 500)
                report(session, 600)
                assert not calls, calls

            # The daemon also denies registration when the session is
            # inactive. Activation should replay the last PID without a restart.
            ready_result = 0
            system.emit_signal(None, "/org/freedesktop/login1/session/test",
                               "org.freedesktop.DBus.Properties", "PropertiesChanged",
                               GLib.Variant("(sa{sv}as)", (LOGIN + ".Session",
                                            {"Active": GLib.Variant("b", True)}, [])))
            expect((READY, 1), (PID, 600))

            subprocess.run([exe], env=env, check=True, timeout=3)
            assert helper.poll() is None
        finally:
            helper.terminate()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        os.environ["XDG_RUNTIME_DIR"] = tmp
        with private_bus() as (session, user_addr), private_bus() as (system, sys_addr):
            test(session, system, dict(os.environ, DBUS_SESSION_BUS_ADDRESS=user_addr,
                                       DBUS_SYSTEM_BUS_ADDRESS=sys_addr, XDG_CACHE_HOME=tmp))
