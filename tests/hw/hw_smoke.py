#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Hardware smoke test: this tree's lpmd on a real machine, then a check that
it put everything back.

    sudo systemctl stop intel_lpmd
    sudo tests/hw/hw_smoke.py --seconds 120 --load 30
    sudo systemctl start intel_lpmd

Before starting lpmd it records everything lpmd can change: per CPU the
EPP, EPB, scaling_min/max_freq and online state; intel_pstate's status and
min/max_perf_pct; every cgroup's cpuset.cpus and lpmd's own lpm cgroup; IRQ
affinity; the workload hint settings; the platform profile; the SoC slider
parameters; sched_itmt_enabled and gt_ia_bias (debugfs). It runs lpmd with
the installed configuration (/etc/intel_lpmd), moves it through ON, AUTO,
PROCESS-PRECONFIG and OFF (and back to AUTO), optionally under full CPU
load, checking that it keeps running and answering, then stops it with
SIGTERM.

Passes if lpmd exits 0 and every recorded value is back, and every PID lpmd
moved (it logs each one) that is still running has its old affinity again.
IRQ affinity is not compared while irqbalance runs (irqbalance moves IRQs
itself). Exit status 0 pass, 1 fail, 2 could not run.

Results: $LPMD_TEST_OUT/hw/<time>/ (report.json, lpmd.log, diff.txt).
"""

import argparse
import datetime
import glob
import json
import multiprocessing
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]


def read(path):
    try:
        return Path(path).read_text().strip()
    except OSError:
        return None


def snapshot():
    s = {}
    for cpu in sorted(glob.glob("/sys/devices/system/cpu/cpu[0-9]*")):
        for f in ("cpufreq/energy_performance_preference", "power/energy_perf_bias",
                  "cpufreq/scaling_min_freq", "cpufreq/scaling_max_freq", "online"):
            v = read(f"{cpu}/{f}")
            if v is not None:
                s[f"{cpu}/{f}"] = v
    for f in ("status", "min_perf_pct", "max_perf_pct", "no_turbo",
              "hwp_dynamic_boost"):
        v = read(f"/sys/devices/system/cpu/intel_pstate/{f}")
        if v is not None:
            s[f"intel_pstate/{f}"] = v
    for root, dirs, files in os.walk("/sys/fs/cgroup"):
        if "cpuset.cpus" in files:
            v = read(f"{root}/cpuset.cpus")
            if v is not None:
                s[f"{root}/cpuset.cpus"] = v
    s["cgroup lpm exists"] = str(os.path.isdir("/sys/fs/cgroup/lpm"))
    for irq in glob.glob("/proc/irq/[0-9]*/smp_affinity_list"):
        v = read(irq)
        if v is not None:
            s[irq] = v
    for f in glob.glob("/sys/bus/pci/devices/0000:00:04.0/workload_hint/*") + \
            glob.glob("/sys/class/platform-profile/*/profile") + \
            ["/sys/firmware/acpi/platform_profile",
             "/sys/module/processor_thermal_soc_slider/parameters/slider_balance",
             "/sys/module/processor_thermal_soc_slider/parameters/slider_offset",
             "/sys/kernel/debug/x86/sched_itmt_enabled",
             "/sys/kernel/debug/dri/0/gt0/gt_ia_bias"]:
        if f.endswith("workload_type_index"):
            continue  # firmware's current hint, not a setting
        v = read(f)
        if v is not None:
            s[f] = v
    return s


def affinities():
    out = {}
    for p in os.listdir("/proc"):
        if p.isdigit():
            try:
                out[int(p)] = (read(f"/proc/{p}/comm"), read(f"/proc/{p}/stat").split()[21],
                               sorted(os.sched_getaffinity(int(p))))
            except (OSError, AttributeError, IndexError):
                pass
    return out


def platform_config():
    """The /etc/intel_lpmd file lpmd picks for this CPU, by family and model."""
    info = Path("/proc/cpuinfo").read_text()
    fam = int(re.search(r"^cpu family\s*:\s*(\d+)", info, re.M).group(1))
    model = int(re.search(r"^model\s*:\s*(\d+)", info, re.M).group(1))
    for f in (f"/etc/intel_lpmd/intel_lpmd_config_F{fam}_M{model}.xml",
              "/etc/intel_lpmd/intel_lpmd_config.xml"):
        if os.path.exists(f):
            return f
    return None


def control(*args):
    p = subprocess.run([str(REPO / "tools/intel_lpmd_control"), *args],
                       capture_output=True, text=True, timeout=20)
    return p.returncode, (p.stdout + p.stderr).strip()


def control_retry(*args):
    for _ in range(5):
        rc, out = control(*args)
        if "rate limited" not in out:
            return rc, out
        time.sleep(2.1)
    return rc, out


def burn(seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        pass


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--seconds", type=int, default=60, help="run time (default 60)")
    ap.add_argument("--load", type=int, default=0,
                    help="seconds of full CPU load in the middle of the run")
    ap.add_argument("--lpmd", default=str(REPO / "intel_lpmd"), help="lpmd binary")
    ap.add_argument("--loglevel", default="debug")
    ap.add_argument("--process-cpuset", action="store_true",
                    help="run on a copy of the platform config with "
                         "<UseProcessCPUSet> 1 (the installed file is not changed)")
    a = ap.parse_args()

    if os.geteuid() != 0:
        print("run as root", file=sys.stderr)
        return 2
    if subprocess.run(["pgrep", "-x", "intel_lpmd"], capture_output=True).returncode == 0:
        print("an intel_lpmd is running: stop it first (systemctl stop intel_lpmd)",
              file=sys.stderr)
        return 2
    for f in (a.lpmd, REPO / "tools/intel_lpmd_control"):
        if not os.access(f, os.X_OK):
            print(f"{f} missing: build the tree first", file=sys.stderr)
            return 2

    # Under sudo, results go to the invoking user's cache, owned by them.
    owner = os.environ.get("SUDO_USER")
    home = Path(os.path.expanduser(f"~{owner}")) if owner else Path.home()
    base = Path(os.environ.get("LPMD_TEST_OUT") or home / ".cache" / "intel-lpmd-test")
    out = base / "hw" / datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    out.mkdir(parents=True)
    report = {"result": None, "checks": [], "notes": []}

    def check(ok, msg):
        report["checks"].append({"ok": bool(ok), "msg": msg})
        print(("PASS " if ok else "FAIL ") + msg, flush=True)

    lpmd_args = [a.lpmd, "--no-daemon", f"--loglevel={a.loglevel}", "--dbus-enable"]
    if a.process_cpuset:
        conf = platform_config()
        if not conf:
            print("no platform config found in /etc/intel_lpmd", file=sys.stderr)
            return 2
        text = Path(conf).read_text()
        text, n = re.subn(r"<UseProcessCPUSet>\s*\d+\s*</UseProcessCPUSet>",
                          "<UseProcessCPUSet>1</UseProcessCPUSet>", text)
        if not n:
            print(f"{conf} has no <UseProcessCPUSet>", file=sys.stderr)
            return 2
        copy = out / os.path.basename(conf)
        copy.write_text(text)
        lpmd_args.append(f"--config={copy}")
        report["notes"].append(f"{os.path.basename(conf)} with <UseProcessCPUSet> 1")

    irqbalance = subprocess.run(["pgrep", "-x", "irqbalance"],
                                capture_output=True).returncode == 0
    before = snapshot()
    aff_before = affinities()
    log = open(out / "lpmd.log", "w")
    t0 = time.monotonic()
    lpmd = subprocess.Popen(lpmd_args, stdout=log, stderr=subprocess.STDOUT)

    up = False
    for _ in range(100):
        if lpmd.poll() is not None:
            break
        if control("STATUS")[0] == 0:
            up = True
            break
        time.sleep(0.2)
    if not up:
        log.close()
        tail = (out / "lpmd.log").read_text(errors="replace")[-2000:]
        print(f"lpmd did not come up (exit {lpmd.poll()}):\n{tail}", file=sys.stderr)
        if lpmd.poll() is None:
            lpmd.kill()
        report["result"] = "SKIP"
        (out / "report.json").write_text(json.dumps(report, indent=1))
        return 2
    check(True, "lpmd started and answers on D-Bus")

    modes = ["ON", "AUTO", "PROCESS-PRECONFIG", "OFF", "AUTO"]
    step = max(a.seconds / len(modes), 3)
    burners = []
    for i, mode in enumerate(modes):
        rc, msg = control_retry(mode)
        check(rc == 0, f"{mode}: {msg or 'ok'}")
        if a.load and i == len(modes) // 2:
            n = os.cpu_count()
            burners = [multiprocessing.Process(target=burn, args=(a.load,)) for _ in range(n)]
            for b in burners:
                b.start()
            report["notes"].append(f"{n} CPUs loaded for {a.load} s during {mode}")
        end = time.monotonic() + step
        while time.monotonic() < end:
            if lpmd.poll() is not None:
                break
            time.sleep(1)
        check(lpmd.poll() is None and control("STATUS")[0] == 0,
              f"still running and answering after {mode}")
        if lpmd.poll() is not None:
            break
    for b in burners:
        b.join()

    lpmd.send_signal(signal.SIGTERM)
    try:
        rc = lpmd.wait(15)
    except subprocess.TimeoutExpired:
        lpmd.kill()
        rc = "killed after 15 s"
    log.close()
    check(rc == 0, f"exits 0 on SIGTERM (got {rc})")
    time.sleep(1)

    after = snapshot()
    diffs = []
    for k, v in before.items():
        if irqbalance and k.startswith("/proc/irq/"):
            continue
        if after.get(k) != v:
            diffs.append(f"{k}: {v!r} -> {after.get(k)!r}")
    for k in after.keys() - before.keys():
        if k.endswith("cpuset.cpus") and "/lpm" in k:
            diffs.append(f"{k}: left behind ({after[k]!r})")
    if irqbalance:
        report["notes"].append("irqbalance runs: IRQ affinity not compared")
    check(not diffs, f"{len(before)} settings restored" +
          ("" if not diffs else f", {len(diffs)} not (diff.txt)"))

    # PIDs lpmd moved: it logs "affinity pid N comm=..." for each one.
    text = (out / "lpmd.log").read_text(errors="replace")
    touched = {int(p) for p in re.findall(r"\baffinity pid (\d+) comm=", text)}
    aff_after = affinities()
    wrong = []
    for pid in sorted(touched):
        b, c = aff_before.get(pid), aff_after.get(pid)
        if not b or not c or b[1] != c[1]:
            continue  # started or ended while lpmd ran, or PID reused
        if b[2] != c[2]:
            wrong.append(f"pid {pid} ({c[0]}): {b[2]} -> {c[2]}")
    check(not wrong, f"{len(touched)} PIDs lpmd moved: own affinity back" +
          ("" if not wrong else f", {len(wrong)} not (diff.txt)"))
    (out / "diff.txt").write_text("\n".join(diffs + wrong) + "\n")

    sanitizer = re.search(r"ERROR: \w+Sanitizer|runtime error:", text)
    check(not sanitizer, "no sanitizer report")
    report["seconds"] = round(time.monotonic() - t0, 1)
    report["result"] = "PASS" if all(c["ok"] for c in report["checks"]) else "FAIL"
    report["lpmd"] = a.lpmd
    report["commit"] = subprocess.run(["git", "-C", str(REPO), "log", "-1", "--format=%h %s"],
                                      capture_output=True, text=True).stdout.strip()
    (out / "report.json").write_text(json.dumps(report, indent=1))
    if owner:
        shutil.chown(base, owner)
        for p in [base / "hw", out, *out.iterdir()]:
            shutil.chown(p, owner)
    print(f"{report['result']}: {out}/report.json, {out}/lpmd.log")
    return 0 if report["result"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
