# SPDX-License-Identifier: GPL-2.0-or-later
"""Unit layer: the standalone C tests (ASan + UBSan), the focus helper test,
and a check that every shipped platform config is installed.

    python3 -m pytest tests/unit

The C tests link the real process_cpuset and class resolver sources and
touch only a child process they fork themselves. The focus helper test
runs the built helper against private D-Bus daemons. None needs root.
"""

import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]
SANITIZE = "-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all"


def run(cmd, env=None, timeout=600):
    p = subprocess.run(cmd, cwd=REPO, env=env, capture_output=True, text=True,
                       timeout=timeout)
    return p.returncode, p.stdout + p.stderr


def c_test(script):
    if not (REPO / "config.h").exists():
        pytest.skip("configure the tree first (./autogen.sh)")
    env = dict(os.environ)
    if os.environ.get("LPMD_TEST_NO_SANITIZE") != "1":
        env["LPMD_TEST_CFLAGS"] = SANITIZE
        env.setdefault("UBSAN_OPTIONS", "print_stacktrace=1")
    rc, out = run(["bash", f"tests/unit/{script}"], env=env)
    if "SKIP" in out and rc == 0:
        pytest.skip(out.strip().splitlines()[-1])
    assert rc == 0, out
    assert "runtime error" not in out, out


def test_class_unset():
    """Unset classes are left alone; focus before bind; release after re-place."""
    c_test("class_unset.sh")


def test_unit_match():
    """<Unit> and cgroup matching of process_cpuset entries."""
    c_test("unit_match.sh")


def test_focus_helper():
    """KDE focus helper registration and recovery on private buses."""
    helper = REPO / "tools/intel_lpmd_focus_helper"
    if not helper.exists():
        pytest.skip("build the tree first (make)")
    if not shutil.which("dbus-daemon"):
        pytest.skip("dbus-daemon not installed")
    try:
        import gi  # noqa: F401
    except ImportError:
        pytest.skip("PyGObject not installed")
    rc, out = run([sys.executable, "-W", "ignore", "tests/unit/focus_helper.py",
                   str(helper)], timeout=120)
    assert rc == 0, out


def test_shipped_configs_installed():
    """Every data/intel_lpmd_config_F*_M*.xml is in both install lists."""
    am = (REPO / "data/Makefile.am").read_text().split()
    simple = (REPO / "Makefile.simple").read_text().split()
    missing = []
    for f in sorted((REPO / "data").glob("intel_lpmd_config_F*_M*.xml")):
        if f.name not in am:
            missing.append(f"data/Makefile.am: {f.name}")
        if f"data/{f.name}" not in simple:
            missing.append(f"Makefile.simple: {f.name}")
    assert not missing, "not installed:\n" + "\n".join(missing)
