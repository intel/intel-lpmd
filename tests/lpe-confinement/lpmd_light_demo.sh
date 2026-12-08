#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Intel Corporation
#
# Light, everyday background workloads under intel_lpmd modes (MODES: off,
# lpmd = PROCESS-PRECONFIG, auto, autonp = AUTO with <UseProcessCPUSet> 0).
#
# Each job does a fixed amount of work to completion with nothing in the
# foreground. Reported per run: elapsed time, package energy, average package
# power and package C-state / LPI residency (turbostat summary averages), and
# the CPUs the job's processes were allowed on.
#
#   idle   : nothing running, IDLE_DUR s           (baseline)
#   baloo  : real KDE baloo_file indexing a document corpus from an empty
#            index (stock process_cpuset.xml classifies baloo_file and
#            baloo_file_extr as background; no overlay entry needed)
#   thumbs : vipsthumbnail, one photo at a time, single-threaded, 256 px
#   backup : BACKUP_ROUNDS x (rsync the corpus to a fresh mirror,
#            tar | zstd -3 single-threaded, sha256 manifest)
#
# thumbs and backup run in lpmd-demo-bg.service, which the user overlay
# classifies as background (see README.md). Run as root, from a transient
# unit.
set -u

DEMO=${DEMO:-/tmp/lpmd-demo}
CORPUS=${CORPUS:-$DEMO/corpus}            # photos/ (jpg) and docs/
BALOO=${BALOO:-$DEMO/baloo}               # the Baloo HOME and its corpus
BALOO_RUN=${BALOO_RUN:-$(cd "$(dirname "$0")" && pwd)/lpmd_baloo_run.sh}
RUN_USER=${RUN_USER:-$(stat -c %U "$CORPUS")}
REPS=${REPS:-2}
IDLE_DUR=${IDLE_DUR:-60}
BACKUP_ROUNDS=${BACKUP_ROUNDS:-8}  # full backups per run; one takes ~3 s here
JOBS=${JOBS:-idle baloo thumbs backup}
# Results go to the run user's home so they survive a reboot; the corpus
# and Baloo index stay in tmpfs to keep storage out of the measurement.
OUT=${OUT:-$(getent passwd "$RUN_USER" | cut -d: -f6)/lpmd-demo-results/light}
CTL=${CTL:-intel_lpmd_control}
RAPL=/sys/class/powercap/intel-rapl:0/energy_uj
RAPL_MAX=$(cat /sys/class/powercap/intel-rapl:0/max_energy_range_uj)
UNITS="lpmd-demo-bg.service lpmd-demo-baloo.service"
TS_COLS=PkgWatt,CorWatt,GFXWatt,SysWatt,Busy%,Bzy_MHz,Pkg%pc2,Pkg%pc6,Pk%pc10,CPU%LPI,SYS%LPI

runuser -u "$RUN_USER" -- mkdir -p "$OUT"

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

# Average every turbostat summary row (the "-" line of each interval).
ts_avg() {
	awk -v cols="$TS_COLS" '
	NR == 1 { for (i = 1; i <= NF; i++) h[i] = $i; nf = NF; next }
	$1 ~ /^[A-Za-z]/ { next }
	{ n++; for (i = 1; i <= nf; i++) s[i] += $i }
	END {
		if (!n) { print "(no turbostat samples)"; exit }
		for (i = 1; i <= nf; i++) printf "%s=%.1f ", h[i], s[i] / n
		print ""
	}' "$1"
}

# Union of Cpus_allowed_list for processes whose comm matches $1 (regex).
# Sampled repeatedly while the job runs; the per-run .aff file keeps them all.
sample_cpus() {
	local p
	for p in $(pgrep -x "$1"); do
		awk -v c="$(cat /proc/$p/comm 2>/dev/null)" \
			'/Cpus_allowed_list/{print c "=" $2}' /proc/$p/status 2>/dev/null
	done
}

job_unit() {
	case $1 in
	baloo) echo lpmd-demo-baloo.service ;;
	*) echo lpmd-demo-bg.service ;;
	esac
}

job_comms() {
	case $1 in
	baloo) echo 'baloo_file|baloo_file_extr' ;;
	thumbs) echo 'vipsthumbnail' ;;
	backup) echo 'rsync|tar|zstd|sha256sum' ;;
	esac
}

prep_job() {
	case $1 in
	thumbs) rm -rf "$DEMO/thumbs"; install -d -o "$RUN_USER" "$DEMO/thumbs" ;;
	backup) rm -rf "$DEMO/backup"; install -d -o "$RUN_USER" "$DEMO/backup" ;;
	esac
	sync
}

