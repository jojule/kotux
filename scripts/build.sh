#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD
cache=$root/.build
source scripts/prepare.sh
source scripts/compile.sh
[[ $(uname -m) == arm64 ]] || { echo "Apple Silicon required" >&2; exit 1; }
variant=${1:-native}
platform=${variant%-verify}
tracking=()
if [[ $platform != "$variant" ]]; then tracking=(-DKOTUX_VERIFY_DIRTY); fi
case "$platform" in
    native)
        # Kotux changes on 2026-12-29: use a stable minimum across build hosts.
        sdk=macosx
        minimum=${MACOSX_DEPLOYMENT_TARGET:-27.0}
        [[ $minimum =~ ^[0-9]+[.][0-9]+([.][0-9]+)?$ ]] || {
            echo "Invalid MACOSX_DEPLOYMENT_TARGET: $minimum" >&2
            exit 2
        }
        target=arm64-apple-macos$minimum
        ;;
    ios) sdk=iphonesimulator; target=arm64-apple-ios26.0-simulator ;;
    device) sdk=iphoneos; target=arm64-apple-ios26.0 ;;
    xrsimulator) sdk=xrsimulator; target=arm64-apple-xros26.0-simulator ;;
    xros) sdk=xros; target=arm64-apple-xros26.0 ;;
    *) echo "Usage: $0 [native|ios|device|xrsimulator|xros][-verify]" >&2; exit 2 ;;
esac
prepare
out=$kernel-objects/$platform
dest=$cache/$variant
mkdir -p "$dest"
lts_compile "$out" "$sdk" "$target"
python3 scripts/sections.py "$out/vmlinux" "$dest/kernel.a" "$out/kernel.objects"
cc=(clang -target "$target" -isysroot "$(xcrun --sdk "$sdk" --show-sdk-path)" -O2)
"${cc[@]}" -Iinclude -c client/Client.c -o "$dest/Client.o"
/usr/bin/libtool -static -o "$dest/libKotuxClient.a" "$dest/Client.o"
objs=()
for src in service/{runtime,resources,checkpoint,network,terminal,files,server,adapter,image}.c; do
    obj=$dest/$(basename "$src" .c).o
    "${cc[@]}" ${tracking[@]+"${tracking[@]}"} -Iservice -Iinclude/kotux -I"$kernel/arch/ish/include" -c "$src" -o "$obj"
    objs+=("$obj")
done
/usr/bin/libtool -static -o "$dest/libKotuxService.a" "${objs[@]}"
if [[ $platform == native ]]; then
    "${cc[@]}" -Iinclude examples/boot.c "$dest/libKotuxClient.a" -o "$dest/boot"
    link=("-Wl,-force_load,$dest/kernel.a" "$dest/libKotuxService.a" -lcompression
          -Wl,-sectalign,__DATA,__percpu_first,1000 -Wl,-sectalign,__DATA,__tracepoints,20)
    "${cc[@]}" service/main.c "${link[@]}" -o "$dest/kotux"
    if [[ ${FAULT_TESTS:-0} == 1 && $variant == native ]]; then
        "${cc[@]}" -DKOTUX_TESTING -Iservice -Iinclude/kotux -c service/checkpoint.c -o "$dest/fault.o"
        "${cc[@]}" -Iservice -Iinclude/kotux service/main.c tests/test-timers.c "$dest/fault.o" "${link[@]}" -o "$dest/kotux-fault"
        "${cc[@]}" -Iservice -Iinclude/kotux service/main.c tests/test-ping.c "${link[@]}" -o "$dest/kotux-ping"
        "${cc[@]}" -I"$kernel/arch/ish/kernel" -I"$kernel/include" tests/stack-walk.c -o "$dest/stack-walk"
        "$dest/stack-walk"
        "${cc[@]}" -I"$kernel/arch/ish/include" -I"$kernel/include" tests/cmpxchg.c -o "$dest/cmpxchg"
        "$dest/cmpxchg"
    fi
elif [[ $platform == device || $platform == ios ]]; then
    python3 -B apple/ios/link.py "$variant"
fi
