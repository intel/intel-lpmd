# Confining background work to LP E-cores with intel_lpmd on CachyOS (gamescope) and Ubuntu (GNOME): measurements

## Summary

intel_lpmd can classify processes and keep the ones classified as
`background` on the LP E-cores (LPE). We measured what that buys on three
Panther Lake systems: a laptop (machine A) and a handheld (machine B), both
running CachyOS with a gamescope session, and a laptop with the same CPU as A
running Ubuntu with GNOME (machine C). The background jobs were real ones: a
package build, a desktop file indexer, photo thumbnailing and a backup.

| Result | Machine A (laptop, gamescope) | Machine B (handheld, gamescope) | Machine C (laptop, GNOME) |
|---|---|---|---|
| Foreground x264 encode during a background kernel build | **1.83x faster** | **1.39x faster** | **2.9x faster** (upper bound) |
| Build progress during that encode | -50% | -15% | -43% |
| Backup job, package energy | **-7%** | **-6% to -7.5%** | **-43%** |
| Photo thumbnails, package energy | **-8%** | -1% to -3.5% | **-34%** |
| KDE file indexer (Baloo), package energy | -2% | -3% | not run |
| Heavy kernel build alone, package energy | **+30%** | **+54%** | +8% |
| Idle desktop, package power | no change | no change | no change |

The build rows use a build classified background. Machine B's build rows
are with thermald; its ranges for the light jobs cover the runs with and
without thermald. Machine C's figures come from one later run with the
current daemon; its encode gain is an upper bound, because C held about
15 W whenever the build ran across all cores (see "Power limits and
thermald").

What these numbers compare:

* **Energy is energy to complete the job.** Every job did a fixed amount of
  work, the same in both modes, and its package energy was measured from
  start to finish. The longer run time on the LP E-cores is included: the
  backup took 16% longer, drew 20% less power, and so used 7% less energy
  in total. Measured over the same time window instead, the off run would
  also pay for idling after it finished, and the saving would be larger.
* **Only CPU placement differs between the two modes.** The comparison is
  intel_lpmd off against PROCESS-PRECONFIG, in which intel_lpmd only binds
  processes to cores. It enters none of its low-power states and changes
  no other knob: the SoC slider and offset, EPP, `min_perf_pct` and
  `max_perf_pct`, turbo, the RAPL limits and the workload hint read the same
  in both modes on every machine. The class tuning overrides
  (`GameProfile*` classes) were not exercised. AUTO, which does use the
  low-power states, is measured separately below, and there the same
  per-process placement stays on: every AUTO number in this report is AUTO
  and per-process placement together, except in "AUTO without per-process
  placement", which measures AUTO alone.

What they show:

* **Foreground work gets faster when a background build runs behind it.**
  The build slows down meanwhile, which is the intended trade: the user's
  work comes first.
* **Light, mostly single-threaded background jobs cost less energy.** They
  take 11-43% longer, which nobody waits on for a background job. Backup is
  the clearest case on every machine.
* **How much they save depends on whether the package can idle.** The
  gamescope session keeps the display pipeline and GPU busy, so machines A
  and B never reached package idle and paid 2.6-4.3 W just to stay up.
  Machine C idles at about 0.35 W, so the P-cores and E-cores really sleep
  while the work runs on the LP E-cores: -34% to -43% on the light jobs,
  against -1% to -8% on A and B.
* **A heavy parallel build classified background costs more energy when it
  has the machine to itself,** on A and B: on the LPE cores it took
  3.3-4.2x longer, and the extra run time, each second paying the idle
  baseline again, outweighs the more efficient cores. On C, with almost no
  baseline to pay, the same build cost only 8% more.
* **An idle desktop draws the same power either way.**

**Which builds are background.** The stock process list classifies the
daemons and timers that update the system on their own as background, and
leaves the package tools a user runs by hand (`makepkg`, `pacman`, `apt`,
`dnf`, `zypper` and similar) unclassified: a user who types `makepkg` is
waiting for it. The same kernel build, started both ways, in one run with
every mode on each machine:

| Kernel build | Machine | Foreground encode during the build | Build alone: time | Build alone: energy |
|---|---|---|---|---|
| Started by the user (plain `makepkg`, unclassified) | A | no change (1.00x) | no change | no change |
| | B | no change (0.99x) | no change | no change |
| | C | no change (0.98x, within thermal spread) | within thermal spread | within thermal spread |
| Started inside a background-classified service | A | **1.84x faster** | 4.1x slower | **+46%** |
| | B | **1.37x faster** | 3.5x slower | **+52%** |
| | C | **2.9x faster** (upper bound) | 4.1x slower | +8% |

A build the user starts runs as it would without intel_lpmd. The build
results above therefore describe background work the system starts, such as
an automatic update rebuilding modules, not a build the user is waiting on.
See "Builds started by the user and by the system" below. These figures come
from a later session than the table above, in which machine A drew more at
idle (5.2 W against 4.3 W), which raises its cost for a build alone.

**AUTO trades speed for energy across the board on gamescope, and adds
nothing on GNOME.** AUTO here means AUTO with the per-process placement
still on (`UseProcessCPUSet` 1), so on top of placing processes intel_lpmd
also moves the whole system between low-power states. With gamescope always keeping the GPU busy, A and B sat in
a GPU-busy state that keeps everything off the P-cores whatever the CPU
load: background jobs then saved more energy than in PROCESS-PRECONFIG, but
the user's own heavy work slowed (a build alone took about 19% longer, and
on B a foreground encode beside a build 15% longer). On C, AUTO confined the
system to the LP E-cores only at idle, which was already near zero, and
otherwise behaved like PROCESS-PRECONFIG. See "AUTO mode" below.

