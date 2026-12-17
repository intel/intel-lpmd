#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Intel Corporation
#
# Run by lpmd_light_demo.sh inside dbus-run-session, as the test user.
# Indexes $BALOO/corpus from an empty index with the real KDE baloo_file and
# prints the elapsed seconds once the content queue has drained. $BALOO/home
# is the indexer's HOME; it needs a .config/baloofilerc whose folders[$e]
# entry names $BALOO/corpus/ (see README.md).
B=${BALOO:?set BALOO}
export HOME=$B/home XDG_CONFIG_HOME=$B/home/.config XDG_DATA_HOME=$B/home/.local/share XDG_CACHE_HOME=$B/home/.cache
export QT_QPA_PLATFORM=offscreen
rm -rf $XDG_DATA_HOME/baloo
t0=$(date +%s.%N)
${BALOO_FILE:-/usr/lib/kf6/baloo_file} >/dev/null 2>&1 &
bp=$!
sleep 2
while :; do
  s=$(balooctl6 status 2>/dev/null)
  echo "$s" | grep -qE "Files waiting for content indexing: 0$" &&
    echo "$s" | grep -qE "Total files indexed: [1-9]" &&
    echo "$s" | grep -q "Indexer state: Idle" && break
  [ -n "${DEBUG:-}" ] && echo "$s" | sed -n "2,4p" | tr "\n" " " && echo
  sleep 1
done
t1=$(date +%s.%N)
echo "$s" | grep -E "Total files indexed|Files failed|Current size"
echo "ELAPSED $(echo "$t1 - $t0" | bc -l)"
kill $bp; wait
