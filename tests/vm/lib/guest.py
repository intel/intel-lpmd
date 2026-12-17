# SPDX-License-Identifier: GPL-2.0-or-later
"""Inside the VM: the fake platform and what a scenario uses to drive lpmd.

A scenario's run(g) gets a Guest. The platform it runs on is described by
the scenario's PLATFORM dict (see tests/vm/README.md):

  - a hybrid CPU topology, faked for lpmd alone by an LD_PRELOAD shim that
    answers its CPUID instructions (lib/fake_cpuid.c);
  - processes with the names and cgroups a scenario asks for, in a cgroup
    tree laid out as systemd lays it out (system services, a user's apps
    under user@<uid>.service, a login session);
  - a private system bus with lpmd's D-Bus policy;
  - /etc/intel_lpmd from this tree's data/, with the scenario's edits.

Nothing here touches the host: /etc and /tmp are overlays, /run and the
cgroup tree belong to the VM.
"""

import json
import os
import re
import shutil
import signal
import subprocess
import time
import traceback

REPO = os.environ["LPMD_REPO"]
OUT = os.environ["LPMD_OUT"]
BUILD = os.environ["LPMD_BUILD"]
CONF = "/etc/intel_lpmd"
RUN = "/run/lpmd-test"
CG = "/sys/fs/cgroup"
USER_UID = 1000


class CheckFailed(Exception):
    pass


def cpulist(cpus):
    """{0, 1, 2, 5} -> '0-2,5'"""
    out, cpus = [], sorted(cpus)
    i = 0
    while i < len(cpus):
        j = i
        while j + 1 < len(cpus) and cpus[j + 1] == cpus[j] + 1:
            j += 1
        out.append(str(cpus[i]) if i == j else f"{cpus[i]}-{cpus[j]}")
        i = j + 1
    return ",".join(out)


def parse_cpulist(s):
    cpus = set()
    for part in filter(None, s.strip().split(",")):
        a, _, b = part.partition("-")
        cpus.update(range(int(a), int(b or a) + 1))
    return cpus


def topology_groups(topo):
    """'model=189 P=0-1 E=2-5 L=6-7' -> {'model': 189, 'P': {0, 1}, ...}"""
    g = {"P": set(), "E": set(), "L": set(), "model": 0, "family": 6}
    for tok in topo.split():
        k, _, v = tok.partition("=")
        g[k] = int(v, 0) if k in ("model", "family") else parse_cpulist(v)
    return g