We therefore present this as a prioritisation mechanism. It also saves
energy on light background jobs, much more where the package can idle, but
on a busy-GPU desktop costs energy on heavy parallel batch work that has the
machine to itself.

## Why it helps

### Foreground under load: the power limit

Both machines hold a sustained package power of about 25 W under full load
(see "Power limits" below). A build at `-j16` fills every CPU and holds the
package at that limit, so the foreground app competes for both CPU time and
power. When the build stays on the four LPE cores, the P-cores and E-cores
are mostly free for the foreground app and the power budget goes to them.
During the encode, turbostat showed the following:

| Machine | CPUs | off: busy / MHz | lpmd: busy / MHz |
|---|---|---|---|
| A | P-cores (4)  | 99% / ~2135 | ~86% / ~2970 |
| A | E-cores (8)  | 99% / ~2398 | ~89% / ~2760 |
| A | LPE (4)      | 99% / ~2222 | 99% / ~2622 (the build) |
| B | P-cores (2)  | ~86% / ~2970 | ~86% / ~3645 |
| B | E-cores (8)  | ~90% / ~2634 | ~90% / ~3059 |
| B | LPE (4)      | ~80% / ~2400 | 99% / ~2867 (the build) |

Each figure is sampled over the first 15 s of the encode: from scenario 4
for machine A, and from scenario 1 runs 2-3 (with thermald) for machine B.

Machine B gains less (1.39x against 1.83x) because it has two P-cores rather
than four.

### Background energy: when the slower core wins

The package costs a fixed amount just to keep the session running (display,
GPU, uncore): about 4.3 W on machine A and about 2.6 W on machine B,
whatever the cores are doing. A background job confined to the LPE cores
trades a more efficient core against running longer, and every extra second
pays that baseline again:

* **Light, mostly single-threaded jobs (backup, thumbnailing).** These
  slowed by 11-22%, so they added little baseline cost. The cheaper core
  then wins.
* **A parallel build.** Squeezed from 14-16 CPUs onto 4, it ran 3.3-4.2x
  longer. The extra baseline cost outweighed the efficiency gain.

## Test setup

### Machines

| | Machine A | Machine B | Machine C |
|---|---|---|---|
| Form factor | laptop | handheld | 14-inch convertible laptop |
| CPU | Intel Core Ultra X7 358H (Panther Lake) | Intel Arc G3 Extreme (Panther Lake) | Intel Core Ultra X7 358H (Panther Lake) |
| CPUID | family 6, model 204 | family 6, model 204 | family 6, model 204 |
| P-cores | 4: CPU 0-3, 4.7-4.8 GHz | 2: CPU 0-1, 4.7 GHz | 4: CPU 0-3, 4.7-4.8 GHz |
| E-cores | 8: CPU 4-11, 3.5 GHz | 8: CPU 2-9, 3.6 GHz | 8: CPU 4-11, 3.5 GHz |
| LP E-cores | 4: CPU 12-15, 3.3 GHz | 4: CPU 10-13, 3.1 GHz | 4: CPU 12-15, 3.3 GHz |
| SMT | no | no | no |
| Memory | 32 GB | 32 GB | 32 GB |
| Power | AC, platform profile `balanced` | AC, platform profile `balanced` | AC, power-profiles-daemon `balanced` |
| OS | CachyOS, kernel 7.2.8-cachyos | CachyOS, kernel 7.3.5-cachyos-deckify | Ubuntu 26.04, kernel 7.0.0-44-generic |
| Session | gamescope (Steam) Wayland session, Steam client idle | same | GNOME Wayland session, idle desktop |
| Kernel source for the build | 7.1.6 tree | 7.1.6 kernel.org tarball | 7.1.6 kernel.org tarball |

The kernel trees differ slightly, so the build object counts are not
identical (341 to 350 objects for `kernel/` + `mm/`).

Machine C differs from A and B in what matters most here: without gamescope
the GPU is only busy when something uses it, and the package reaches deep
idle. Idle package power was 0.35 W, against 2.6 W on B and 4.3-5.2 W on A.

