# SPDX-License-Identifier: GPL-2.0-only
# Source this after changing to the project root.
linux_release=$(<kernel/release)
ish_revision=$(<kernel/ish-revision)
linux_archive=linux-$linux_release.tar.xz
ish_archive=ish-$ish_revision.tar
downloads=$cache/downloads

fetch_sources() {
    mkdir -p "$downloads"
    if [[ ! -f "$downloads/$linux_archive" ]]; then
        curl -fL --retry 2 "https://cdn.kernel.org/pub/linux/kernel/v6.x/$linux_archive" -o "$downloads/$linux_archive.part"
        mv "$downloads/$linux_archive.part" "$downloads/$linux_archive"
    fi
    if [[ ! -f "$downloads/$ish_archive" ]]; then
        local repo=$cache/ish.git
        git init --bare -q "$repo"
        git --git-dir="$repo" fetch --depth=1 https://github.com/ish-app/linux.git "$ish_revision"
        git --git-dir="$repo" -c tar.umask=0002 archive --format=tar "$ish_revision" arch/ish COPYING LICENSES > "$downloads/$ish_archive.part"
        mv "$downloads/$ish_archive.part" "$downloads/$ish_archive"
    fi
    (cd "$downloads" && shasum -a 256 -c "$root/kernel/linux.sha256" "$root/kernel/ish.sha256")
}

prepare() {
    fetch_sources
    local hash dir layer
    hash=$(shasum -a 256 kernel/{release,ish-revision,*.sha256,series,layers,patches/*.patch,*.c,*.inc,*.h,local-init,config} include/kotux/{Display,Files,Nearby,Safe,Services}.h scripts/prepare.sh scripts/mark-changes.py | shasum -a 256 | cut -c1-16)
    kernel=$cache/linux-$linux_release-$hash
    if [[ ! -f "$kernel/.prepared" ]]; then
        dir=$(mktemp -d "$cache/unpack.XXXXXXXX")
        (
            cd "$dir"
            tar -xf "$downloads/$linux_archive" --strip-components=1
            tar -xf "$downloads/$ish_archive" arch/ish
            # Keep Git from discovering a containing checkout when applying patches.
            export GIT_CEILING_DIRECTORIES="$cache"
            while IFS= read -r layer; do
                git apply --check "$root/kernel/patches/$layer"
                git apply "$root/kernel/patches/$layer"
            done < "$root/kernel/series"
            cp "$root"/kernel/{persist.c,terminal.c,display.inc,display_frame.h,code.c,resources.c,ports.c,iosfs.c,kotux_inflate.c,kotux_inflate.h} arch/ish/kernel/
            cp "$root/include/kotux/Display.h" arch/ish/kernel/display_size.h
            cp "$root/include/kotux/Files.h" arch/ish/kernel/
            cp "$root"/kernel/{atomic,percpu}.h arch/ish/include/asm/
            mkdir -p lib/crc/ish
            cp "$root/kernel/crc32c.h" lib/crc/ish/crc32.h
            xxd -i < "$root/kernel/local-init" > arch/ish/kernel/local_init.h
            patch -f -F 0 -p1 < "$root/kernel/patches/lts.patch"
            while IFS= read -r layer; do
                patch -f -F 0 -p1 < "$root/kernel/patches/$layer"
            done < "$root/kernel/layers"
            python3 "$root/scripts/mark-changes.py"
            touch .prepared
        )
        # Rename atomically even if a different SDK prepared the same tree.
        python3 - "$dir" "$kernel" <<'PYTHON'
import errno, os, shutil, sys
src, dst = sys.argv[1:]
try:
    os.rename(src, dst)
except OSError as error:
    if error.errno not in (errno.EEXIST, errno.ENOTEMPTY) or not os.path.isfile(dst + '/.prepared'):
        raise
    shutil.rmtree(src)
PYTHON
    fi
}
