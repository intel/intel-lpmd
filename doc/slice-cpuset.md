# Per-process placement and slice cpuset policy

This describes how intel_lpmd places individual processes on CPUs
(`<UseProcessCPUSet>`, `process_cpuset.xml`), the optional policy keyed
on systemd units and slices (`<UseSliceCpuset>`, `slice.xml`), and where
both get their CPU lists from. The man pages `intel_lpmd_config.xml(5)`
and `intel_lpmd_control(8)` document each option and command.

Release 0.1.1 shipped an earlier implementation, which moved each
matched process into a transient scope unit. Everything below describes
the in-place implementation that replaced it after 0.1.1.

## Matching a process

A `<Process>` entry in `process_cpuset.xml` can match a task in three
ways:

- `<Name>`: the task's `/proc/<pid>/comm`. The kernel truncates comm to
  15 characters, and a process can rewrite its own with
  `prctl(PR_SET_NAME)`, so a name is neither unique nor trustworthy. In
  the shipped file, 71 of the 275 `<Name>` values are exactly 15
  characters long, which makes them prefixes that can collide: for
  example, `xdg-desktop-portal`, `xdg-desktop-portal-gnome` and
  `xdg-desktop-portal-gtk` all report `xdg-desktop-por`. Some truncated
  names do not resemble their unit at all: `gnome-session-c` is
  `gnome-session-monitor.service`.
- `<Cgroup>`: a glob matched against the task's cgroup v2 path.
- `<Unit>`: matched against the system or user unit that systemd
  reports for the task (`sd_pid_get_unit()`, `sd_pid_get_user_unit()`).
  This also covers units that delegate, such as udev workers under
  `systemd-udevd.service`.

`<Cgroup>` and `<Unit>` are assigned by systemd, have no length limit,
and cannot be changed by the task. The three tags are OR'ed, and
`<Name>` is optional once another tag is present. When entries collide,
a `<Unit>` match outranks a `<Cgroup>` match, which outranks a `<Name>`
match; among equally specific matches the first in the file wins. In
the shipped file, 44 of the 71 truncated names also carry a `<Cgroup>`
or `<Unit>`. The other 27 still match on comm only, because their unit
was not seen on a running system, its name is not stable (it contains a
PID, bus ID or session number), or it holds processes the file
classifies differently. The unit names come from default Fedora GNOME,
Ubuntu GNOME and CachyOS KDE sessions.

The policy for a task is decided in this order: a hand-curated entry
(one with an explicit `<ActiveCores>`, or a realtime, game or custom
class), then a `<Unit>` match, then the classification its slice
implies (with `<UseSliceClassification>`), then a `<Cgroup>` or
`<Name>` match, then `<DefaultProcess>`.

## Placing a process

`sched_setaffinity(2)` on the task, in the cgroup it already lives in,
is the only mechanism. intel_lpmd never moves a task between cgroups,
never creates a cgroup or scope unit, and never writes a cgroup
`AllowedCPUs=` for a process.

- The task gets its class's CPU list. The kernel clips that to what the
  task's cgroup allows. A task whose cgroup has no CPU in common with
  the class is skipped.
- A task whose mask is already narrower than its cgroup has placed
  itself (for example with `taskset`), so it is neither changed nor
  restored.
- A mask a child inherits across `fork()` from a task intel_lpmd bound
  is treated as intel_lpmd's own.
- When placement ends (leaving the mode, OFF, or stopping the daemon),
  every bound task, and every descendant still carrying intel_lpmd's
  mask, gets back the mask it had before.
- `<AffinityAllThreads>` defaults to 1, including for entries added at
  run time.
- A class that `<ClassDefaults>` does not set is left alone: no
  affinity, no uclamp.

New processes are picked up from proc connector events, acting on the
process (tgid) rather than the thread that raised them. On Linux 6.6
and later the daemon subscribes to exec and comm events only, which
keeps a build or a fork storm from waking it for every fork and exit. A
child that forks without exec keeps its parent's mask until the next
rescan, and an exited process is dropped at the next rescan. The rescan
walks `/proc` once and runs every `<ProcessCpusetRescanInterval>`
seconds (default 60; 0 disables it).

A class with tuning overrides, such as GameProfileGPU with its
`min_perf_pct` floor and SoC slider values, applies them while one of
its processes is attached. They are released once the last one is
gone; without exit events, that is at the next rescan. When a class
override ends in PROCESS-PRECONFIG, the per-unit masks from `slice.xml`
are applied again.

## Slice and unit policy (slice.xml)

`slice.xml`, enabled with `<UseSliceCpuset>` (default 0), sets
`AllowedCPUs=` on existing systemd units at run time, with
`SetUnitProperties`. No task is moved.

- An entry matches only units of its own manager
  (`<Scope>system|user`).
- Whether a unit can enforce a cpuset is checked per unit.
- A mask is intersected with the unit's parent slice before it is
  written.
- The per-process path leaves alone tasks that an enforceable entry
  covers.
- With `<UseSliceClassification>` (default 0), slice membership
  classifies tasks in cgroups that cannot enforce a cpuset, and the
  per-process path applies that class.
- Unit masks are applied after the top-level slices are narrowed, and
  removed before those slices are restored and when the daemon exits.
  PROCESS-PRECONFIG applies them and leaves the top-level slices at
  every CPU.

### Limits

- **Delegation.** systemd delegates the cpu, io, memory and pids
  controllers into `user@<uid>.service`, but not cpuset. `AllowedCPUs=`
  on `app.slice`, `session.slice` or `background.slice` is accepted and
  then has no effect, whoever writes it. So `slice.xml` can only
  enforce placement for units of the system manager, mostly
  `system.slice` services, not for anything in the user's session.
- **One slice for every app.** `app.slice` holds everything the user
  launches: browser, IDE, compiler, games and short-lived helpers.
  Membership says "an app", not which one, so one class and one CPU
  mask have to fit all of them, and any mask is wrong for some. Until a
  focus helper registers, `user_initiated` also resolves to the
  `user_interactive` mask, so every app gets the same CPUs as the
  focused one.
- **No stable unit names.** Each app runs in its own
  `app-<name>-<pid>.scope` or `app-<name>@<uuid>.service`, whose name
  changes on every launch, so no entry can be keyed on it.
- **Coverage, not placement.** `<UseSliceClassification>` gives a
  policy to tasks nothing else names, but the same one for all of
  `app.slice`, so it cannot separate background work from what the user
  is waiting on. That separation inside the session still comes from
  `<Process>` entries applied with `sched_setaffinity(2)`.

## Where CPU lists come from

- `<ClassDefaults>` in the platform config (`intel_lpmd_config_*.xml`)
  is the only source of the class to core-group mapping. There is no
  built-in table, and a `<ClassDefaults>` block in `process_cpuset*.xml`
  is ignored with a warning.
- The per-process path, the CLASSIFY command and the slice path share
  one resolver.
- The F6_M189 and F6_M204 configs ship a `<ClassDefaults>` block.

## Interfaces

- Config: `<UseSliceCpuset>`, `<UseSliceClassification>`,
  `<ProcessCpusetRescanInterval>`.
- D-Bus `LPM_LIST_SLICES` and `intel_lpmd_control LIST-SLICES`, both
  read only.
- `LIST-BOUND` reports, per PID and thread, the configured mask, the
  cgroup ceiling, the expected and actual masks, and which policy
  decided the PID. It also lists tasks covered by `slice.xml`.

## Not done yet

- A build-time switch to compile the per-process code out.
- Excluding `machine.slice` and non-initial PID namespaces from the
  per-process path.
