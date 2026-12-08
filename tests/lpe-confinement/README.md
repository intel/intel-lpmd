# LP E-core confinement test harnesses

The scripts that produced
[`../results/lpe-background-confinement-measurements.md`](../results/lpe-background-confinement-measurements.md).
Each compares intel_lpmd modes on real workloads by package energy (RAPL) and
elapsed time. Each takes its parameters from environment variables and must
run as root, from a transient unit, so that the harness itself is not placed
by intel_lpmd.

| Script | Scenarios | What it runs |
|---|---|---|
| `lpmd_build_demo.sh contend` | 1, 4 | a kernel build in the background, then a fixed-work 1080p x264 encode in the foreground |
| `lpmd_build_demo.sh alone` | 2 | a fixed kernel build to completion, nothing else running |
| `lpmd_light_demo.sh` | 3 | idle, Baloo indexing, photo thumbnails, a backup |
| `lpmd_baloo_run.sh` | 3 | helper: KDE `baloo_file` headless on an empty index, run by `lpmd_light_demo.sh` |

## Modes

`MODES` lists the modes to compare; `ROTATE=1` rotates their order on every
repetition. Modes are switched with `intel_lpmd_control`:

* `off`: intel_lpmd OFF
* `lpmd`: PROCESS-PRECONFIG
* `auto`: AUTO
* `autonp`: AUTO with `<UseProcessCPUSet>` 0. That setting is read at
  startup, so this mode edits the platform config (`PCS_CFG`, by default
  `/etc/intel_lpmd/intel_lpmd_config_F6_M<model>.xml`) and restarts the
  daemon; every other mode sets it back to 1.

## Requirements

* intel_lpmd running with `<UseProcessCPUSet>1</UseProcessCPUSet>` and, for
  `auto`, `<Mode>0</Mode>`, plus `turbostat` and RAPL
  (`/sys/class/powercap/intel-rapl:0`).
* Build: a kernel source tree (`KSRC`) and an output tree with a `.config`
  (`KOUT`, default `/tmp/lpmd-demo/kbuild`; for example `make O=$KOUT
  defconfig`). `makepkg`, or `BUILDER=make` for plain `make`. `ffmpeg` with
  libx264 for the encode.
* Light jobs: a corpus in `$DEMO/corpus` (default `/tmp/lpmd-demo`) with
  `photos/` (JPEGs) and `docs/`, `vipsthumbnail`, `rsync`, `zstd`. For the
  Baloo job, KDE Baloo (`baloo_file`, `balooctl6`) and `$DEMO/baloo` holding
  `corpus/` and `home/.config/baloofilerc`:

  ```ini
  [Basic Settings]
  Indexing-Enabled=true

  [General]
  folders[$e]=/tmp/lpmd-demo/baloo/corpus/
  exclude folders[$e]=
  index hidden folders=false
  only basic indexing=false
  first run=false
  ```

Build trees and corpora stay in tmpfs so that storage is not part of the
measurement. Results go to `~/lpmd-demo-results/` of the user the jobs run as:
`BUILD_USER` for the build harness (default `$SUDO_USER`, which a transient
unit does not inherit, so pass it with `-E`) and `RUN_USER` for the light
jobs (default the owner of the corpus).

## Background placement

The jobs a system service would run (the system-started build, thumbnails and
backup) run in `lpmd-demo-bg.service`. The measurements classify that unit as
background through a user overlay, `/etc/intel_lpmd/process_cpuset_user.xml`:

```xml
<ProcessCpusetConfig>
    <Process>
        <Unit>lpmd-demo-bg.service</Unit>
        <Classification>background</Classification>
    </Process>
</ProcessCpusetConfig>
```

`<Unit>` matching is part of the slice-cpuset proof-of-concept build the
measurements were taken with; this tree's process_cpuset matches on `<Name>`
only, so here those jobs are not classified by their unit. The user-started
build runs in `lpmd-demo-pkg.service`, which no entry classifies.

## Examples

```sh
sudo systemd-run --wait --pipe -E BUILD_USER=$USER -E KSRC=$HOME/linux \
    -E MODES="off lpmd auto" -E ROTATE=1 -E REPS=3 -E WARM=120 -E FRAMES=9000 \
    -E BUILD_TREES=3 $PWD/lpmd_build_demo.sh contend
sudo systemd-run --wait --pipe -E BUILD_USER=$USER -E KSRC=$HOME/linux \
    -E BUILD_UNIT=lpmd-demo-bg -E REPS=2 $PWD/lpmd_build_demo.sh alone
sudo systemd-run --wait --pipe -E MODES="off lpmd auto autonp" -E ROTATE=1 \
    -E REPS=3 -E IDLE_DUR=120 $PWD/lpmd_light_demo.sh
```

Set `WARM` above the machine's PL1 time window, so that the encode is
measured at the sustained power limit, and `BUILD_TREES` high enough that the
background build is still running when the encode ends; a run where it is not
is reported as `INVALID-build-finished-before-encode`.