### Power limits and thermald

Machine A ran without thermald. Machine B was measured twice: once without
thermald, and once with thermald in its default adaptive mode
(`thermald --adaptive`). Starting thermald changed machine B's power limits:

| Machine B power limit | without thermald | with thermald |
|---|---|---|
| RAPL MSR interface: sustained (PL1) / short-term (PL2) | 40 W / 50 W | 35 W / 50 W |
| RAPL MMIO interface: PL1 / PL2 | 40 W / 50 W | **25 W / 37 W** |
| Measured sustained package power, all CPUs busy | ~25.0 W | ~24.3 W |

With thermald, the lower MMIO limit governs. Without thermald, both
interfaces read 40 W, yet the package still held about 25 W. That ceiling
does not come from either RAPL interface, and its source was not
identified.

Machine A's limits, without thermald: PL1 25 W (time window about 28 s), PL2
64 W. Machine B's PL1 time window is about 56 s.

Machine C runs thermald 2.5.11 and power-profiles-daemon as Ubuntu ships
them. Its RAPL MMIO interface allows 30 W sustained and 64 W short-term, with
a 32 s window (the MSR interface reads 200 W). Under a sustained all-core
load it settled at about 15 W once the chassis had warmed up, apparently a
thermal limit; a first run from cold drew 29 W. Its build + encode results are
therefore compared run by run in the rotated order, and the large encode gain
with a background build is an upper bound: with the build on the LP E-cores
the package ran at 30-34 W, while with everything spread it was held at about
15 W.

### intel_lpmd

* **Build.** The slice-cpuset POC branch, built from source on each machine
  with the same configure options; the later runs (AUTO, machine C, and
  builds started by the user and by the system) used a later build of the
  same branch. That code sets each process's CPU affinity in place and
  never moves it to another cgroup. It is not in release 0.1.1, whose
  per-process placement still moves processes into transient scope units;
  it reached main with the merge of `poc_slice_cgroup` after 0.1.1. On machine B this replaced the distribution's intel-lpmd
  package, which has none of this code; machine C had no intel-lpmd
  installed.
* **Configuration.** Identical on all three machines: the same
  `/etc/intel_lpmd` was copied from A to B and C. The platform config is
  `intel_lpmd_config_F6_M204.xml`, and the relevant settings are:

```xml
<Mode>0</Mode>                         <!-- cgroup v2 -->
<BalancedDef>2</BalancedDef>           <!-- process-CPU affinity based -->
<UseProcessCPUSet>1</UseProcessCPUSet>
<UseSliceCpuset>0</UseSliceCpuset>

<ClassDefaults>
  <Background>   <Cores>ActiveLcores</Cores> </Background>
  <Unclassified> <Cores>ActivePcores, ActiveEcores, ActiveLcores</Cores> </Unclassified>
  <!-- other classes unchanged; not exercised by these tests -->
</ClassDefaults>
```

* **Process list.** The stock `process_cpuset.xml`. It classifies the update
  daemons and timers as `background`, and `baloo_file` and
  `baloo_file_extr` too. `ffmpeg` is not listed, so the encoder is
  Unclassified and may use any CPU. In scenarios 1 and 2 the build was
  classified background by name (the list used for those runs matched
  `makepkg`); "Builds started by the user and by the system" starts it both
  ways with the current list, where `makepkg` is unclassified and a
  system-started build is classified by the unit it runs in.
* **Overlay entry.** The thumbnail and backup jobs match no stock entry,
  and neither does the system-started build. They ran in a transient unit
  that one user-overlay entry classifies as background:

```xml
<!-- process_cpuset_user.xml -->
<Process>
    <Unit>lpmd-demo-bg.service</Unit>
    <Classification>background</Classification>
</Process>
```

### A/B method

* **The two modes.** Every scenario was run in two modes, switched at
  runtime with `intel_lpmd_control`:
    * `off`: `intel_lpmd_control OFF`. All bindings are released, and every
      task may run on any CPU.
    * `lpmd`: `intel_lpmd_control PROCESS-PRECONFIG`. The per-process policy is
      applied, and background tasks are bound to the LPE CPUs.
    * **Placement is the only difference.** PROCESS-PRECONFIG drives no
      low-power state transitions, and no other intel_lpmd knob was used:
      the SoC slider and offset, EPP, `min_perf_pct`/`max_perf_pct`, turbo,
      both RAPL limits and the workload hint were read in both modes on every
      machine and were identical. No class in these tests carries a tuning
      override, so those were not exercised either.
