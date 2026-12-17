#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Build and run the libFuzzer targets (ASan + UBSan):
#
#   tests/fuzz/run.sh                  every target, FUZZ_SECONDS each (60)
#   tests/fuzz/run.sh config           one target
#   FUZZ_SECONDS=3600 tests/fuzz/run.sh process
#
# Targets:
#   config   intel_lpmd_config*.xml (lpmd_get_config)
#   process  process_cpuset.xml and process_cpuset_user.xml
#   slice    slice.xml
#
# Each target links every daemon source except lpmd_main.c. Results are in
# $LPMD_TEST_OUT/fuzz/<target>/: corpus/, crashes/, fuzz.log. A crash is
# replayed with $LPMD_TEST_OUT/fuzz/build/fuzz_<target> <file>, with
# LPMD_FUZZ_LOG=1 to see lpmd's messages. No root needed.
#
# Exit status: 0 if no target found anything, 1 if one did, 2 if the
# targets could not be built.

set -u
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
OUT=${LPMD_TEST_OUT:-${XDG_CACHE_HOME:-$HOME/.cache}/intel-lpmd-test}/fuzz
FUZZ_SECONDS=${FUZZ_SECONDS:-60}
TARGETS=${*:-config process slice}
B=$OUT/build

if [ ! -f "$REPO/config.h" ]; then
	echo "configure the tree first (./autogen.sh)" >&2
	exit 2
fi
command -v clang >/dev/null || { echo "clang not installed" >&2; exit 2; }

PKGS="gio-unix-2.0 gmodule-2.0 glib-2.0 gobject-2.0 libxml-2.0 libnl-3.0 libnl-genl-3.0 libsystemd upower-glib"
CFLAGS="-g -O1 -fno-omit-frame-pointer -fsanitize=fuzzer-no-link,address,undefined \
	-fno-sanitize-recover=undefined -D_GNU_SOURCE= -DGLIB_SUPPORT -DHAVE_CONFIG_H \
	-DTDRUNDIR=\"/nonexistent\" -DTDCONFDIR=\"/nonexistent\" -DTDLOCALEDIR=\"/nonexistent\" -DLPMD_SRCDIR=\"$REPO\" \
	-I$REPO -I$REPO/src -I$REPO/src/include -I$REPO/src/wlt_proxy/include \
	-Wno-unused-command-line-argument $(pkg-config --cflags $PKGS)"
LIBS="$(pkg-config --libs $PKGS) -lm"

# Every daemon source except main; slice_cpuset.c is #included by its target.
SRCS=$(sed -n '/^intel_lpmd_SOURCES/,/^$/p' "$REPO/Makefile.am" |
	grep -o '[a-z_/-]*\.c' | grep -v 'lpmd_main.c')

mkdir -p "$B"
echo "=== building in $B"
make -C "$REPO" -s lpmd-resource.c || exit 2
objs=()
for s in $SRCS; do
	o=$B/$(echo "$s" | tr / _).o
	if [ ! -f "$o" ] || [ "$REPO/$s" -nt "$o" ]; then
		clang $CFLAGS -c "$REPO/$s" -o "$o" 2>"$o.log" ||
			{ cat "$o.log" >&2; exit 2; }
	fi
	objs+=("$o")
done
clang $CFLAGS -c "$HERE/fuzz_stubs.c" -o "$B/fuzz_stubs.o" || exit 2

link() { # target objects...
	local t=$1; shift
	clang $CFLAGS -fsanitize=fuzzer -c "$HERE/fuzz_$t.c" -o "$B/fuzz_$t.o" &&
	clang $CFLAGS -fsanitize=fuzzer "$B/fuzz_$t.o" "$B/fuzz_stubs.o" "$@" \
		$LIBS -o "$B/fuzz_$t"
}
without() { # object name to leave out
	local o
	for o in "${objs[@]}"; do [[ $o == *"$1" ]] || echo "$o"; done
}

seeds() { # target -> seed files
	case $1 in
	config) ls "$REPO"/data/intel_lpmd_config*.xml ;;
	process) ls "$REPO"/data/process_cpuset*.xml ;;
	slice) ls "$REPO"/data/slice.xml ;;
	esac
}

rc=0
for t in $TARGETS; do
	case $t in
	slice) link slice $(without src_lpmd_slice_cpuset.c.o) || exit 2 ;;
	config | process) link "$t" "${objs[@]}" || exit 2 ;;
	*) echo "unknown target $t" >&2; exit 2 ;;
	esac
	d=$OUT/$t
	mkdir -p "$d/corpus" "$d/crashes" "$d/work"
	for f in $(seeds "$t"); do
		if [ "$t" = process ]; then
			# First byte: even reads the rest as the system file,
			# odd as the user overlay (fuzz_process.c).
			{ printf '\0'; cat "$f"; } > "$d/corpus/sys-$(basename "$f")"
			{ printf '\1'; cat "$f"; } > "$d/corpus/user-$(basename "$f")"
		else
			cp "$f" "$d/corpus/"
		fi
	done
	echo "=== $t: $FUZZ_SECONDS s"
	(cd "$d/work" && LPMD_FUZZ_DIR=$d/work \
		ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
		UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
		"$B/fuzz_$t" -max_total_time="$FUZZ_SECONDS" -timeout=10 \
		-rss_limit_mb=2048 -dict="$HERE/xml.dict" \
		-artifact_prefix="$d/crashes/" "$d/corpus" > "$d/fuzz.log" 2>&1)
	r=$?
	grep -E '^(Done|#[0-9]+.*DONE)|SUMMARY|ERROR' "$d/fuzz.log" | tail -3
	if [ $r -ne 0 ]; then
		echo "$t: FAIL, inputs in $d/crashes/"
		rc=1
	else
		echo "$t: PASS"
	fi
done
exit $rc
