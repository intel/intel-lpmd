# Testing intel_lpmd

This is the guide to testing lpmd: what to run, how to set it up, what
each test checks, and how to add tests.

## Quick start

    ./autogen.sh prefix=/ && make -j$(nproc)    # once
    tests/run_all.sh                             # ~6 min, no root needed

It builds what it needs, then runs the unit tests, a short run of each
fuzzer and the VM scenarios, and ends with one line per layer:

    unit: PASS
    fuzz: PASS
    vm: PASS

Install the packages under [Packages](#packages) first.

`run_all.sh` does not run the hardware smoke test: that needs root and a
real machine, and changes the machine's real settings while it runs. Run
it separately, on the machine you want to check, with the lpmd service
stopped:

    sudo systemctl stop intel_lpmd
    sudo tests/hw/hw_smoke.py --seconds 120 --load 30 --process-cpuset
    sudo systemctl start intel_lpmd

## What to run for a change

| You changed | Run |
|---|---|
| anything, before sending a patch | `tests/run_all.sh` |
| per-process placement (`src/process_cpuset.c`, `src/lpmd_process_cpuset.c`, `src/lpmd_class_resolver.c`) | `python3 -m pytest tests/unit`, then `tests/vm/run.sh` |
| focus handling, the focus helper | `tests/vm/run.sh -k "focus or helper"`, `python3 -m pytest tests/unit -k focus` |
| an XML parser (`src/lpmd_config.c`, process_cpuset or slice config) | `tests/fuzz/run.sh <target>` for a few minutes, then `tests/vm/run.sh -k shipped` |
| a shipped config in `data/` | `tests/vm/run.sh -k "shipped or placement"` |
| the D-Bus interface (`src/lpmd_dbus_server.c`, the interface XML) | `tests/vm/run.sh -k "dbus or pid_class"` |
| CPU detection (`src/lpmd_cpu.c`) | `tests/vm/run.sh -k "startup or shipped"` |
| IRQ handling (`src/lpmd_irq.c`, `src/lpmd_socket.c`) | `tests/vm/run.sh -k irqbalance`, then the hardware smoke test |
| anything only a real machine shows (EPP, intel_pstate, cgroups under systemd, IRQs, the slider) | `sudo tests/hw/hw_smoke.py` on that machine |

## Layers

| Layer | Directory | Needs | What it covers |
|---|---|---|---|
| Unit tests | `unit/` | gcc, pytest, PyGObject | the placement library on a child process of its own, built with ASan and UBSan: unset classes, focus before bind, release after the helper handshake, `<Unit>` and cgroup matching; the KDE focus helper against private D-Bus daemons |
| Fuzzing | `fuzz/` | clang | libFuzzer with ASan and UBSan on the platform config parser, the process_cpuset parser (system file and user overlay) and the slice parser |
| VM scenarios | `vm/` | KVM, virtme-ng | the real lpmd binary in a VM on a faked hybrid CPU: placement and restore, rebinding, focus, the helper handshake, GET-PID-CLASSIFICATION, every shipped config, a slow irqbalance, random D-Bus calls to an ASan build |
| Hardware smoke | `hw/` | root, a real machine | the real lpmd binary on the real machine for a minute or two, then a check that every setting it can change is back |
| Manual | `manual/` | root, a real machine | older hand-run tests and measurements, see [Manual tests](#manual-tests) |

## Directory layout

    tests/
      README.md        this guide
      run_all.sh       runs the unit, fuzz and VM layers
      report.py        writes a report from run_all.sh --report
      unit/            C unit tests (class_unset, unit_match), focus helper
                       test, test_unit.py (pytest driver)
      fuzz/            libFuzzer targets (config, process, slice), run.sh,
                       xml.dict
      vm/              run.sh, test_vm.py, scenarios/, lib/ (guest.py,
                       fake_cpuid.c, testproc.c, fake_irqbalance.py,
                       platforms.py)
      hw/              hw_smoke.py, for real machines
      manual/          lpm_test_interface.sh, lpe-confinement/, results/

## Packages

Tested on Fedora 44. The Ubuntu and Arch Linux / CachyOS names are those
of the same packages in their repositories.

### Fedora

    sudo dnf install automake autoconf-archive gcc glib2-devel libxml2-devel \
        gtk-doc upower-devel libnl3-devel systemd-devel \
        python3-pytest python3-gobject dbus-daemon libasan libubsan \
        clang compiler-rt llvm virtme-ng qemu-system-x86-core

### Ubuntu

    sudo apt-get install autoconf autoconf-archive automake gcc \
        gtk-doc-tools libglib2.0-dev libxml2-dev libupower-glib-dev \
        libnl-3-dev libnl-genl-3-dev libsystemd-dev \
        python3-pytest python3-gi dbus-daemon \
        clang libclang-rt-dev llvm virtme-ng qemu-system-x86

On Ubuntu the kernel image is readable only by root, and virtme-ng has to
read it: `sudo chmod 0644 /boot/vmlinuz-$(uname -r)`. If your release has
no `virtme-ng` package, `pipx install virtme-ng`.

### Arch Linux and CachyOS

    sudo pacman -S --needed base-devel autoconf-archive glib2 libxml2 \
        gtk-doc upower libnl systemd-libs \
        python-pytest python-gobject dbus \
        clang compiler-rt llvm virtme-ng qemu-system-x86

### What each layer needs

| Layer | Needs |
|---|---|
| Building lpmd (all layers) | the build packages above |
| Unit tests | `pytest`, PyGObject, `dbus-daemon`, the gcc sanitizer runtimes |
| Fuzzing | `clang` with libFuzzer (`compiler-rt` / `libclang-rt-dev`), `llvm` for `llvm-symbolizer` |
| VM scenarios | `virtme-ng`, `qemu-system-x86` with KVM, `pytest`, PyGObject, `dbus-daemon`; read access to the running kernel's image |
| Hardware smoke | Python 3, root |

### Kernel and KVM

- The VM layer boots the running kernel (`/boot/vmlinuz-$(uname -r)`), or
  the installed kernel named by `LPMD_VM_KERNEL=<release>`. No kernel
  module and no headers are needed.
- `/dev/kvm` must be readable and writable by you. Desktop sessions usually
  get an ACL on it; otherwise `sudo usermod -aG kvm $USER` and log in again.
- The fake CPU needs CPUID faulting (`cpuid_fault` in `/proc/cpuinfo`):
  Intel CPUs have had it since Ivy Bridge, and KVM gives it to its guests.
- No root is needed for the unit, fuzz and VM layers. Inside the VM the
  scenarios run as root, but `/etc` is a throw-away overlay and the VM has
  its own `/run` and cgroup tree; nothing on the host changes.

## Configuring the tree

All layers use the lpmd built in this tree. The VM scenarios need it
configured with `prefix=/`, as they write the configuration to
`/etc/intel_lpmd` in the VM:

    ./autogen.sh prefix=/
    make -j$(nproc)

`run_all.sh` and `vm/run.sh` run `make` again themselves.

## Running

Everything except the hardware test:

    tests/run_all.sh
    tests/run_all.sh --fuzz-seconds 600 --skip-vm
    tests/run_all.sh --report DIR          also write DIR/report.md

One layer at a time:

| Layer | Command | Time |
|---|---|---|
| Unit tests | `python3 -m pytest tests/unit` | ~10 s |
| Fuzzing | `tests/fuzz/run.sh` (`FUZZ_SECONDS=3600` for longer, `tests/fuzz/run.sh slice` for one target) | 60 s per target |
| VM scenarios | `tests/vm/run.sh` | ~5 min |
| One VM scenario | `tests/vm/run.sh -k focus_before` | 15-80 s |
| D-Bus fuzzing | `tests/vm/run.sh -k dbus_fuzz` (`LPMD_DBUS_FUZZ_SEED=N LPMD_DBUS_FUZZ_CALLS=N` for others) | ~30 s |
| Hardware smoke | `sudo tests/hw/hw_smoke.py --seconds 120 --load 30` | as given |

Other options:

- `LPMD_BIN=/path/to/intel_lpmd tests/vm/run.sh` runs the scenarios on
  another build, e.g. to check that a new scenario fails without a fix.
- `LPMD_TEST_OUT=DIR` puts every layer's results under `DIR` instead of
  `~/.cache/intel-lpmd-test`.
- `LPMD_TEST_NO_SANITIZE=1 python3 -m pytest tests/unit` builds the C unit
  tests without the sanitizers.
- A fuzzer finding is replayed with
  `~/.cache/intel-lpmd-test/fuzz/build/fuzz_<target> <file>`, with
  `LPMD_FUZZ_LOG=1` to see lpmd's messages.

## Results

| Layer | Where (under `$LPMD_TEST_OUT`, default `~/.cache/intel-lpmd-test`) |
|---|---|
| Unit tests | pytest output |
| Fuzzing | `fuzz/<target>/`: `corpus/`, `crashes/`, `fuzz.log` |
| VM scenarios | `vm/<scenario>/`: `result.json` (status, every check), `lpmd.log`, `vm.log`, `dbus_calls.log` for the D-Bus fuzzer |
| Hardware smoke | `hw/<time>/`: `report.json`, `lpmd.log`, `diff.txt` (what was not restored) |

## Test report

    tests/run_all.sh --report DIR [--hw-report .../hw/<time>/report.json]

writes `DIR/report.md` to attach to a pull request or release: the CPU,
kernel and distribution, the lpmd branch and commit (marked if there are
uncommitted changes), a line per layer, every unit test and VM scenario
with its result and time, the fuzz targets' numbers, and each hardware
smoke test run given. It names no machine. `tests/report.py DIR [--hw ...]`
writes it again from the kept results.

## What the tests check

### Unit tests (`unit/`)

| Test | Checks |
|---|---|
| `class_unset` | a class `<ClassDefaults>` does not set is not bound; a class that becomes unset releases its PIDs; focus with user_interactive unset lifts the class mask; a focus report before the PID is bound is applied when it is bound, also after `release_all()` (4992103); a PID the helper handshake re-placed is still restored on release (0a01ddc) |
| `unit_match` | `<Unit>` matching against systemd unit names and cgroup paths |
| `focus_helper` | the KDE helper registers, follows KWin and lpmd restarts, retries a rate-limited or denied registration, on private D-Bus daemons |
| `shipped_configs_installed` | every `data/intel_lpmd_config_F*_M*.xml` is in the install lists of `data/Makefile.am` and `Makefile.simple` |

The C tests are built with ASan and UBSan; a sanitizer report fails them.

### Fuzzing (`fuzz/`)

Each target links every daemon source except `lpmd_main.c`, built with
ASan and UBSan, and stops at the first sanitizer error or crash.

| Target | What it runs | Seeds |
|---|---|---|
| `config` | `lpmd_get_config()` and `exclude_incompatible_configs()` on each input as a platform config | `data/intel_lpmd_config*.xml` |
| `process` | the input as `process_cpuset.xml`, or as `process_cpuset_user.xml` over the shipped file (first byte), then every class and some names looked up | `data/process_cpuset*.xml` |
| `slice` | the input as `slice.xml`, then every entry's CPU list resolved | `data/slice.xml` |

`xml.dict` has every element name in `data/`, plus values the parsers
handle specially.

### VM scenarios (`vm/scenarios/`)

Each scenario boots a VM with 8 CPUs and runs the lpmd binary from this
tree on a faked CPU, by default a Lunar Lake shape (P-cores 0-1, E-cores
2-5, LP E-cores 6-7). Most use class defaults that put every class on
different CPUs (`lib/platforms.py`), so a wrong class shows as a wrong
mask.

| Area | Scenario | Checks |
|---|---|---|
| Start-up | `startup_topology` | the faked topology is detected, lpmd answers on D-Bus and exits 0 |
| | `shipped_configs` | every `data/intel_lpmd_config_F*_M*.xml`, on a CPU of its family and model: the file is picked, read, the core groups found, ON/AUTO/OFF work, exit 0, no unexpected error; a CPU with no file of its own gets `intel_lpmd_config.xml`. Family 18 (Nova Lake) needs the extended family |
| | `pm_profile` | on a hybrid CPU with no config of its own (Raptor Lake S, Arrow Lake S), the generic config runs for an ACPI PM profile of desktop (1), mobile (2) or tablet (8), and lpmd exits 2 for 0, 3 and 4; a CPU with its own config skips the check (09982c5) |
| Placement | `placement_restore` | each class on its CPUs, a system service placed, a login-session process left alone; OFF and lpmd's exit restore every mask |
| | `class_unset` | a class without `<ClassDefaults>` is left alone, the others placed |
| | `rebind_exec_rename_add` | a launcher that execs the real app in the same PID, an app that renames itself, ADD-PROCESS for a running process are placed again; the ADD-PROCESS entry survives a restart (907f0dd) |
| Focus | `focus_promote_demote` | SET-FOCUS promotes the process and its children, moving or clearing focus demotes them |
| | `focus_before_bind` | a focus report before the PID is bound is applied once it is; OFF and exit restore the focused process; a cleared report is not replayed (4992103) |
| | `helper_handshake_release` | the helper registering, withdrawing and exiting moves user_initiated between its CPUs and user_interactive's; OFF restores it in every case (0a01ddc) |
| D-Bus | `pid_classification` | GET-PID-CLASSIFICATION: bound, focused, login-session and OFF reports, missing PID, bad argument (54ad7f4) |
| | `dbus_fuzz` | 3000 random calls (fixed seed) to every method except Terminate, method list and argument types from `src/intel_lpmd_dbus_interface.xml`, with mode changes as often as lpmd's 2 s limit allows; lpmd (ASan + UBSan build) must answer every call, keep running, report no sanitizer error or leak and exit 0. Calls in `dbus_calls.log` |
| IRQs | `irqbalance_slow` | with an irqbalance that takes seconds per ban list, the core thread still answers at once, and the ban list is cleared on exit (b6c8f1b) |

What the VM does not have is left to the hardware smoke test:
intel_pstate and EPP, HFI, WLT, systemd (so `<Mode>` 1, slice placement
and `<Unit>` matching against running units), and a desktop session.

### Hardware smoke test (`hw/hw_smoke.py`)

On the real machine, with the installed configuration: lpmd starts, stays
up and answers through ON, AUTO, PROCESS-PRECONFIG and OFF (optionally
under full CPU load), and exits 0 on SIGTERM. Then everything it can change
must be back as it was: per CPU EPP, EPB, scaling_min/max_freq and online
state, intel_pstate's status and perf limits, every cgroup's
`cpuset.cpus`, IRQ affinity (unless irqbalance runs), the workload hint
settings, the platform profile, the SoC slider, ITMT and GT/IA bias. Every
PID lpmd moved (lpmd logs each one) that still runs must have its old
affinity.

Options: `--seconds N` (default 60), `--load N` (N seconds of full load
in the middle), `--process-cpuset` (run on a copy of the platform config
with `<UseProcessCPUSet>` 1; the installed file is not changed),
`--lpmd PATH`, `--loglevel`.

## Writing tests

- VM scenario: a file in `vm/scenarios/` with a `PLATFORM` dict and a
  `run(g)` function:

  ```python
  from platforms import placement

  PLATFORM = placement(process_cpuset_user=[
      {"Name": "lpmdbg", "Classification": "background"},
  ])

  def run(g):
      pid = g.spawn("lpmdbg")              # a user app called lpmdbg
      g.control("PROCESS-PRECONFIG")
      g.check_affinity(pid, "ActiveLcores", "placed as background")
  ```

  `PLATFORM` keys: `topology` (`"family=6 model=189 P=0-1 E=2-5 L=6-7"`),
  `config` (tags to set in the model's config file), `class_defaults`
  (`{"Background": "ActiveLcores"}`, `None` removes a class),
  `process_cpuset_user` (entries for `process_cpuset_user.xml`),
  `lpmd_args`, `autostart` (default true), `asan` (run the ASan build),
  `cpus`, `memory`, `timeout`, `known_bug`.

  `g` (`vm/lib/guest.py`) has `spawn(name, where)` (`where`: `app`,
  `background`, `session`, `system`), `rename`, `kill`, `affinity`,
  `control` (intel_lpmd_control, waits out lpmd's rate limit), `describe`
  (GET-PID-CLASSIFICATION), `dbus` (a direct call on a connection that
  stays open, as a focus helper's does), `helper_disconnect`,
  `start_lpmd`, `stop_lpmd`, `set_topology`, `set_config`,
  `set_class_default`, `log`, `wait_log`, `wait_until`, `check`,
  `expect` (a check that does not stop the scenario) and
  `check_affinity`. Wait on conditions with a timeout rather than sleeping.

- Unit test: a C file in `unit/` with its build script, added to
  `unit/test_unit.py`.
- When a test covers a bug fix, check that it fails without the fix:
  build the unfixed tree in a `git worktree` and run the scenario with
  `LPMD_BIN`.

## Known bugs

A scenario for an lpmd bug that is not fixed yet sets `"known_bug":
"reason"` in `PLATFORM`. It then shows as XFAIL, and fails once the bug is
fixed, so the marker goes away with the fix.

## Manual tests

Older tests and measurements, run by hand as root on a real machine:

| Path | What |
|---|---|
| `manual/lpm_test_interface.sh` | drives lpmd's modes over D-Bus |
| `manual/lpe-confinement/` | LP E-core confinement demos and harnesses |
| `manual/results/` | the confinement measurements |

## Troubleshooting

| Symptom | Cause |
|---|---|
| `configure the tree with prefix=/` | the VM layer writes `/etc/intel_lpmd`; run `./autogen.sh prefix=/` |
| `VM did not finish`, nothing in `vm.log` | with some qemu and virtme-ng versions a guest with more than 1 GB hangs at boot; scenarios use 1 GB |
| `fake_cpuid: no CPUID faulting on this CPU` (exit 77) | the CPU or hypervisor has no CPUID faulting |
| `Could not access KVM kernel module` | `/dev/kvm` permissions |
| a VM scenario fails with "no result from the VM" | see `vm.log` in its result directory |
| `rate limited: too many privileged requests` | lpmd takes one mode change per 2 s; `g.control` waits it out, direct `g.dbus` calls do not |