* **Checking that a run measured the right mode.**
    * The harness confirms the mode with `intel_lpmd_control STATUS` before
      every measurement. The daemon accepts at most one privileged D-Bus call
      every 2 s, so an unchecked switch can be silently dropped.
    * During each run it samples `Cpus_allowed_list` for the job's processes,
      to record where the job was actually allowed to run. Every sample of
      a background-classified job in an lpmd run was on the LPE CPUs. Every
      sample in every off run, and every sample of the user-started build
      in lpmd runs, allowed all CPUs.
    * In scenario 1 it also checks that the build was still running when the
      encode finished. A run where the build ended early leaves the encode
      uncontended for part of the window, so it is not a valid comparison.
* **Launching workloads.** Every workload was started with `systemd-run` as
  a normal user, so it began with the full CPU mask from PID 1. Workloads
  started from an SSH shell would instead inherit `sshd`'s mask, because the
  stock list classifies `sshd` as background.
* **Measurements.** Package energy comes from RAPL
  (`/sys/class/powercap/intel-rapl:0/energy_uj`), read at the start and end
  of each measured window. Busy time, frequency and C-state residency come
  from `turbostat`.
* **Ordering and noise.**
    * off and lpmd runs alternate, with a 10 s settle before each
      light-workload run. The later three-way runs (off, lpmd, AUTO) rotate
      the order every repetition, so that no mode always runs at the same
      point of a warming machine.
    * The warm-up before the foreground encode is longer than each machine's
      PL1 time window: 60 s on A and C, 120 s on B.
    * All data lives in tmpfs, which keeps storage out of the measurement.

### Workloads

| Workload | What runs | Classified by |
|---|---|---|
| Package build | Kernel build (x86_64 `defconfig`, out of tree) as `makepkg -f --noarchive --nodeps`; `build()` runs `make -j16`. On B, scenario 1 builds three output trees back to back, so the build outlasts the encode. | by name (`makepkg`) in scenarios 1-2; user overlay (unit) for the system-started build; none for the user-started build |
| Video encode (foreground) | `ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=30 -frames:v 9000 -c:v libx264 -preset medium -f null -`, default threading | none (Unclassified) |
| File indexer | The real KDE `baloo_file`/`baloo_file_extractor`, indexing a copy of the kernel `Documentation/` tree (11,887 files, 80 MB) from an empty index, headless (own HOME and D-Bus session, `QT_QPA_PLATFORM=offscreen`) | stock entries (`baloo_file`, `baloo_file_extr`) |
| Photo thumbnails | `vipsthumbnail --size 256` over 300 4000x3000 JPEGs (3.6 MB each), one file at a time, `VIPS_CONCURRENCY=1` | user overlay (unit) |
| Backup | 8 rounds of: `rsync -a` the corpus (photos and docs, 1.1 GB) to a fresh mirror, `tar` piped to `zstd -3 -T1`, `sha256sum` manifest | user overlay (unit) |

Ubuntu has no `makepkg`, so on machine C the same build loop runs as a plain
script with `make` in the same units, which leaves its classification
unchanged. Baloo was not run on C, whose GNOME session indexes with
`localsearch` instead (classified background by the stock list).

## Scenarios and results

Values are means, with ranges in parentheses. "B, thermald" and "B, no
thermald" are machine B's two configurations. In scenarios 1 and 2 the
build was classified background by name. The section after scenario 2
starts the same build as a user and as the system.

### Scenario 1: package build in the background, video encode in the foreground

The build starts. After the warm-up, so that the package is at its
sustained limit, a 9000-frame encode runs. The window ends when the encode
finishes. 3 runs per mode.

| | Machine | off | lpmd | change |
|---|---|---|---|---|
| Encode time | A | 82.6 s (82.4-82.8) | 45.1 s (45.0-45.3) | **1.83x faster** |
| | B, thermald | 63.4 s (62.4-64.1) | 45.6 s (45.5-45.6) | **1.39x faster** |
| Build progress during the encode | A | 13.0 objs/s (12.5-13.5) | 6.5 objs/s (6.2-6.8) | -50% |
| | B, thermald | 9.8 objs/s (9.7-10.0) | 8.3 objs/s (8.1-8.7) | -15% |
| Package power during the encode | A | 25.0 W | 29.9 W (29.6-30.1) | +4.9 W |
| | B, thermald | 25.0 W | 34.0 W (33.9-34.1) | +9.0 W |

* **Package power.** It is higher in lpmd mode on both machines. During the
  warm-up the build ran on the LPE cores only, which left the PL1 average
  below the limit, and the 45 s encode then spent that headroom. On machine
  A's longer run (scenario 4), lpmd fell to 26.6 W.
* **Machine B's build lost less progress.** In off mode, B's build had to
  share its two P-cores and the power budget with the encode, so it was
  slower there to begin with.
* **No valid result for B without thermald.** In that configuration a
  single build tree finished before the encode, so the run was invalid.
  This is what led to the three-tree build.

### Scenario 2: package build alone, run to completion

The same `makepkg` build, limited to `kernel/` and `mm/`, with nothing else
running. 2 runs per mode.

