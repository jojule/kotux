#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Run in an otherwise idle ARM64 guest. See docs/building.md.
set -eu
export LC_ALL=C
TIMEFORMAT='%3R %3U %3S'
probe=$1
failed=0
measure() {
    local name=$1 times
    shift
    times=$( { time "$@"; } 2>&1 )
    printf '%-10s %s\n' "$name" "$times"
    if ! awk -v name="$name" '
        NF != 3 { exit 1 }
        {
            cpu = $2 + $3
            if (name == "sleep") exit !($1 >= 0.9 && cpu < 0.1)
            if (cpu < 0.05 || cpu > $1 * 1.1 + 0.02) exit 1
            if (name == "spin") exit !($2 >= 0.8 * cpu)
            if (name == "getpid") exit !($3 >= 0.02 && $3 >= 0.05 * cpu)
        }
    ' <<< "$times"; then
        echo "FAIL $name" >&2
        failed=1
    fi
}
echo 'workload   real user sys (seconds)'
measure spin "$probe"
measure getpid "$probe" syscall
measure sleep /bin/sleep 1
exit "$failed"
