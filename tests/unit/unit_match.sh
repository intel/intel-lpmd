#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Build and run unit_match: does <Unit> matching work, and does it outrank
# <Name>, <Cgroup> and the slice intent?
#
# The live checks match against child processes the test forks itself; nothing
# else on the system is looked at, signalled or modified. Every check calls a
# matcher directly, so no cpuset is ever written. Safe to run unprivileged and
# safe to run while the daemon is up.
#
# Run from the top of the source tree. Exit status is the test's: 0 if every
# check passed.

set -u

if [ ! -f src/process_cpuset.c ]; then
	echo "run me from the top of the intel_lpmd source tree" >&2
	exit 2
fi
if [ ! -f config.h ]; then
	echo "no config.h: run ./autogen.sh first" >&2
	exit 2
fi

OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT

# slice.xml is read from TDCONFDIR. Use the in-tree copy so the test describes
# what the tree says rather than whatever happens to be installed.
mkdir -p "$OUT/conf"
cp data/slice.xml "$OUT/conf/"

echo "== building =="
gcc -O1 -g ${LPMD_TEST_CFLAGS:-} -D_GNU_SOURCE= -DGLIB_SUPPORT -DHAVE_CONFIG_H \
	-DTDCONFDIR="\"$OUT/conf\"" -I. -Isrc -Isrc/include \
	$(pkg-config --cflags libxml-2.0 glib-2.0 libsystemd) \
	-include glib.h -include dirent.h -include signal.h \
	-o "$OUT/unit_match" tests/unit/unit_match.c src/lpmd_class_resolver.c src/lpmd_slice_cpuset.c \
	$(pkg-config --libs libxml-2.0 glib-2.0 libsystemd) -lpthread || exit 2

echo "== running =="
"$OUT/unit_match"
rc=$?

if [ $rc -eq 0 ]; then
	echo "PASS"
else
	echo "FAIL (exit $rc)"
fi
exit $rc