| | Machine | off | lpmd | change |
|---|---|---|---|---|
| Build time | A | 12.5 s | 52.0 s | 4.2x slower |
| | B, thermald | 15.1 s | 53.2 s | 3.5x slower |
| | B, no thermald | 15.5 s | 53.5 s | 3.5x slower |
| Package energy | A | 582 J | 758 J | **+30%** |
| | B, thermald | 489 J | 751 J | **+54%** |
| | B, no thermald | 495 J | 768 J | **+55%** |
| Average package power | A | 46.8 W | 14.6 W | -69% |
| | B, thermald | 32.5 W | 14.1 W | -57% |

Confining a heavy parallel build does not save energy. It only keeps the
build out of the user's way (scenario 1).

### Builds started by the user and by the system

The same kernel build, started two ways, on all three machines in one run
with every mode (order rotated each repetition):

* **Started by the user.** A plain `makepkg` (plain `make` on C), which the
  stock list leaves unclassified, so it may use any CPU.
* **Started by the system.** The build inside a service that the user
  overlay classifies background, as a build spawned by an update daemon
  would be.

Scenario 1, encode during the build (3 runs per mode):

| Build started by | Machine | Encode: off | Encode: lpmd | Change | Build progress: off / lpmd |
|---|---|---|---|---|---|
| The user | A | 82.6 s | 82.8 s | no change | 12.8 / 13.5 objs/s |
| | B | 63.0 s | 63.5 s | no change | 9.9 / 9.9 objs/s |
| | C | 114.6 s | 117.1 s | within thermal spread | 12.3 / 11.0 objs/s |
| The system | A | 83.2 s | 45.2 s | **1.84x faster** | 13.1 / 6.0 objs/s |
| | B | 62.9 s | 46.0 s | **1.37x faster** | 9.5 / 7.6 objs/s |
| | C | 131.4 s | 45.0 s | **2.9x faster** (upper bound) | 12.1 / 6.9 objs/s |

Scenario 2, build alone (2 runs per mode):

| Build started by | Machine | Time: off / lpmd | Energy: off / lpmd | Energy change |
|---|---|---|---|---|
| The user | A | 13.7 / 13.4 s | 524 / 519 J | no change |
| | B | 15.2 / 15.6 s | 491 / 497 J | no change |
| | C | 15.8 / 17.1 s | 390 / 342 J | within thermal spread |
| The system | A | 12.7 / 51.6 s | 570 / 832 J | **+46%** |
| | B | 15.3 / 53.8 s | 488 / 743 J | **+52%** |
| | C | 12.1 / 49.9 s | 499 / 537 J | +8% |

* **A user-started build runs as it would without intel_lpmd,** on every
  machine, beside a foreground app and on its own. It does not yield to the
  user's other work either: the two share the machine as they would without
  intel_lpmd.
* **A system-started build gives the foreground the gain** of scenario 1
  and, on A and B, pays the energy cost of scenario 2 when it runs alone. On
  C, whose package idles, that cost is small.
* **Machine C's numbers** carry its thermal limit: the off runs of the
  system-started case ran at about 15 W, the lpmd runs at 30-34 W.

### Scenario 3: everyday background jobs, alone, run to completion

Each job does a fixed amount of work with nothing in the foreground. Energy
covers the whole run. "Above idle" subtracts the idle power measured in the
same mode multiplied by the run time, to isolate what the job itself cost.
Because it is a difference of two measurements, it is sensitive to idle
noise when a job uses little CPU. 3 runs per mode.

#### Idle baseline (120 s, nothing running but the logged-in session)

| Machine | off | lpmd |
|---|---|---|
| A | 4.31 W (4.25-4.42) | 4.25 W (4.19-4.32) |
| B, thermald | 2.62 W (2.54-2.76) | 2.50 W (2.39-2.60) |
| B, no thermald | 2.81 W (2.64-2.98) | 2.73 W (2.64-2.82) |

In every configuration the ranges overlap, so the idle difference is within
noise.

#### Jobs

| Job | Machine | Time off | Time lpmd | Energy off | Energy lpmd | Change | Above idle |
|---|---|---|---|---|---|---|---|
| Backup | A | 22.8 s | 26.6 s | 304 J (300-307) | 282 J (276-287) | **-7%** | **-18%** |
| | B, thermald | 22.1 s | 26.9 s | 262 J (260-264) | 246 J (243-252) | **-6%** | **-12%** |
| | B, no thermald | 22.4 s | 26.5 s | 264 J (262-267) | 244 J (242-247) | **-7.5%** | **-15%** |
| Photo thumbnails | A | 22.4 s | 25.5 s | 245 J (233-259) | 225 J (214-237) | **-8%** | **-22%** |
| | B, thermald | 23.8 s | 27.5 s | 204 J (197-212) | 201 J (200-203) | -1% | -6% |
| | B, no thermald | 24.8 s | 27.5 s | 207 J (203-210) | 200 J (198-202) | -3.5% | -9% |
| File indexer (Baloo) | A | 302 s | 305 s | 1544 J (1506-1575) | 1515 J (1497-1528) | -2% | -9% |
| | B, thermald | 309 s | 307 s | 1073 J (1067-1082) | 1037 J (1020-1053) | -3% | +2% |
| | B, no thermald | 309 s | 306 s | 1093 J (1073-1104) | 1065 J (1047-1074) | -2.6% | +1% |

