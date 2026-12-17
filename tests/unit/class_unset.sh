#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Build and run class_unset: a class <ClassDefaults> does not set is left
# alone -- not bound, released if it becomes unset, and lifted rather than
# invented on focus.
#
# Touches exactly one task: a child the test forks itself and kills at the
# end. No cgroup is written and no bus is opened. Safe unprivileged and safe
# while the daemon is running.
#
# Run from the top of the source tree.

set -u

OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT

if [ ! -f src/process_cpuset.c ]; then
	echo "run me from the top of the intel_lpmd source tree" >&2
	exit 2
fi
if [ ! -f config.h ]; then
	echo "no config.h: run ./autogen.sh first" >&2
	exit 2
fi

# No slice.xml: the child must be decided by the process path alone.
mkdir -p "$OUT/conf"

echo "== building =="
gcc -O1 -g -Wall ${LPMD_TEST_CFLAGS:-} -D_GNU_SOURCE= -DGLIB_SUPPORT -DHAVE_CONFIG_H \
	-DTDCONFDIR="\"$OUT/conf\"" -I. -Isrc -Isrc/include \
	$(pkg-config --cflags libxml-2.0 glib-2.0 libsystemd) \
	-include glib.h -include dirent.h -include signal.h \
	-o "$OUT/class_unset" tests/unit/class_unset.c \
	src/process_cpuset.c src/lpmd_class_resolver.c \
	$(pkg-config --libs libxml-2.0 glib-2.0 libsystemd) -lpthread || exit 2

echo "== running =="
"$OUT/class_unset" "$OUT"
rc=$?

if [ $rc -eq 0 ]; then
	echo "PASS"
else
	echo "FAIL"
fi
exit $rc
