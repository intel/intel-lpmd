#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Intel Corporation
#
# Real-workload A/B: a kernel build in the background (makepkg, or plain make
# with BUILDER=make) vs a foreground x264 encode.
#
#   contend : makepkg kernel build running; after WARM s (past the PL1 time
#             window) a fixed-work 1080p x264 encode runs in the foreground.
#             Reports encode time, objects compiled meanwhile, package power.
#   alone   : fixed-work build of BUILD_TARGETS with nothing else running,
#             to completion. Reports time and package energy.
#
# Modes (MODES, rotated per repetition with ROTATE=1): off, lpmd
# (PROCESS-PRECONFIG), auto, and autonp (AUTO with <UseProcessCPUSet> 0).
#
# Run as root, from a transient unit (see README.md). The daemon must be
# running; modes are switched with intel_lpmd_control.
set -u

KSRC=${KSRC:?set KSRC to a kernel source tree}
KOUT=${KOUT:-/tmp/lpmd-demo/kbuild}
PKGDIR=${PKGDIR:-/tmp/lpmd-demo/pkgtest}
BUILD_USER=${BUILD_USER:-${SUDO_USER:?set BUILD_USER to the user that builds}}
WARM=${WARM:-60}
FRAMES=${FRAMES:-1800}
REPS=${REPS:-3}
BUILD_TARGETS=${BUILD_TARGETS:-kernel/ mm/}
BUILD_TREES=${BUILD_TREES:-1} # contend: full builds back to back, see trees()
# Results go to the build user's home so they survive a reboot; the build
# trees stay in tmpfs to keep storage out of the measurement.
OUT=${OUT:-$(getent passwd "$BUILD_USER" | cut -d: -f6)/lpmd-demo-results/build}
CTL=${CTL:-intel_lpmd_control}
RAPL=/sys/class/powercap/intel-rapl:0/energy_uj
RAPL_MAX=$(cat /sys/class/powercap/intel-rapl:0/max_energy_range_uj)
# Unit the build runs in. lpmd-demo-pkg is unclassified, so the build is
# placed by its own classification (a user-started makepkg). Point it at a
# unit the overlay classifies background (lpmd-demo-bg) to model a build
# that a system service started.
BUILD_UNIT=${BUILD_UNIT:-lpmd-demo-pkg}
UNITS="$BUILD_UNIT.service lpmd-demo-fg.service"

runuser -u "$BUILD_USER" -- mkdir -p "$OUT"

# One unit per call: systemctl refuses the whole request if any unit
# named in it is not loaded, which would leave the others running.
stop_units() {
	local u
	for u in $UNITS; do
		systemctl stop "$u" 2>/dev/null
		systemctl reset-failed "$u" 2>/dev/null
	done
}
trap stop_units EXIT

# The daemon rate-limits privileged D-Bus calls to one per 2 s, so retry
# until STATUS confirms the mode; abort rather than measure the wrong thing.
# <UseProcessCPUSet> is read at startup, so changing it means a restart.
# autonp is AUTO with it 0 (no per-process placement); every other mode
# runs with 1. PCS_CFG is the platform config intel_lpmd loads.
PCS_CFG=${PCS_CFG:-/etc/intel_lpmd/intel_lpmd_config_F6_M$(awk '/^model[[:space:]]*:/{print $3; exit}' /proc/cpuinfo).xml}
set_pcs() {
	local cur
	cur=$(sed -n 's#.*<UseProcessCPUSet>\([01]\)</UseProcessCPUSet>.*#\1#p' "$PCS_CFG")
	[ "$cur" = "$1" ] && return 0
	sed -i "s#<UseProcessCPUSet>[01]</UseProcessCPUSet>#<UseProcessCPUSet>$1</UseProcessCPUSet>#" "$PCS_CFG"
	systemctl restart intel_lpmd
	sleep 6
}

set_mode() {
	local cmd i
	case $1 in
	off) cmd=OFF; set_pcs 1 ;;
	lpmd) cmd=PROCESS-PRECONFIG; set_pcs 1 ;;
	auto) cmd=AUTO; set_pcs 1 ;;
	autonp) cmd=AUTO; set_pcs 0 ;;
	esac
	for i in 1 2 3 4 5; do
		$CTL $cmd >/dev/null 2>&1
		sleep 2.5
		[ "$($CTL STATUS 2>/dev/null)" = "$cmd" ] && return 0
	done
	echo "FATAL: could not switch intel_lpmd to $cmd" >&2
	exit 1
}

now() { date +%s.%N; }
energy_delta() { local d=$(($2 - $1)); [ $d -lt 0 ] && d=$((d + RAPL_MAX)); echo $d; }