* **Backup** is the clearest result. In all three configurations the energy
  ranges do not overlap. Average package power fell from about 13 W to
  10.6 W on A, and from about 11.8 W to 9.2 W on B.
* **Thumbnails** save energy on A, but only weakly on B. In off mode on B,
  the run time varied from 21.4 s to 27.5 s, and 27.5 s is the LPE-only
  time. The scheduler therefore already placed this single-threaded job on
  the LPE cores in some runs, which leaves less for intel_lpmd to gain.
* **Baloo** paces itself: it indexes in small batches with pauses between
  them, and uses about 1% of the machine either way. Run time is set by its
  own pacing, so confinement cost no time. On B the 3% total saving is
  roughly the size of the idle difference, and the above-idle figure is
  flat. The honest conclusion is that confinement neither helps nor hurts
  a self-throttled indexer.
* **thermald made no material difference to these jobs.** They draw well
  under the 25 W limit either way.
* **Same work in both modes.** All three jobs produced identical output in
  both modes: 11,887 files indexed with 0 failures, 300 thumbnails, and an
  11,457-file backup manifest.

### Scenario 4: longer foreground run (machine A only, inconclusive)

The same as scenario 1, but with a 27,000-frame encode, so that it lasts
several PL1 windows. 1 run per mode.

| | off | lpmd |
|---|---|---|
| Encode time | 171.1 s | 140.5 s (1.22x) |
| Package power | 25.0 W | 26.6 W |

This run is **not a clean comparison**. In the off run, the single-tree
`defconfig` build finished before the encode did, and the encoder had the
whole machine for the rest of the window. 1.22x is therefore a lower bound.
The three-tree build used on machine B addresses this, but scenario 4 has
not been repeated with it.

### AUTO mode

In AUTO (`BalancedDef` 0, or `intel_lpmd_control AUTO`), intel_lpmd picks one
of the platform config's states on every poll, from the workload-type hint
and the CPU and GPU load. With `<Mode>0</Mode>` a state can confine the whole
system, by setting `AllowedCPUs=` on `system.slice`, `user.slice` and
`machine.slice`, and it can set the SoC slider, EPP and `min_perf_pct`.
Unlike PROCESS-PRECONFIG, AUTO therefore changes more than placement.

**AUTO was always tested together with the per-process placement.** All
three machines run with `UseProcessCPUSet` 1 (see "Configuration"), and that
setting keeps the per-process placement running in every mode except off,
AUTO included. The runs only switched mode with `intel_lpmd_control AUTO`;
the config was not changed between modes. During AUTO on B and C,
`intel_lpmd_control LIST-BOUND` showed processes still bound: background services on the LP
E-cores inside slices that the AUTO state had narrowed as well. So the AUTO
column below is the combination: per-process placement and the system-wide
states. AUTO on its own (`UseProcessCPUSet` 0) is measured separately, in
"AUTO without per-process placement" below.

Every run was repeated three ways, intel_lpmd off, PROCESS-PRECONFIG and
AUTO, with the order rotated each repetition. A sampler recorded the CPUs the
slices allowed once a second.

**Which states AUTO used:**

* **Machines A and B (gamescope).** In every sample of every AUTO run, idle
  or fully loaded, the slices allowed only the E-cores and LP E-cores (A:
  CPUs 4-15, B: 2-13). Gamescope keeps the GPU busy, so AUTO stayed in the
  config's GPU-busy states, which leave out the P-cores, and never reached
  its all-CPU state.
* **Machine C (GNOME).** AUTO confined the system to the LP E-cores (12-15)
  only while idle, and used all CPUs as soon as a job ran.

**The 50% floor.** In the shipped F6_M204 config the two GPU-busy states also
set `MinPerfPctAC` 50. On A and B that cost idle power in AUTO: +4% and +8%
against off. With the floor set to 0 the idle cost went away (about 0% and
+2%) and nothing else changed. The results below have the floor removed on
all three machines.

Compared with intel_lpmd off, 3 runs per mode (2 for the builds alone):