class Guest:
    def __init__(self, platform):
        self.p = platform
        self.topology = platform.get("topology", "model=189 P=0-1 E=2-5 L=6-7")
        self.groups = topology_groups(self.topology)
        self.model = self.groups["model"]
        self.family = self.groups["family"]
        self.all_cpus = set(range(os.cpu_count()))
        self.lpmd = None
        self.lpmd_bin = os.environ.get("LPMD_BIN") or os.path.join(REPO, "intel_lpmd")
        if platform.get("asan") and not os.environ.get("LPMD_BIN"):
            self.lpmd_bin = os.path.join(BUILD, "intel_lpmd-asan")
        self.control_bin = os.path.join(REPO, "tools/intel_lpmd_control")
        self.log_path = os.path.join(OUT, "lpmd.log")
        self.checks = []
        self.procs = []
        self.starts = 0

    # ---------- platform ----------

    def setup(self):
        os.makedirs(RUN, exist_ok=True)
        os.makedirs(os.path.join(RUN, "bin"), exist_ok=True)
        self._setup_dbus()
        self._setup_config()

    def _setup_dbus(self):
        os.makedirs("/etc/dbus-1/system.d", exist_ok=True)
        shutil.copy(os.path.join(REPO, "data/org.freedesktop.intel_lpmd.conf"),
                    "/etc/dbus-1/system.d/")
        os.makedirs("/run/dbus", exist_ok=True)
        subprocess.run(["dbus-daemon", "--system", "--fork"], check=True)
        self.wait_until(lambda: os.path.exists("/run/dbus/system_bus_socket"),
                        5, "system bus socket")

    def config_file(self):
        return os.path.join(CONF, f"intel_lpmd_config_F{self.family}_M{self.model}.xml")

    def _setup_config(self):
        shutil.rmtree(CONF, ignore_errors=True)
        os.makedirs(CONF)
        for f in os.listdir(os.path.join(REPO, "data")):
            if f.endswith(".xml"):
                shutil.copy(os.path.join(REPO, "data", f), CONF)
        for tag, value in self.p.get("config", {}).items():
            self.set_config(tag, value)
        for cls, cores in self.p.get("class_defaults", {}).items():
            self.set_class_default(cls, cores)
        if "process_cpuset_user" in self.p:
            self.write_conf("process_cpuset_user.xml",
                            process_xml(self.p["process_cpuset_user"]))

    def write_conf(self, name, text):
        with open(os.path.join(CONF, name), "w") as f:
            f.write(text)

    def set_config(self, tag, value):
        """Set every <tag> in the model's config file to value."""
        path = self.config_file()
        text = open(path).read()
        new, n = re.subn(rf"<{tag}>[^<]*</{tag}>", f"<{tag}>{value}</{tag}>", text)
        if not n:
            raise CheckFailed(f"{path} has no <{tag}>")
        open(path, "w").write(new)

    def set_class_default(self, cls, cores):
        """<ClassDefaults><Cls><Cores>cores</Cores>, cores None removes it."""
        path = self.config_file()
        text = open(path).read()
        if cores is None:
            new, n = re.subn(rf"\s*<{cls}>.*?</{cls}>", "", text, flags=re.S)
        else:
            new, n = re.subn(rf"(<{cls}>\s*<Cores>)[^<]*(</Cores>)",
                             rf"\g<1>{cores}\g<2>", text)
        if not n:
            raise CheckFailed(f"{path} has no <{cls}> to change")
        open(path, "w").write(new)

    def cores(self, spec):
        """'ActivePcores, ActiveLcores' -> CPU set under the fake topology."""
        out = set()
        for tok in re.split(r"[,\s]+", spec.strip()):
            key = {"ActivePcores": "P", "ActiveEcores": "E",
                   "ActiveLcores": "L"}.get(tok)
            out |= self.groups[key] if key else parse_cpulist(tok)
        return out

    # ---------- processes ----------

    def cgroup_for(self, where, name):
        u = f"user.slice/user-{USER_UID}.slice"
        return os.path.join(CG, {
            "app": f"{u}/user@{USER_UID}.service/app.slice/app-{name}.scope",
            "background": f"{u}/user@{USER_UID}.service/background.slice/{name}.service",
            "session": f"{u}/session-1.scope",
            "system": f"system.slice/{name}.service",
            "root": "",
        }[where])

    def binary(self, name):
        path = os.path.join(RUN, "bin", name)
        if not os.path.exists(path):
            shutil.copy(os.path.join(BUILD, "testproc"), path)
            os.chmod(path, 0o755)
        return path

    def spawn(self, name, where="app", args=(), uid=None, wait_comm=True):
        """Start a test process called @name in the cgroup @where."""
        cg = self.cgroup_for(where, name)
        os.makedirs(cg, exist_ok=True)
        if uid is None:
            uid = 0 if where in ("system", "root") else USER_UID
        exe = self.binary(name)
        rename = os.path.join(RUN, f"rename-{name}")

        def child():
            with open(os.path.join(cg, "cgroup.procs"), "w") as f:
                f.write(str(os.getpid()))
            if uid:
                os.setgid(uid)
                os.setuid(uid)

        env = dict(os.environ, TESTPROC_RENAME=rename)
        env.pop("LD_PRELOAD", None)
        p = subprocess.Popen([exe, *args], preexec_fn=child, env=env,
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.procs.append(p)
        if wait_comm:
            self.wait_until(lambda: self.comm(p.pid) == name[:15], 5,
                            f"{name} started")
        return p.pid

    def rename(self, pid, name):
        """Make @pid rename itself to @name (prctl PR_SET_NAME)."""
        exe_name = os.path.basename(os.readlink(f"/proc/{pid}/exe"))
        with open(os.path.join(RUN, f"rename-{exe_name}"), "w") as f:
            f.write(name)
        os.kill(pid, signal.SIGUSR1)
        self.wait_until(lambda: self.comm(pid) == name[:15], 5, f"renamed to {name}")

    def kill(self, pid):
        try:
            os.kill(pid, signal.SIGKILL)
        except ProcessLookupError:
            pass

    @staticmethod
    def comm(pid):
        try:
            return open(f"/proc/{pid}/comm").read().strip()
        except OSError:
            return None

    @staticmethod
    def affinity(pid):
        return os.sched_getaffinity(pid)

    def affinity_str(self, pid):
        return cpulist(self.affinity(pid))

    # ---------- lpmd ----------

    def set_topology(self, topo):
        """Use another faked CPU from the next start_lpmd() on."""
        self.topology = topo
        self.groups = topology_groups(topo)
        self.model = self.groups["model"]
        self.family = self.groups["family"]

    def start_lpmd(self, args=None, wait=True):
        args = args if args is not None else self.p.get(
            "lpmd_args", ["--no-daemon", "--loglevel=debug", "--dbus-enable"])
        env = dict(os.environ, LPMD_FAKE_TOPOLOGY=self.topology,
                   LD_PRELOAD=os.path.join(BUILD, "fake_cpuid.so"),
                   ASAN_OPTIONS="handle_segv=0:verify_asan_link_order=0:"
                                "detect_leaks=1:abort_on_error=0:exitcode=99",
                   UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1:exitcode=98")
        self.starts += 1
        log = open(self.log_path, "a")
        log.write(f"===== start {self.starts}: {' '.join(args)}\n")
        log.flush()
        self.log_offset = os.path.getsize(self.log_path)
        self.lpmd = subprocess.Popen([self.lpmd_bin, *args], env=env,
                                     stdout=log, stderr=subprocess.STDOUT)
        if wait:
            self.wait_ready()
        return self.lpmd.pid

    def wait_ready(self, timeout=20):
        """lpmd owns its bus name and answers a call."""
        self.wait_until(lambda: self.lpmd.poll() is not None or
                        self.control("STATUS", check=False)[0] == 0,
                        timeout, "lpmd answers on D-Bus")
        if self.lpmd.poll() is not None:
            raise CheckFailed(f"lpmd exited with {self.lpmd.returncode} at start")

    def stop_lpmd(self, timeout=10):
        """SIGTERM lpmd; returns its exit status."""
        if not self.lpmd or self.lpmd.poll() is not None:
            return self.lpmd.returncode if self.lpmd else None
        self.lpmd.send_signal(signal.SIGTERM)
        try:
            return self.lpmd.wait(timeout)
        except subprocess.TimeoutExpired:
            self.lpmd.kill()
            self.lpmd.wait()
            raise CheckFailed(f"lpmd did not exit within {timeout} s of SIGTERM")

    def control(self, *args, check=True, timeout=15):
        """Run intel_lpmd_control. lpmd takes one privileged call per 2 s
        (lpmd_dbus_enforce_privilege_policy()); wait that out and retry."""
        for _ in range(5):
            p = subprocess.run([self.control_bin, *map(str, args)],
                               capture_output=True, text=True, timeout=timeout)
            out = (p.stdout + p.stderr).strip()
            if "rate limited" not in out:
                break
            time.sleep(2.1)
        if check and p.returncode != 0:
            raise CheckFailed(f"intel_lpmd_control {' '.join(map(str, args))}: "
                              f"exit {p.returncode}: {out}")
        return p.returncode, out

    def describe(self, pid):
        return self.control("GET-PID-CLASSIFICATION", pid, check=False)[1]

    def bus(self):
        """This process's own system bus connection. It stays open: lpmd
        watches the connection that registered a focus helper and reverts
        when it goes away, as when a real helper exits."""
        from gi.repository import Gio
        if getattr(self, "_bus", None) is None or self._bus.is_closed():
            addr = Gio.dbus_address_get_for_bus_sync(Gio.BusType.SYSTEM, None)
            flags = (Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
                     Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION)
            self._bus = Gio.DBusConnection.new_for_address_sync(addr, flags, None, None)
        return self._bus

    def helper_disconnect(self):
        """Close the connection, as a focus helper that exits does."""
        if getattr(self, "_bus", None) is not None:
            self._bus.close_sync(None)
            self._bus = None

    def dbus(self, method, signature="", *args, timeout=10):
        """Call an lpmd method directly; returns the unpacked reply."""
        from gi.repository import Gio, GLib
        bus = self.bus()
        params = GLib.Variant(f"({signature})", args) if signature else None
        r = bus.call_sync("org.freedesktop.intel_lpmd", "/org/freedesktop/intel_lpmd",
                          "org.freedesktop.intel_lpmd", method, params, None,
                          Gio.DBusCallFlags.NONE, timeout * 1000, None)
        return r.unpack() if r else None

    def log(self):
        try:
            return open(self.log_path, errors="replace").read()
        except OSError:
            return ""

    def log_since_start(self):
        return self.log()[self.log_offset:]

    def wait_log(self, pattern, timeout=10, msg=None):
        rx = re.compile(pattern)
        self.wait_until(lambda: rx.search(self.log_since_start()), timeout,
                        msg or f"log matches {pattern!r}")

    # ---------- checks ----------

    def wait_until(self, pred, timeout, msg):
        deadline = time.monotonic() + timeout
        while True:
            try:
                if pred():
                    return
            except (OSError, CheckFailed):
                pass
            if time.monotonic() > deadline:
                raise CheckFailed(f"timed out after {timeout} s: "
                                  f"{msg() if callable(msg) else msg}")
            time.sleep(0.1)

    def check(self, cond, msg, fatal=True):
        text = msg() if callable(msg) else msg
        self.checks.append({"ok": bool(cond), "msg": text})
        print(("PASS " if cond else "FAIL ") + text, flush=True)
        if not cond and fatal:
            raise CheckFailed(text)

    def expect(self, cond, msg):
        """A check that does not stop the scenario: it still fails it."""
        self.check(cond, msg, fatal=False)

    def check_affinity(self, pid, want, msg, timeout=5):
        """Wait up to @timeout for @pid's affinity to be @want (a set or a
        cores spec), then record the check."""
        want = self.cores(want) if isinstance(want, str) else set(want)
        try:
            self.wait_until(lambda: self.affinity(pid) == want, timeout, msg)
        except CheckFailed:
            pass
        got = self.affinity(pid)
        self.check(got == want, f"{msg}: [{cpulist(got)}]" +
                   ("" if got == want else f", wanted [{cpulist(want)}]"))

    def cleanup(self):
        for p in self.procs:
            if p.poll() is None:
                p.kill()


def process_xml(entries):
    """[{'Name': 'x', 'Classification': 'background'}, ...] -> XML text."""
    body = []
    for e in entries:
        body.append("  <Process>")
        for k, v in e.items():
            body.append(f"    <{k}>{v}</{k}>")
        body.append("  </Process>")
    return ("<?xml version=\"1.0\"?>\n<ProcessCpusetConfig>\n" +
            "\n".join(body) + "\n</ProcessCpusetConfig>\n")


SANITIZER = re.compile(r"ERROR: (Address|Leak)Sanitizer|runtime error:|"
                       r"SUMMARY: \w+Sanitizer")


def main(scenario_path):
    import importlib.util
    spec = importlib.util.spec_from_file_location("scenario", scenario_path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    g = Guest(getattr(mod, "PLATFORM", {}))
    result = {"scenario": os.path.basename(scenario_path)[:-3], "status": "pass",
              "error": None}
    t0 = time.monotonic()
    try:
        g.setup()
        if g.p.get("autostart", True):
            g.start_lpmd()
        mod.run(g)
        if g.lpmd and g.lpmd.poll() is None:
            rc = g.stop_lpmd()
            g.check(rc == 0, f"lpmd exits with 0 on SIGTERM (got {rc})")
        failed = [c["msg"] for c in g.checks if not c["ok"]]
        if failed:
            raise CheckFailed("; ".join(failed))
    except CheckFailed as e:
        result.update(status="fail", error=str(e))
    except Exception:
        result.update(status="fail", error=traceback.format_exc())
    finally:
        g.cleanup()
        if g.lpmd and g.lpmd.poll() is None:
            g.lpmd.kill()
    m = SANITIZER.search(g.log())
    if m and result["status"] == "pass":
        result.update(status="fail", error=f"sanitizer report in lpmd.log: {m.group(0)}")
    result["checks"] = g.checks
    result["seconds"] = round(time.monotonic() - t0, 1)
    with open(os.path.join(OUT, "result.json"), "w") as f:
        json.dump(result, f, indent=1)
    print(f"RESULT {result['status']}", flush=True)


if __name__ == "__main__":
    import sys
    main(sys.argv[1])
