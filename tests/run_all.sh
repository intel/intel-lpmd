#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Run every automated lpmd test layer: unit tests (ASan + UBSan), a short run
# of each fuzz target, and the VM scenarios (which include random D-Bus
# calls to an ASan build of lpmd). No root needed.
#
#   tests/run_all.sh
#   tests/run_all.sh --fuzz-seconds 600 --skip-vm
#   tests/run_all.sh --report DIR [--hw-report .../report.json]
#
# --report DIR keeps each layer's results in DIR and writes DIR/report.md
# (tests/report.py), to attach to a pull request or release; --hw-report
# adds a hardware smoke test run (repeatable).
#
# The hardware smoke test (tests/hw/hw_smoke.py) is not run here: it needs
# root and a real machine, and changes its real settings while it runs.

HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/.." && pwd)
FUZZ_SECONDS=30
SKIP_VM=
SKIP_FUZZ=
REPORT=
HW_REPORTS=()

while [ $# -gt 0 ]; do
	case "$1" in
	--fuzz-seconds) FUZZ_SECONDS=$2; shift 2 ;;
	--skip-vm) SKIP_VM=1; shift ;;
	--skip-fuzz) SKIP_FUZZ=1; shift ;;
	--report) mkdir -p "$2" && REPORT=$(cd "$2" && pwd); shift 2 ;;
	--hw-report) HW_REPORTS+=(--hw "$(readlink -f "$2")"); shift 2 ;;
	*) echo "unknown option $1" >&2; exit 2 ;;
	esac
done

if [ ! -e "$REPO/Makefile" ]; then
	echo "configure the tree first (./autogen.sh prefix=/)" >&2
	exit 2
fi

declare -A status
run() {
	local name=$1; shift
	echo "=== $name"
	if "$@"; then status[$name]=PASS; else status[$name]=FAIL; fi
}

make -C "$REPO" -j"$(nproc)" -s || exit 1

UNIT_XML= VM_XML=() FUZZ_LOG=/dev/null
if [ -n "$REPORT" ]; then
	rm -f "$REPORT"/{unit.xml,vm.xml,fuzz.log,status.txt,report.md,commit.txt}
	{ git -C "$REPO" rev-parse --abbrev-ref HEAD
	  git -C "$REPO" log -1 --format='%h %s'
	  git -C "$REPO" status --porcelain --untracked-files=no | head -1; } \
		> "$REPORT/commit.txt"
	UNIT_XML="--junitxml=$REPORT/unit.xml"
	VM_XML=("--junitxml=$REPORT/vm.xml")
	FUZZ_LOG=$REPORT/fuzz.log
fi

run unit python3 -m pytest -q -p no:cacheprovider $UNIT_XML "$HERE/unit"
if [ -z "$SKIP_FUZZ" ]; then
	run fuzz bash -c "set -o pipefail; FUZZ_SECONDS='$FUZZ_SECONDS' \
		'$HERE/fuzz/run.sh' 2>&1 | tee '$FUZZ_LOG' | grep -E '^(===|Done|[a-z]+: (PASS|FAIL))|SUMMARY'"
fi
if [ -z "$SKIP_VM" ]; then
	run vm "$HERE/vm/run.sh" -q "${VM_XML[@]}"
fi

echo
rc=0
for name in unit fuzz vm; do
	[ -n "${status[$name]}" ] || continue
	echo "$name: ${status[$name]}"
	[ "${status[$name]}" = PASS ] || rc=1
done

if [ -n "$REPORT" ]; then
	for name in unit fuzz vm; do
		[ -n "${status[$name]}" ] && echo "$name: ${status[$name]}"
	done > "$REPORT/status.txt"
	echo "${LPMD_VM_KERNEL:-$(uname -r)}" > "$REPORT/vm_kernel.txt"
	echo "report: $(python3 "$HERE/report.py" "$REPORT" "${HW_REPORTS[@]}")"
fi
exit $rc
