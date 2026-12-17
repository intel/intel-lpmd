# SPDX-License-Identifier: GPL-2.0-or-later
"""VM layer: each scenario in scenarios/ in a VM of its own.

    tests/vm/run.sh [-k NAME]

Builds what the guest needs, then boots the running kernel (or
$LPMD_VM_KERNEL) with virtme-ng once per scenario. The guest runs
lib/guest.py, which builds the fake platform, runs the scenario and writes
result.json to $LPMD_TEST_OUT/vm/<scenario>/.
"""

import importlib.util
import json
import os
import shutil
import subprocess
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
OUT = Path(os.environ.get("LPMD_TEST_OUT") or
           Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) /
           "intel-lpmd-test") / "vm"
BUILD = OUT / "build"
KERNEL = os.environ.get("LPMD_VM_KERNEL") or os.uname().release
SCENARIOS = sorted(p for p in (HERE / "scenarios").glob("*.py"))


def platform_of(path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return getattr(mod, "PLATFORM", {})


@pytest.mark.parametrize("scenario", SCENARIOS, ids=[p.stem for p in SCENARIOS])
def test_scenario(scenario):
    if not shutil.which("vng"):
        pytest.skip("virtme-ng (vng) not installed")
    platform = platform_of(scenario)
    if platform.get("asan") and not (BUILD / "intel_lpmd-asan").exists():
        pytest.skip("no ASan build of lpmd (tests/vm/run.sh builds it)")
    out = OUT / scenario.stem
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    env = {"LPMD_REPO": str(REPO), "LPMD_OUT": str(out), "LPMD_BUILD": str(BUILD)}
    if os.environ.get("LPMD_BIN"):
        env["LPMD_BIN"] = os.environ["LPMD_BIN"]
    cmd = " ".join(f"{k}={v}" for k, v in env.items())
    cmd = f"env {cmd} python3 -I {HERE / 'lib/guest.py'} {scenario}"
    vng = ["vng", "-r", KERNEL, "--cpus", str(platform.get("cpus", 8)),
           "--memory", platform.get("memory", "1G"), "--overlay-rwdir", "/etc",
           "--rwdir", str(out), "--exec", cmd]
    timeout = platform.get("timeout", 180)
    with open(out / "vm.log", "w") as log:
        try:
            subprocess.run(vng, stdin=subprocess.DEVNULL, stdout=log,
                           stderr=subprocess.STDOUT, timeout=timeout, cwd=REPO)
        except subprocess.TimeoutExpired:
            pytest.fail(f"VM did not finish in {timeout} s, see {out}/vm.log")
    result_file = out / "result.json"
    if not result_file.exists():
        pytest.fail(f"no result from the VM, see {out}/vm.log")
    result = json.loads(result_file.read_text())
    bug = platform.get("known_bug")
    if bug:
        if result["status"] == "pass":
            pytest.fail(f"known bug no longer reproduces, remove known_bug: {bug}")
        pytest.xfail(bug)
    assert result["status"] == "pass", \
        f"{result['error']}\n(results in {out})"
