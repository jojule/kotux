# SPDX-License-Identifier: GPL-2.0-only
lts_compile() {
    local out=$1 sdk=$2 target=$3
    local make=${GMAKE:-gmake} llvm=${LLVM_BIN:-/opt/homebrew/opt/llvm/bin}
    local compiler=$out/target-clang
    if [[ ! -x "$llvm/clang" || ! -x "$llvm/llvm-ar" ]] || ! command -v "$make" >/dev/null; then
        echo "Linux 6.18 requires LLVM 22 and GNU Make 4. Set LLVM_BIN and GMAKE." >&2
        return 1
    fi
    mkdir -p "$out"
    printf '#!/bin/bash\nexec %q -target %q -isysroot %q -iquote %q -iquote %q "$@"\n' \
        "$llvm/clang" "$target" "$(xcrun --sdk "$sdk" --show-sdk-path)" "$root/kernel" "$root/include/kotux" >"$compiler"
    chmod +x "$compiler"
    local args=(ARCH=ish CC="$compiler" HOSTCC=/usr/bin/clang AR="$llvm/llvm-ar" NM="$llvm/llvm-nm"
                LLVM_IAS=1 O="$out" KBUILD_BUILD_USER=kotux KBUILD_BUILD_HOST=darwin)
    if [[ ! -e "$out/.config" || kernel/config -nt "$out/.config" ]]; then
        cp kernel/config "$out/.config"
    fi
    "$make" -C "$kernel" "${args[@]}" olddefconfig
    local feature
    for feature in NAMESPACES USER_NS UTS_NS IPC_NS PID_NS NET_NS SECCOMP SECCOMP_FILTER; do
        grep -qx "CONFIG_$feature=y" "$out/.config" || {
            echo "Missing Linux sandbox support: CONFIG_$feature in $out/.config" >&2
            exit 1
        }
    done
    local limit
    limit=$(awk '/^#define KOTUX_MAX_CPUS / {print $3}' service/resources.h)
    grep -qx "CONFIG_NR_CPUS=$limit" "$out/.config" || { echo "Kernel CPU limit mismatch" >&2; exit 1; }
    for feature in ISH_VIRTUAL_DEVICES SND_PCM VIRTIO_INPUT HAS_DMA HAS_IOMEM INDIRECT_IOMEM DMA_SHARED_BUFFER DRM DRM_VKMS DRM_GEM_DMA_HELPER DRM_VIRTIO_GPU \
        INPUT_EVDEV INPUT_UINPUT DRM_VGEM SYNC_FILE OVERLAY_FS KEYS CGROUP_BPF VETH BRIDGE BRIDGE_NETFILTER NF_TABLES NF_NAT NF_CT_NETLINK PER_VMA_LOCK TRANSPARENT_HUGEPAGE; do
        grep -qx "CONFIG_$feature=y" "$out/.config" || { echo "Missing CONFIG_$feature" >&2; return 1; }
    done
    "$make" -C "$kernel" -j"${JOBS:-8}" "${args[@]}" ish-kernel
    grep -Fxq "$linux_release" "$out/include/config/kernel.release" || {
        echo "Unexpected kernel release in $out" >&2
        return 1
    }
    # Kbuild makes a thin archive. Apple's libtool creates the Darwin archive
    # consumed by sections.py, preserving the section anchors and init order.
    (cd "$out"
        "$llvm/llvm-ar" t vmlinux.a > kernel.objects
        [[ $(head -1 kernel.objects) == arch/ish/kernel/sections.o ]] || return 1
        /usr/bin/libtool -no_warning_for_no_symbols -static -o vmlinux -filelist kernel.objects
    )
}
