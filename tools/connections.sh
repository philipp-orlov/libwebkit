#!/bin/sh
# Copyright (c) 2026 Philipp Orlov
# SPDX-License-Identifier: Apache-2.0

# Prints the open TCP connections of the browser each second: the local and the remote address of each one.
# Usage: tools/connections.sh    (run while WebBrowser or Motor runs)
while true; do
    pid=$(pgrep -x WebBrowser || pgrep -x Motor) || { sleep 1; continue; }
    for p in $pid; do
        lsof -a -p "$p" -i TCP -n -P | awk 'NR > 1 { print $9 }'
    done | sort -u
    echo ---
    sleep 1
done