start_job() {
	local unit; unit=$(job_unit "$1")
	case $1 in
	baloo)
		systemd-run --quiet --uid="$RUN_USER" --unit="${unit%.service}" \
			-E BALOO="$BALOO" dbus-run-session -- "$BALOO_RUN" ;;
	thumbs)
		systemd-run --quiet --uid="$RUN_USER" --unit="${unit%.service}" \
			-E VIPS_CONCURRENCY=1 -p WorkingDirectory="$CORPUS/photos" \
			bash -c "for f in *.jpg; do vipsthumbnail --size 256 -o '$DEMO/thumbs/%s.jpg' \"\$f\"; done" ;;
	backup)
		systemd-run --quiet --uid="$RUN_USER" --unit="${unit%.service}" \
			-p WorkingDirectory="$DEMO" \
			bash -c "for i in \$(seq $BACKUP_ROUNDS); do
				rm -rf '$DEMO/backup/mirror' &&
				rsync -a '$CORPUS/' '$DEMO/backup/mirror/' &&
				tar -C '$CORPUS' -cf - . | zstd -q -f -3 -T1 -o '$DEMO/backup/corpus.tar.zst' &&
				(cd '$CORPUS' && find . -type f -print0 | sort -z | xargs -0 sha256sum > '$DEMO/backup/manifest.sha256') || exit 1
				done" ;;
	esac
}

run_case() { # $1=mode $2=job $3=rep
	local tag=$2_$1_$3 e0 e1 t0 t1 ts unit dt j
	stop_units
	set_mode "$1"
	prep_job "$2"
	sleep 10 # let the package settle after the previous run
	: >"$OUT/$tag.aff"
	turbostat -q -S --show "$TS_COLS" -i 2 -o "$OUT/$tag.turbostat" &
	ts=$!
	local sp; sp=$(slice_sampler_start "$OUT/$tag.slices")
	e0=$(cat $RAPL); t0=$(now)
	if [ "$2" = idle ]; then
		sleep "$IDLE_DUR"
	else
		unit=$(job_unit "$2")
		start_job "$2"
		while systemctl is-active -q "$unit"; do
			sample_cpus "$(job_comms "$2")" >>"$OUT/$tag.aff"
			sleep 1
		done
		systemctl is-failed -q "$unit" && echo "WARN: $unit failed" | tee -a "$OUT/summary.txt"
	fi
	t1=$(now); e1=$(cat $RAPL)
	kill $ts; wait $ts 2>/dev/null
	kill "$sp" 2>/dev/null; wait "$sp" 2>/dev/null
	dt=$(echo "$t1 - $t0" | bc -l)
	j=$(echo "$(energy_delta $e0 $e1) / 1000000" | bc -l)
	printf "%-6s %-6s rep%d  time=%7.1f s  energy=%7.1f J  avg=%5.2f W  cpus: %s\n" \
		"$2" "$1" "$3" "$dt" "$j" "$(echo "$j / $dt" | bc -l)" \
		"$(sort "$OUT/$tag.aff" | cut -d= -f2 | sort | uniq -c | tr -s ' ' | tr '\n' ' ')" |
		tee -a "$OUT/summary.txt"
	echo "       turbostat avg: $(ts_avg "$OUT/$tag.turbostat")" | tee -a "$OUT/summary.txt"
	echo "       slices (system/user): $(slice_summary "$OUT/$tag.slices")" | tee -a "$OUT/summary.txt"
	[ "$2" = baloo ] && journalctl -u lpmd-demo-baloo.service --since "@${t0%.*}" -o cat |
		grep -E "Total files indexed|Files failed|ELAPSED" | tr '\n' ' ' | sed 's/^/       baloo: /' |
		tee -a "$OUT/summary.txt" && echo | tee -a "$OUT/summary.txt"
	[ "$2" = thumbs ] && echo "       thumbs written: $(ls "$DEMO/thumbs" | wc -l)" | tee -a "$OUT/summary.txt"
	[ "$2" = backup ] && echo "       backup: $(du -sh "$DEMO/backup" | cut -f1), manifest $(wc -l <"$DEMO/backup/manifest.sha256") files" |
		tee -a "$OUT/summary.txt"
}

: >"$OUT/summary.txt"
for job in $JOBS; do
	echo "== $job" | tee -a "$OUT/summary.txt"
	for r in $(seq 1 "$REPS"); do for m in $(modes_for_rep "$r"); do run_case "$m" "$job" "$r"; done; done
done
set_mode lpmd
