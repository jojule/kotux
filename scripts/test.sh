#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
if [[ $# -gt 1 ]]; then echo "Usage: $0 [ext4-image]" >&2; exit 2; fi
if [[ $# == 1 ]]; then disk=$(realpath "$1"); fi
cd "$(dirname "$0")/.."
bash -n kernel/local-init
python3 tests/terminal.py
mkdir -p .build
work=$(mktemp -d "$PWD/.build/check.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
cc=(clang -std=gnu11 -Wall -Wextra -Werror -Iinclude -Iinclude/kotux -Iservice)
"${cc[@]}" -fsyntax-only tests/abi.c
# Client.h normally includes the service macros after the machine layout.
"${cc[@]}" -include kotux/Services.h -fsyntax-only tests/abi.c
"${cc[@]}" tests/invalidation.c -o "$work/invalidation"
"$work/invalidation"
"${cc[@]}" tests/crc32c.c -o "$work/crc32c"
"$work/crc32c"
"${cc[@]}" -O2 tests/image.c service/image.c -o "$work/image"
"$work/image"
"$work/image" end
"$work/image" occupied
# Devices protect constant data in hardware. A Mac does it on request.
codesign -f -s - -o runtime --entitlements tests/image.entitlements "$work/image" 2>/dev/null
"$work/image" protected
"${cc[@]}" tests/clean.c -o "$work/clean"
"$work/clean" "$work"
"${cc[@]}" tests/state.c -lcompression -o "$work/state"
"$work/state"
"${cc[@]}" tests/base-ahead.c -o "$work/base-ahead"
"$work/base-ahead"
"${cc[@]}" tests/repair.c -o "$work/repair"
"$work/repair" "$work"
"${cc[@]}" -O2 tests/diskhash.c -o "$work/diskhash"
"$work/diskhash" "$work"
"${cc[@]}" tests/network.c -o "$work/network"
"$work/network"
"${cc[@]}" tests/disk.c -o "$work/disk-test"
"$work/disk-test" "$work"
"${cc[@]}" tests/test-profiles.c service/resources.c -o "$work/profiles"
"${cc[@]}" tests/services.c -o "$work/services"
"${cc[@]}" tests/cpu.c client/Client.c -o "$work/cpu"
"${cc[@]}" -O2 tests/small-copies.c client/Client.c -o "$work/small-copies"
"$work/profiles"
"$work/services"
echo "PASS hardware profiles, desktop save timing, service limits, duplex and reset"
"$work/cpu"
if [[ $# == 1 ]]; then
    [[ -x .build/native/boot && -x .build/native/kotux ]] || { echo "Run scripts/build.sh native first" >&2; exit 1; }
    cp -c "$disk" "$work/test.ext4"
    .build/native/boot .build/native/kotux "$work/test.ext4"
    cp -c "$disk" "$work/copies.ext4"
    "$work/small-copies" .build/native/kotux "$work/copies.ext4"
fi
