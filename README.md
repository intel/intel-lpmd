# Intel Low Power Mode Daemon

Intel Low Power Mode Daemon (lpmd) is a Linux daemon designed to optimize active
idle power. It selects the most power-efficient CPUs based on a configuration
file or CPU topology. Depending on system utilization and other hints, it puts
the system into Low Power Mode by activating the power-efficient CPUs and
disabling the rest, and restores the system from Low Power Mode by activating
all CPUs.

## Before You Start

**Please note** that the installed configuration files serve as templates of
best practices for specific platform models and disable lpmd by default.

## Dynamic CPU Selection and Power Settings

By default, some global power settings are enabled even if `intel_lpmd` is not active.
However, dynamic CPU selection is not enabled by default; the reason being some
benchmarks only use CPUs which are present when started, which may be restricted to a
smaller cgroup cpuset.

To drive dynamic CPU selection and power settings, there are two options:

### Option 1: Enable Permanently (Configuration File)

Configure the desired mode in the XML configuration file. For example, to configure behavior in **Balanced** mode, set `<BalancedDef>`:

```xml
<!--
    Default behavior when Balanced power setting is used:
    -1: Force off (never enter Low Power Mode)
     1: Force on (always stay in Low Power Mode)
     0: Auto (opportunistic Low Power Mode enter/exit)
     2: Process-CPU affinity based Low Power Mode enter/exit
-->
<BalancedDef>0</BalancedDef>

Refer to the man pages for command line arguments and XML configurations:

```sh
man intel_lpmd
man intel_lpmd_control
man intel_lpmd_config.xml
```

## Kernel Requirements

intel_lpmd supports desktop, mobile, and tablet systems. By default, when no
platform-specific or explicitly specified configuration file is found, the
daemon requires an Intel hybrid CPU with CPUID leaf `0x1a` and an ACPI
`/sys/firmware/acpi/pm_profile` value of 1 (desktop), 2 (mobile), or 8 (tablet).
Models outside the optimized platform list can fall back to the generic config.
An existing platform-specific or explicitly specified configuration file, or
the `--ignore-platform-check` option, skips these platform checks; the Intel
CPU vendor check still applies.

The rest depends on the features a configuration uses. Two of them stop the
daemon at startup when the kernel lacks them: confining CPUs (`Mode` 0 or 1)
without cpusets, and `HfiLpmEnable` without HFI support. The log says which.

| Feature | Kernel configuration |
|---|---|
| EPP, `min_perf_pct` / `max_perf_pct` | `CONFIG_X86_INTEL_PSTATE` |
| Confining CPUs (`Mode` 0 and 1) | cgroup v2 with `CONFIG_CPUSETS`. `Mode` 0 sets `AllowedCPUs=` on the systemd slices; `Mode` 1 uses cpuset partitions (`cpuset.cpus.exclusive`, Linux 6.7 or later) |
| HFI hints (`HfiLpmEnable`, `<ActiveCPUs>HFI</ActiveCPUs>`) | `CONFIG_INTEL_HFI_THERMAL`, `CONFIG_THERMAL_NETLINK` |
| Workload type hint, SoC power slider | `CONFIG_INT340X_THERMAL` (the processor thermal device driver; its workload hint and SoC slider parts are built with it) |
| WLT proxy (`WLTProxyEnable`) | `CONFIG_PERF_EVENTS` (the `msr` PMU's APERF, MPERF and PPERF events) |
| GPU load (`*GFXLoadThres`) | the `xe` (`CONFIG_DRM_XE`) or `i915` (`CONFIG_DRM_I915`) driver; without them, an MSR fallback that needs `CONFIG_X86_MSR` |
| Per-process placement (`UseProcessCPUSet`) | `CONFIG_CONNECTOR`, `CONFIG_PROC_EVENTS`; Linux 6.6 or later to filter the process events to exec and comm |
| Platform profile | `CONFIG_ACPI_PLATFORM_PROFILE` |
| ITMT switching (`ITMTState`) | `CONFIG_SCHED_MC_PRIO` |
| Configs selected by TDP | `CONFIG_INTEL_RAPL` (powercap) |

Run `intel_lpmd --loglevel=info` (or `debug`) to see what was found at
startup.

## Install Dependencies

### Fedora

```sh
dnf install automake autoconf-archive gcc glib2-devel libxml2-devel libnl3-devel systemd-devel gtk-doc upower-devel
```

### Ubuntu

```sh
sudo apt install autoconf autoconf-archive gcc libglib2.0-dev libdbus-1-dev libxml2-dev libnl-3-dev libnl-genl-3-dev libsystemd-dev gtk-doc-tools libupower-glib-dev
```

On Ubuntu desktop builds, if `pkg-config --modversion systemd` fails, install `systemd-dev` for automatic service-directory detection.
Alternatively, configure with `--with-systemdsystemunitdir=/usr/lib/systemd/system` to install the systemd service.

### OpenSUSE

```sh
zypper in automake gcc
```

## Build and Install

```sh
./autogen.sh
make
sudo make install
```

The generated artifacts are copied to respective directories under `/usr/local`.
If a custom install path is preferred other than system default,  make sure
`--localstatedir` and `--sysconfdir` are set to the right path that the system
can understand. If installed via RPM then artifacts would be under `/usr`.

Example command for installation using prefix under `/opt/lpmd_install` dir with
`--localstatedir` and `--sysconfdir` set to system default

```sh
./autogen.sh prefix=/opt/lpmd_install --localstatedir=/var --sysconfdir=/etc
```

## Run

### Start Service

```sh
sudo systemctl start intel_lpmd.service
```

### KDE Plasma focus tracking

Focus tracking is off by default. Install the daemon and its matching
D-Bus policy, set both options in the active configuration, then restart
`intel_lpmd.service`.

```xml
<UseProcessCPUSet>1</UseProcessCPUSet>
<AllowUserFocusHelper>1</AllowUserFocusHelper>
```

An active local Wayland or X11 user can then promote their own processes
to `UserInteractive`. Review the class's tuning in `<ClassDefaults>`
before enabling this option (see `intel_lpmd_config.xml(5)`). The F6_M204
and F6_M189 configs define separate CPU sets for `UserInteractive` and
`UserInitiated`. Other models need class defaults to see a CPU split.

Both builds install the KDE autostart entry in `$(sysconfdir)/xdg/autostart`.
For the usual `/etc/xdg/autostart` path, configure with `--sysconfdir=/etc`
or pass `sysconfdir=/etc` to `make -f Makefile.simple`. You can override
`autostartdir` separately at install time.

The helper starts at Plasma login and reconnects when KWin or intel_lpmd
restarts. If it isn't running yet, run `intel_lpmd_focus_helper -v` as your
desktop user to see D-Bus replies. To check placement after switching
windows, request the process lists and read them in the daemon log.

```sh
sudo intel_lpmd_control LIST-BOUND
sudo intel_lpmd_control LIST-UNBOUND-USER
sudo journalctl -u intel_lpmd.service --since '1 minute ago'
```

### Get Status

```sh
sudo systemctl status intel_lpmd.service
```

### Stop Service

```sh
sudo systemctl stop intel_lpmd.service
```

### Terminate using DBUS Interface

```sh
sudo tests/manual/lpm_test_interface.sh 1
```

## Regression Tests

`tests/run_all.sh` runs the unit tests, the fuzzers and the VM scenarios
(no root needed, about 6 minutes); `sudo tests/hw/hw_smoke.py` checks lpmd
on a real machine. See [tests/README.md](tests/README.md) for what to run
for a change, the packages each layer needs, and how to add a test.

## Testing Installation from Source

After building, run `python3 tests/unit/focus_helper.py` to test the helper
on private buses with simulated KWin and intel_lpmd services. This
requires PyGObject and dbus-daemon. For Makefile.simple, pass
`./intel_lpmd_focus_helper` as the script's argument.

Launch `lpmd` in no-daemon mode:
```sh
./intel_lpmd --no-daemon --dbus-enable --loglevel=debug
```

Start `lpmd` using:
```sh
sudo sh tests/manual/lpm_test_interface.sh 4
```

Run a workload and monitor `lpmd` to ensure it puts the system in the
appropriate state based on the load.

## Releases

### Release 0.1.2
- Per-process placement is reworked: lpmd now sets a process' CPU
affinity in place, inside the cgroup it already runs in, and no longer
moves processes into transient systemd scope units. A process is checked
again when it execs, renames itself or is added at runtime (an
ADD-PROCESS entry is kept across restarts), and affinity inherited across
fork is handled. A class gets the CPUs its `<ClassDefaults>` asks for, not
their intersection with the cgroup; a class that `<ClassDefaults>` does
not set is left alone; and the class to core mapping is set only in the
platform config. A class' tuning is released once its last process is
gone. The periodic rescan is configurable with
`<ProcessCpusetRescanInterval>` (0: event-driven only), and handling
process events costs less.
- `<Process>` entries can match the systemd unit name and the cgroup path,
not only the 15-character process name; 112 of the 275 shipped entries
now do.
- Add a slice and unit keyed cpuset policy (`slice.xml`,
`<UseSliceCpuset>`), applied with AllowedCPUs= on the unit without moving
any task, also in PROCESS-PRECONFIG, and optionally used to classify the
tasks of a slice (`<UseSliceClassification>`).
- Focus: `<AllowUserFocusHelper>` (off by default) lets the user of a
local graphical session report the focused window, rate limited. A focus
report for a process that is not placed yet is applied once it is. The
KDE focus helper starts with Plasma, recovers after KWin and lpmd
restarts, and retries a throttled registration with the latest window.
- Add GET-PID-CLASSIFICATION to intel_lpmd_control, to show how lpmd
classifies and places a running process. Per-process and slice D-Bus
requests run on the core thread.
- lpmd now also runs on desktops (ACPI PM profile 1). A hybrid desktop
with no platform config of its own uses the generic config, which stays
in OFF and sets the SoC slider default; while it runs, intel_pstate is in
active mode.
- Nova Lake: the CPU family is decoded as the kernel does, so the Nova
Lake config is found, and it is now installed. It stays in OFF in every
power profile and only sets the SoC slider default (balance 1, offset 0).
- Panther Lake: apps that are not focused stay off the P-cores while a
focus helper runs. Lunar Lake: add `<ClassDefaults>`.
- State settings (EPP, EPB, min/max performance, slider) are re-applied
on mode requests and power source changes, including a switch between
two power profiles that both map to AUTO, and no longer on every request
to the core thread. When applying the slider, the platform profile is
left to power-profiles-daemon.
- irqbalance commands are sent from their own thread, so a slow
irqbalance no longer stalls the daemon, and the irqbalance socket is
closed on error paths.
- Fix a read past the end of a CPU mask on systems with up to 32 CPUs, a
D-Bus introspection data leak, and computing graphics utilization on
compilers without `__int128`.
- Add regression tests under `tests/`: unit tests, fuzzing of the config
parsers, VM scenarios on a faked hybrid CPU, and a hardware smoke test.
See [tests/README.md](tests/README.md).
- Document per-process placement and the slice cpuset policy.

Per-process placement, the slice cpuset policy and the user focus helper
are off in every shipped config. Shipped configs start in OFF, except
Wildcat Lake, which starts in AUTO. The known issues listed for 0.1.1
still apply.

### Release 0.1.1
- Add per-process CPU affinity: processes are classified (user
interactive, user initiated, utility, background, realtime, game and
custom profiles) and kept on a chosen set of CPUs, in a new
PROCESS-PRECONFIG mode and in AUTO, with shipped process classification
config files and a user overlay. This feature is currently in beta and
actively evolving based on user feedback.
- Add a desktop focus helper for KDE based distributions, for the
foreground application.
- Add per-class and per-state tuning: uclamp min/max, min/max
performance percentage per core type, Intel P-State mode, graphics IA bias
and SoC power slider.
- Allow HFI to provide the CPUs of a config state, together with other
hint sources, and add an HFI timeout so that short LP hints are not acted
on.
- Workload type hint: add polling, state masks, a notification delay and
selection by the long-term workload class (`WLTLongTermClass`).
- Utilization: apply hysteresis to the state in use, scale every load
threshold and hysteresis from percent, and measure graphics load from GT
idle residency or the MSR.
- Add or update platform configs for Arrow Lake, Arrow Lake-H, Lunar Lake
(using HFI), Panther Lake, Wildcat Lake and Nova Lake, and fall back to a
platform-agnostic config on unknown platforms. Shipped configs start in
OFF, except Wildcat Lake, which starts in AUTO.
- Add `<Mode>-1</Mode>` to disable all cpuset changes, and only undo the
cpuset changes this daemon made.
- Restore what lpmd changed: min_perf_pct and the slider when leaving
AUTO; the EPP and EPB in effect before a state changed them, also after an
unclean exit; IRQ affinity on every cycle and at exit; and every CPU of
the systemd slices before their AllowedCPUs= is put back.
- Fix a crash when a class override ended, and other fixes found with
Coverity and by building with `-Werror` on GCC 16.
- D-Bus: restrict privileged calls to root with a cooldown, add a
GetState method, and extend intel_lpmd_control with process
classification and cpuset commands.
- Document the kernel requirements in this README, and add LP E-core
confinement test harnesses and measurements under `tests/`.

Known issue: with `<Mode>0</Mode>` (the Arrow Lake-H and Wildcat Lake
configs), if intel_lpmd is killed or crashes while a state restricts the
CPUs, the restarted daemon finds the CPUs outside that restriction
unavailable. It keeps the systemd slices restricted and, on a config that
sets EPP/EPB, leaves them changed on those CPUs, until reboot. To recover
without a reboot, clear the slices before starting it again:
`systemctl set-property --runtime system.slice AllowedCPUs=`, and the same
for `user.slice` and `machine.slice`.

Known issue, in any mode: if intel_lpmd is killed or crashes while a
state or a class override has raised `min_perf_pct`, the restarted daemon
takes the raised value as the original and keeps it. Write the value you
want to `/sys/devices/system/cpu/intel_pstate/min_perf_pct` with
intel_lpmd stopped.

Note on per-process placement in 0.1.1 (`<UseProcessCPUSet>1</UseProcessCPUSet>`,
off in every shipped config): this release moves each matched process into
a transient systemd scope unit (`proc_cpuset_<name>_<pid>.scope`) to apply
its CPUs. The measurements under `tests/manual/results/` were made with the
implementation that replaces it in 0.1.2, which sets the CPU affinity
of a process in place, inside the cgroup it already runs in, and matches
systemd units through `slice.xml`. Keep `UseProcessCPUSet` at 0 on 0.1.1
unless you are testing the feature.

### Release 0.1.0
- Add support for Panther Lake

### Release 0.0.9

- Fix lpmd from processing HFI/WLT updates when it is not in auto mode.
- Improve README and other documents.
- Add support for graphics utilization detection.
- Add support for config states based on both WLT and graphics utilization.
- Introduce LunarLake platform specific config file.
- Minor fixes and cleanups.

### Release 0.0.8

- Introduce workload type proxy support.
- Add support for model/sku specific config file.
- Add detection for AC/DC status.
- Honor power profile daemon default EPP when restoring.
- Introduce MeteorLake-P platform specific config file.
- Minor fixes and cleanups.

### Release 0.0.7

- Change lpmd description from "Low Power Mode Daemon" to "Energy Optimizer (lpmd)" because it covers more scenarios.
- Fix invalid cgroup setting during probe, in case lpmd doesn't quit smoothly and cleanups are not done properly in the previous run.
- Introduce a new parameter `--ignore-platform-check`.
- Provide more detailed information when lpmd fails to probe on an unvalidated platform.
- Various fixes for array bound check, potential memory leak, etc.
- Autotool improvements.

### Release 0.0.6

- Remove automake and autoconf improvements due to a regression.
- Deprecate the dbus-glib dependency.

### Release 0.0.5

- Fix compiling errors with `-Wall`.
- Remove unintended default config file change to keep it unchanged since v0.0.3.

### Release 0.0.4

- Enhance HFI monitor to handle back-to-back HFI LPM hints.
- Enhance HFI monitor to handle HFI hints for banned CPUs.
- Introduce support for multiple Low Power states.
- Introduce support for workload type hint.
- Allow change EPP during Low Power modes transition.
- Minor fixes and cleanups.

### Release 0.0.3

- Convert from glib-dbus to GDBus.
- Add handling for CPU hotplug.
- Use strict CPU model check to allow intel_lpmd to run on validated platforms only, including ADL/RPL/MTL for now.
- CPUID.7 Hybrid bit is set
- /sys/firmware/acpi/pm_profile returns 2 (mobile platform)
- Use `cpuid()` to detect Lcores instead of using cache sysfs.
- Enhance Ecore module detection.
- Fix pthread error handling, suggested by ColinIanKing.
- Werror fixes from aekoroglu.

### Release 0.0.2

- Various fixes and cleanups.

### Release 0.0.1

- Add initial lpmd support.

## Security

See Intel's [Security Center](https://www.intel.com/content/www/us/en/security-center/default.html) for information on how to report a potential security issue or vulnerability.

See also: [Security Policy](security.md)