| Compared with off | A: PRECONFIG | A: AUTO | B: PRECONFIG | B: AUTO | C: PRECONFIG | C: AUTO |
|---|---|---|---|---|---|---|
| Idle, package power | -2% | 0% | +2% | -1% | -4% | -4% |
| Backup, energy | -5% | **-9%** | -3% | **-13%** | **-43%** | **-43%** |
| Photo thumbnails, energy | -1% | -7% | -4% | **-12%** | **-34%** | **-34%** |
| Baloo, energy | -4% | -1% | +1% | -8% | not run | not run |
| Encode beside a user-started build | 1.00x | 1.02x (build -26%) | 0.99x | **0.85x** | 0.98x | 0.96x |
| Encode beside a system-started build | **1.84x** | 1.52x | **1.37x** | 1.18x | **2.9x** | **2.9x** |
| User-started build alone: time / energy | -2% / -1% | **+18%** / -3% | +2% / +1% | **+19%** / -7% | within thermal spread | within thermal spread |
| System-started build alone: energy | +46% | +30% | +52% | +39% | +8% | +7% |

What it shows:

* **On a gamescope desktop, AUTO trades speed for energy across the board.**
  With everything kept off the P-cores, background jobs save more energy
  than in PROCESS-PRECONFIG, and so does a heavy build left on its own. But
  the user's own heavy work slows: a user-started build alone takes about
  19% longer, and on B, with only two P-cores, a foreground encode beside a
  user-started build takes 15% longer. On A the same encode was not slowed,
  because AUTO also halved the build's progress, so the encode took the
  share. The gain a background build gives the foreground also shrinks
  (1.84x to 1.52x on A), because in AUTO the foreground does not get the
  P-cores.
* **On GNOME, AUTO adds nothing measurable to PROCESS-PRECONFIG.** Confining
  the idle system to the LP E-cores saves little when idle is already
  0.35 W, and under load AUTO uses all CPUs, so the per-process placement
  decides.
* **What decides AUTO's behaviour on gamescope is the GPU-busy detection**,
  which the compositor keeps triggering. Whether a compositor's GPU load
  should count is an open question for the config.

#### AUTO without per-process placement

To separate the two, the three machines were run again with the same build in
three modes: off, AUTO with the per-process placement (`UseProcessCPUSet` 1)
and AUTO alone (`UseProcessCPUSet` 0). The setting is read at startup, so
switching to AUTO alone restarted the daemon; nothing else in the config
changed. The order was rotated each repetition, and `LIST-BOUND` confirmed
that AUTO alone bound no processes while the AUTO states still set the
slices' `AllowedCPUs=`.

These runs kept the F6_M204 GPU-busy states as shipped at the time, with the
50% `min_perf_pct` floor and a GFX load threshold of 20, where the table above
has the floor removed. Compare the two AUTO columns of this table with each
other, not with the AUTO column above.

Compared with intel_lpmd off, 3 runs per mode (2 for the builds alone):

| Compared with off | A: AUTO | A: AUTO alone | B: AUTO | B: AUTO alone | C: AUTO | C: AUTO alone |
|---|---|---|---|---|---|---|
| Idle, package energy | +1% | +3% | +9% | +10% | -7% | -2% |
| Backup, time / energy | +23% / -7% | +42% / -8% | +32% / -11% | +19% / -13% | +42% / **-44%** | 0% / 0% |
| Photo thumbnails, time / energy | +14% / -8% | +14% / -6% | +14% / -11% | +11% / -10% | +15% / **-32%** | +1% / +4% |
| Baloo, time / energy | +3% / 0% | +1% / -4% | +4% / -2% | +2% / -6% | not run | not run |
| Encode beside a user-started build | 1.10x (build -29%) | 1.28x (build -38%) | 0.86x | 0.87x | 0.90x | 0.90x |
| Encode beside a system-started build | **1.51x** | 1.30x (build -46%) | **1.18x** | **0.86x** | **2.7x** | 0.97x |
| User-started build alone: time / energy | +25% / -10% | +27% / -14% | +18% / -7% | +16% / -9% | within thermal spread | within thermal spread |
| System-started build alone: time / energy | +351% / +30% | +28% / -11% | +265% / +37% | +14% / -9% | +306% / +6% | within thermal spread |

What it shows:

* **On GNOME, AUTO alone behaves like off.** It confines the system only
  while idle, where the package already draws about 0.1 W, and uses all CPUs
  as soon as a job runs. All of AUTO's savings on C (backup -44%, thumbnails
  -32%) and its protection of the foreground (an encode 2.7x faster beside a
  system-started build) come from the per-process placement.
* **On a gamescope desktop, AUTO alone and AUTO with the placement trade
  speed for energy about equally for the user's own work.** The GPU-busy
  states keep every process off the P-cores either way, so a user-started
  build alone takes 16-27% longer and uses 7-14% less energy in both. Where
  the encode beside a user-started build got faster (A), it did so because
  the build lost more of its progress.
* **Only the per-process placement separates background from foreground.**
  With it, a system-started build is confined to the LP E-cores, runs
  3.7-4.5x as long, and the user's encode beside it runs 1.2-2.7x faster. Without it
  the build is not singled out: the encode gains less on A (1.30x, only
  because the build slowed as well), nothing on C, and on B it runs at 0.86x the
  speed it has with intel_lpmd off.