# Effective CPUs of system.slice and user.slice, once a second, into $1. In
# AUTO with <Mode>0 the low-power states set AllowedCPUs= on these slices, so
# this records when a low-power state was applied. Prints the sampler PID.
slice_sampler_start() {
	( while :; do
		echo "$(cat /sys/fs/cgroup/system.slice/cpuset.cpus.effective 2>/dev/null)/$(cat /sys/fs/cgroup/user.slice/cpuset.cpus.effective 2>/dev/null)"
		sleep 1
	done ) >"$1" 2>/dev/null &
	echo $!
}
# "system/user xN, ..." for a sampler file
slice_summary() { sort "$1" | uniq -c | sort -rn | awk '{printf "%s x%s  ", $2, $1}'; }

# Modes for repetition $1 of MODES, rotated by one place per repetition when
# ROTATE=1, so that no mode always runs at the same point of the sequence.
modes_for_rep() {
	local -a m=(${MODES:-off lpmd})
	local n=${#m[@]} k i
	k=0
	[ "${ROTATE:-0}" = 1 ] && k=$(( ($1 - 1) % n ))
	for i in $(seq 0 $((n - 1))); do printf "%s " "${m[$(( (i + k) % n ))]}"; done
}
# Output trees the contend build walks through in turn: $KOUT, $KOUT-2, ...
# One full build can finish before the encode does on a fast machine, which
# leaves the encode uncontended for the rest of the window. Building several
# trees back to back keeps the load up without a mid-run "make clean", which
# would delete the objects the progress count is based on.
trees() {
	local i
	echo "$KOUT"
	for i in $(seq 2 "$1"); do echo "$KOUT-$i"; done
}
nobj() { find $(trees "${1:-1}") -name '*.o' 2>/dev/null | wc -l; } # $1 = trees

# $1 = number of trees to clean and prepare (each gets $KOUT's .config)
clean_tree() {
	local t
	for t in $(trees "$1"); do
		if [ "$t" != "$KOUT" ]; then
			runuser -u "$BUILD_USER" -- mkdir -p "$t"
			cp "$KOUT/.config" "$t/.config" && chown "$BUILD_USER" "$t/.config"
		fi
		runuser -u "$BUILD_USER" -- make -s -C "$KSRC" O="$t" clean >/dev/null 2>&1
		runuser -u "$BUILD_USER" -- make -s -C "$KSRC" O="$t" olddefconfig >/dev/null 2>&1
		runuser -u "$BUILD_USER" -- make -s -C "$KSRC" O="$t" -j16 prepare >/dev/null 2>&1
	done
}

# $1 = make targets ("" = full default build), $2 = number of trees
write_pkgbuild() {
	cat >"$PKGDIR/PKGBUILD" <<EOF
pkgname=lpmd-demo-kbuild
pkgver=1
pkgrel=1
arch=(x86_64)
build() { for o in $(trees "$2" | tr '\n' ' '); do make -s -j16 -C $KSRC O=\$o $1 >/dev/null 2>&1 || return 1; done; }
package() { :; }
EOF
	chown "$BUILD_USER" "$PKGDIR/PKGBUILD"
	# The same build loop as a plain script, for BUILDER=make (systems
	# without makepkg). Classification is unchanged: it is decided by the
	# unit the build runs in, and make itself has no entry.
	cat >"$PKGDIR/build.sh" <<EOF
#!/bin/bash
for o in $(trees "$2" | tr '\n' ' '); do make -s -j16 -C $KSRC O=\$o $1 >/dev/null 2>&1 || exit 1; done
EOF
	chown "$BUILD_USER" "$PKGDIR/build.sh"
}

start_build() {
	if [ "${BUILDER:-makepkg}" = make ]; then
		systemd-run --quiet --uid="$BUILD_USER" --unit="$BUILD_UNIT" \
			-p WorkingDirectory="$PKGDIR" bash "$PKGDIR/build.sh"
	else
		systemd-run --quiet --uid="$BUILD_USER" --unit="$BUILD_UNIT" \
			-p WorkingDirectory="$PKGDIR" \
			makepkg -f --noarchive --nodeps --noconfirm
	fi
}

# CPUs the build's compilers are allowed on, sampled now
build_cpus() {
	for p in $(pgrep -x cc1) $(pgrep -x make); do
		awk '/Cpus_allowed_list/{print $2}' /proc/$p/status 2>/dev/null
	done | sort | uniq -c | tr '\n' ' '
}

contend_case() { # $1=mode $2=rep
	local tag=contend_$1_$2 e0 e1 t0 t1 o0 o1 ts
	stop_units
	set_mode "$1"
	clean_tree "$BUILD_TREES"
	write_pkgbuild "" "$BUILD_TREES"
	start_build
	sleep "$WARM"
	local aff; aff=$(build_cpus)
	turbostat -q --show CPU,Busy%,Bzy_MHz,PkgWatt -i 15 -n 1 -o "$OUT/$tag.turbostat" &
	ts=$!
	local sp; sp=$(slice_sampler_start "$OUT/$tag.slices")
	o0=$(nobj "$BUILD_TREES"); e0=$(cat $RAPL); t0=$(now)
	systemd-run --quiet --wait --uid="$BUILD_USER" --unit=lpmd-demo-fg \
		-p WorkingDirectory=/tmp \
		ffmpeg -hide_banner -loglevel error -f lavfi \
		-i testsrc2=size=1920x1080:rate=30 -frames:v "$FRAMES" \
		-c:v libx264 -preset medium -f null -
	t1=$(now); e1=$(cat $RAPL); o1=$(nobj "$BUILD_TREES")
	kill "$sp" 2>/dev/null; wait "$sp" 2>/dev/null
	wait $ts 2>/dev/null
	# The comparison is only valid if the build loaded the machine for the
	# whole encode; say so loudly if it had already finished.
	local valid=ok
	systemctl is-active -q "$BUILD_UNIT.service" || valid=INVALID-build-finished-before-encode
	systemctl stop "$BUILD_UNIT.service" 2>/dev/null
	local dt w
	dt=$(echo "$t1 - $t0" | bc -l)
	w=$(echo "$(energy_delta $e0 $e1) / 1000000 / $dt" | bc -l)
	printf "%-6s rep%d  encode=%6.2f s (%5.1f fps)  build=%5d objs (%5.1f objs/s)  pkg=%5.2f W\n" \
		"$1" "$2" "$dt" "$(echo "$FRAMES / $dt" | bc -l)" $((o1 - o0)) \
		"$(echo "($o1 - $o0) / $dt" | bc -l)" "$w" | tee -a "$OUT/summary.txt"
	echo "  build cpus: $aff  build-ran-throughout: $valid" | tee -a "$OUT/summary.txt"
	echo "  slices (system/user): $(slice_summary "$OUT/$tag.slices")" | tee -a "$OUT/summary.txt"
}

alone_case() { # $1=mode $2=rep
	local tag=alone_$1_$2 e0 e1 t0 t1
	stop_units
	set_mode "$1"
	clean_tree 1
	write_pkgbuild "$BUILD_TARGETS" 1
	sleep 5
	local sp; sp=$(slice_sampler_start "$OUT/$tag.slices")
	e0=$(cat $RAPL); t0=$(now)
	start_build
	while systemctl is-active -q "$BUILD_UNIT.service"; do sleep 0.5; done
	t1=$(now); e1=$(cat $RAPL)
	kill "$sp" 2>/dev/null; wait "$sp" 2>/dev/null
	local dt j
	dt=$(echo "$t1 - $t0" | bc -l)
	j=$(echo "$(energy_delta $e0 $e1) / 1000000" | bc -l)
	printf "%-6s rep%d  build(%s)=%6.1f s  energy=%7.1f J  avg=%5.2f W  objs=%d\n" \
		"$1" "$2" "$BUILD_TARGETS" "$dt" "$j" "$(echo "$j / $dt" | bc -l)" "$(nobj 1)" |
		tee -a "$OUT/summary.txt"
	echo "  slices (system/user): $(slice_summary "$OUT/$tag.slices")" | tee -a "$OUT/summary.txt"
	systemctl reset-failed "$BUILD_UNIT.service" 2>/dev/null
}

: >"$OUT/summary.txt"
case ${1:-all} in
contend | all)
	echo "== contend: makepkg kernel build (bg) + x264 ${FRAMES} frames 1080p (fg), warm ${WARM}s" |
		tee -a "$OUT/summary.txt"
	for r in $(seq 1 "$REPS"); do
		# ORDER=lpmd-first runs each pair the other way round, to tell a
		# real difference from one that only follows the order of runs
		# (a machine that heats up across a pair penalises the second run).
		# MODES/ROTATE (see modes_for_rep) take precedence when MODES is set.
		if [ -n "${MODES:-}" ]; then
			for m in $(modes_for_rep "$r"); do contend_case "$m" "$r"; done
		elif [ "${ORDER:-off-first}" = lpmd-first ]; then
			contend_case lpmd "$r"; contend_case off "$r"
		else
			contend_case off "$r"; contend_case lpmd "$r"
		fi
	done
	;;
esac
case ${1:-all} in
alone | all)
	echo "== alone: makepkg build of '$BUILD_TARGETS' to completion, nothing else running" |
		tee -a "$OUT/summary.txt"
	for r in $(seq 1 "$REPS"); do for m in $(modes_for_rep "$r"); do alone_case "$m" "$r"; done; done
	;;
esac
set_mode lpmd
