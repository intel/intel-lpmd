#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Run the VM scenarios: the lpmd binary from this tree in a virtme-ng VM
# on a faked hybrid CPU, one VM per scenario.
#
#   tests/vm/run.sh                  build, then every scenario
#   tests/vm/run.sh -k focus         scenarios matching "focus"
#   LPMD_BIN=/path/intel_lpmd tests/vm/run.sh     another build
#   LPMD_VM_KERNEL=<release> tests/vm/run.sh      another installed kernel
#
# Extra arguments go to pytest. Results: $LPMD_TEST_OUT/vm/<scenario>/
# (result.json, lpmd.log, vm.log). No root needed: inside the VM the
# scenarios run as root, but /etc is a throw-away overlay.

set -u
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
OUT=${LPMD_TEST_OUT:-${XDG_CACHE_HOME:-$HOME/.cache}/intel-lpmd-test}/vm
B=$OUT/build

if [ ! -f "$REPO/config.h" ]; then
	echo "configure the tree first (./autogen.sh prefix=/)" >&2
	exit 2
fi
makevar() { make -s -C "$REPO" -f Makefile -f - "print-$1" <<<'print-%: ; @echo $($*)'; }
CONFDIR=$(makevar lpmd_confdir)
RUNDIR=$(makevar lpmd_rundir)
case $CONFDIR in
/etc/intel_lpmd | //etc/intel_lpmd) ;;
*)	echo "configure the tree with prefix=/: the scenarios use /etc/intel_lpmd" \
		"(this tree has $CONFDIR)" >&2
	exit 2 ;;
esac
for t in vng python3; do
	command -v $t >/dev/null || { echo "$t not installed" >&2; exit 2; }
done

make -C "$REPO" -s -j"$(nproc)" || exit 2
mkdir -p "$B"
gcc -O2 -Wall -shared -fPIC -o "$B/fake_cpuid.so" "$HERE/lib/fake_cpuid.c" || exit 2
gcc -O2 -Wall -o "$B/testproc" "$HERE/lib/testproc.c" || exit 2

# lpmd with ASan + UBSan, for the scenarios that ask for it ("asan": True).
PKGS="gio-unix-2.0 gmodule-2.0 glib-2.0 gobject-2.0 libxml-2.0 libnl-3.0 libnl-genl-3.0 libsystemd upower-glib"
SRCS=$(sed -n '/^intel_lpmd_SOURCES/,/^$/p' "$REPO/Makefile.am" | grep -o '[a-z_/-]*\.c')
newest=$(cd "$REPO" && ls -t $SRCS src/include/*.h src/*.h | head -1)
if [ ! -x "$B/intel_lpmd-asan" ] || [ "$REPO/$newest" -nt "$B/intel_lpmd-asan" ]; then
	echo "=== building intel_lpmd with ASan + UBSan"
	(cd "$REPO" && gcc -g -O1 -fno-omit-frame-pointer \
		-fsanitize=address,undefined -fno-sanitize-recover=undefined \
		-D_GNU_SOURCE= -DGLIB_SUPPORT -DHAVE_CONFIG_H \
		-DTDCONFDIR="\"$CONFDIR\"" -DTDRUNDIR="\"$RUNDIR\"" \
		-DTDLOCALEDIR=\"/usr/share/locale\" \
		-I. -Isrc -Isrc/include -Isrc/wlt_proxy/include \
		$(pkg-config --cflags $PKGS) $SRCS \
		$(pkg-config --libs $PKGS) -lm -o "$B/intel_lpmd-asan") || exit 2
fi

cd "$REPO" && exec python3 -m pytest -p no:cacheprovider -v "$HERE/test_vm.py" "$@"
