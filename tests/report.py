#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Write DIR/report.md from the results tests/run_all.sh --report DIR kept.

    tests/report.py DIR [--hw .../report.json ...]

The report has the CPU, kernel and distribution, the lpmd branch and commit,
a line per layer, every unit test and VM scenario with its result and time
(and the failure for any that failed), the fuzz targets' numbers, and each
hardware smoke test run given with --hw. It names no machine: no host name,
user or address.
"""

import argparse
import json
import platform
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path


def read(path, default=""):
    try:
        return Path(path).read_text().strip()
    except OSError:
        return default


def machine():
    info = read("/proc/cpuinfo")
    name = re.search(r"^model name\s*:\s*(.*)$", info, re.M)
    fam = re.search(r"^cpu family\s*:\s*(\d+)", info, re.M)
    model = re.search(r"^model\s*:\s*(\d+)", info, re.M)
    os_name = re.search(r'^PRETTY_NAME="?([^"\n]*)', read("/etc/os-release"), re.M)
    return [
        ("CPU", f"{name.group(1) if name else '?'} (family {fam.group(1) if fam else '?'}, "
                f"model {model.group(1) if model else '?'})"),
        ("Kernel", platform.release()),
        ("OS", os_name.group(1) if os_name else "?"),
    ]


def junit(path):
    if not Path(path).exists():
        return []
    rows = []
    for tc in ET.parse(path).getroot().iter("testcase"):
        name = tc.get("name", "")
        m = re.search(r"\[(.*)\]$", name)
        name = m.group(1) if m else name
        status, msg = "PASS", ""
        for tag, st in (("failure", "FAIL"), ("error", "ERROR"), ("skipped", "SKIP")):
            el = tc.find(tag)
            if el is not None:
                status = st
                msg = (el.get("message") or el.text or "").strip().splitlines()
                msg = msg[0][:200] if msg else ""
                if tag == "skipped" and "xfail" in (el.get("type") or "") + msg.lower():
                    status = "XFAIL"
                break
        rows.append((name, status, f"{float(tc.get('time', 0)):.1f}", msg))
    return rows


def table(rows, head):
    out = ["| " + " | ".join(head) + " |", "|" + "---|" * len(head)]
    out += ["| " + " | ".join(str(c).replace("|", "\\|") for c in r) + " |" for r in rows]
    return "\n".join(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("--hw", action="append", default=[])
    a = ap.parse_args()
    d = Path(a.dir)
    commit = read(d / "commit.txt").splitlines()
    md = ["# intel_lpmd test report", ""]
    md += [table(machine() + [
        ("VM kernel", read(d / "vm_kernel.txt", "-")),
        ("Branch", commit[0] if commit else "?"),
        ("Commit", (commit[1] if len(commit) > 1 else "?") +
                   (" (uncommitted changes)" if len(commit) > 2 else "")),
    ], ["", ""]), ""]
    md += ["## Summary", "", "```", read(d / "status.txt", "(no status)"), "```", ""]

    for title, f in (("Unit tests", "unit.xml"), ("VM scenarios", "vm.xml")):
        rows = junit(d / f)
        if rows:
            md += [f"## {title}", "", table(rows, ["Test", "Result", "s", "Note"]), ""]

    fuzz = read(d / "fuzz.log")
    if fuzz:
        rows = []
        for t, done, res in re.findall(r"=== (\w+): \d+ s\n(?:.*\n)*?#(\d+)\s+DONE.*\n(?:.*\n)*?\1: (PASS|FAIL)",
                                       fuzz + "\n"):
            rows.append((t, done, res))
        md += ["## Fuzzing", "", table(rows, ["Target", "Inputs", "Result"]) if rows
               else "```\n" + fuzz[-1500:] + "\n```", ""]

    for i, hw in enumerate(a.hw, 1):
        try:
            r = json.loads(Path(hw).read_text())
        except (OSError, ValueError) as e:
            md += [f"## Hardware smoke test {i}", "", f"could not read {hw}: {e}", ""]
            continue
        md += [f"## Hardware smoke test {i}: {r.get('result')}", "",
               table([("PASS" if c["ok"] else "FAIL", c["msg"]) for c in r.get("checks", [])],
                     ["Result", "Check"]), ""]
        if r.get("notes"):
            md += ["Notes: " + "; ".join(r["notes"]), ""]

    (d / "report.md").write_text("\n".join(md) + "\n")
    print(d / "report.md")
    return 0


if __name__ == "__main__":
    sys.exit(main())