* **The idle cost on A and B is the floor.** With the GPU-busy states at
  threshold 20, an idle gamescope session sits in a state with the 50%
  `min_perf_pct` floor; that is the +3% to +10% here, against about 0% with
  the floor removed above.

## Limitations and open items

* **No package idle on the gamescope machines.** Package C-states (PC2,
  PC6, PC10) and LPI residency were 0% in every run on A and B, including
  idle, because the gamescope session keeps the display pipeline and GPU
  busy. Machine C, with GNOME, does reach package idle, and there the same
  placement saved 34-43% on light jobs instead of 1-8%. Most of A's and B's
  numbers are therefore those of an always-busy package; on a desktop that
  idles, expect C's.
* **Small sample.** Three machines of one CPU family, on AC, with 2-3 runs
  per scenario and configuration. Results on battery are not yet measured.
* **Machine C throttles under sustained load.** It held about 15 W once
  warm under an all-core load, against a 30 W limit, and its first run from
  cold drew 29 W. Its build + encode comparisons rely on the rotated order,
  and its 2.9x encode gain mixes the placement effect with a thermal one.
* **AUTO on a gamescope desktop never leaves its GPU-busy states.** The
  compositor's GPU load keeps AUTO in states without P-cores, whatever the
  CPU load. Whether compositor GPU load should count, or such states should
  keep the P-cores when the CPU is busy, is a config question these runs
  raise but do not answer.
* **Three jobs needed an overlay entry.** The thumbnail and backup jobs
  match no stock entry, and neither does the system-started build, which
  was modelled by running `makepkg` in an overlay-classified unit. On a real
  desktop they would need classifying by unit or slice (`<Unit>`, or
  `UseSliceCpuset` with `background.slice`). A build that an update daemon
  with a stock entry spawns (packagekitd, unattended-upgrades, pamac-daemon)
  inherits its mask instead. The stock list still covers the indexer.
* **Benchmark-style foreground.** The foreground is a fixed-work encode,
  not an interactive desktop app. Responsiveness metrics, such as input
  latency or frame times while a build runs, are still to do.
* **Focus helper not tested.** These runs did not use the focus helper.
  `UserInteractive`, the class a focused app is promoted to, maps to every
  core on F6_M204, so a focused app can use the P-cores. The helper itself
  is still to be measured.
* **Heavy background work pays a time and energy cost when alone.** On a
  busy-GPU desktop (A and B), a build classified background runs 3.3-4.2x
  slower, and costs 30-57% more energy, when nothing else needs the CPU.
  Where the package idles (C) it costs only 7-8% more. Builds a user starts
  are unclassified and unaffected; heavy work the system starts is. One option under consideration is
  spill-over: widen the background class when the LPE cores are saturated
  while the rest of the machine is idle, and narrow it again when
  foreground demand returns. Its hard part is detecting foreground demand
  once background work is already running on the other cores.
* **Classification follows the process tree.** A user build launched from
  a shell whose parent is classified background (for example, over SSH)
  inherits the LPE mask. This is expected from the design, but users may
  find it surprising.
* **Machine B's power ceiling without thermald.** It held about 25 W
  sustained even though both RAPL interfaces read 40 W, and the source of
  that ceiling was not identified.

## Reproducing

The test harnesses are the shell scripts in
[`tests/lpe-confinement/`](../lpe-confinement/), with their requirements in
its README. Each takes its parameters from environment variables and must run
as root:

* `lpmd_build_demo.sh` covers scenarios 1, 2 and 4. `BUILD_TREES` sets how
  many output trees the background build walks through. `BUILD_UNIT` sets
  the unit the build runs in: the default, an unclassified unit, gives the
  user-started case, and a background-classified unit
  (`BUILD_UNIT=lpmd-demo-bg`) gives the system-started case.
* `lpmd_light_demo.sh` covers scenario 3. Its Baloo job runs through
  `lpmd_baloo_run.sh`, which runs Baloo headless.

Run each one from a transient unit, so the harness itself does not inherit a
restricted mask. Set `WARM` above the machine's PL1 time window:

```sh
cd tests/lpe-confinement
systemd-run --wait --pipe -E BUILD_USER=$SUDO_USER -E KSRC=/path/to/linux -E REPS=3 \
    -E WARM=120 -E FRAMES=9000 -E BUILD_TREES=3 $PWD/lpmd_build_demo.sh contend
systemd-run --wait --pipe -E BUILD_USER=$SUDO_USER -E KSRC=/path/to/linux -E REPS=2 \
    $PWD/lpmd_build_demo.sh alone
systemd-run --wait --pipe -E REPS=3 -E IDLE_DUR=120 $PWD/lpmd_light_demo.sh
```
