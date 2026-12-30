#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build the unsigned Apple silicon service from a trusted Kotux source release."""
import argparse
import difflib
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile


def require(condition, message):
    if not condition:
        raise SystemExit(f"Mac release: {message}")


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def legacy_target(root):
    # These two releases used the build machine's OS version. Ship the
    # exact build change with the binary without replacing either archive.
    script = root / "scripts/build.sh"
    before = script.read_text()
    old = "arm64-apple-macos$(sw_vers -productVersion | cut -d. -f1-2)"
    require(before.count(old) == 1, "unexpected legacy build script")
    after = before.replace(old, "arm64-apple-macos27.0").replace(
        "#!/bin/bash\n", "#!/bin/bash\n# Kotux changes on 2026-12-29: target macOS 27.0 for the release binary.\n", 1)
    script.write_text(after)
    return "".join(difflib.unified_diff(before.splitlines(True), after.splitlines(True),
                                        "a/scripts/build.sh", "b/scripts/build.sh")).encode()


def inspect(binary):
    def tool(*args):
        return subprocess.check_output(["xcrun", *args, binary], text=True)
    load = tool("vtool", "-show-build")
    require(re.search(r"platform\s+MACOS\s+minos\s+27\.0\s+", load), "expected macOS 27.0")
    match = re.fullmatch(r"UUID: ([0-9A-Fa-f-]{36}) \(arm64\) .*", tool("dwarfdump", "--uuid").strip())
    require(match, "expected a single ARM64 executable")
    markers = set(tool("nm", "-gjU").splitlines()) & {"_kotux_ram_map", "_kotux_ram_verify"}
    require(markers == {"_kotux_ram_map"}, "expected normal RAM tracking")
    return match[1].upper()


def package(root, source, output, patch):
    version, commit = source["version"], source["commit"]
    native = root / ".build/native/kotux"
    uuid = inspect(native)
    # Keep the runnable, linker-signed native executable intact.
    binary = root / ".build/unsigned-kotux"
    shutil.copy2(native, binary)
    subprocess.run(["codesign", "--remove-signature", binary], check=True)
    commands = subprocess.check_output(["xcrun", "otool", "-l", binary], text=True)
    require("LC_CODE_SIGNATURE" not in commands and inspect(binary) == uuid, "invalid unsigned copy")
    info = dict(version=version, commit=commit, linux=source["linux"], abi=source["wire"],
                platform="macosx", minimum="27.0", verify_dirty=False, uuid=uuid,
                sha256=digest(binary), source_sha256=source["sha256"])
    if patch:
        info["patch_sha256"] = hashlib.sha256(patch).hexdigest()
    files = {"kotux": binary.read_bytes(),
             "Kotux.json": (json.dumps(info, sort_keys=True, indent=2) + "\n").encode(),
             "COPYING": (root / "LICENSES/GPL-2.0-only.txt").read_bytes()}
    if patch:
        files["macos.patch"] = patch
    patch_cmd = "patch -p1 < ../macos.patch\n" if patch else ""
    files["BUILD.md"] = f"""# Kotux {version} for Apple silicon

The standalone service requires macOS 27.0 or later and uses socket descriptor 3.
It is unsigned. Verify its SHA-256 and UUID against Kotux.json before signing a
copy for use. Preserve the original executable for any suspended sessions.

[Complete source](https://github.com/jojule/kotux/releases/download/v{version}/{source['source']})
at {commit}. See LICENSE and AUTHORS in the source archive.
Verify the archive against SHA256SUMS and the source_sha256 in Kotux.json.
With Xcode, LLVM 22 and GNU Make 4, run beside the downloaded source archive.

```sh
tar -xzf {source['source']}
cd kotux-{version}
{patch_cmd}MACOSX_DEPLOYMENT_TARGET=27.0 scripts/build.sh native
cp .build/native/kotux ./kotux-unsigned
codesign --remove-signature ./kotux-unsigned
dwarfdump --uuid ./kotux-unsigned
shasum -a 256 ./kotux-unsigned
```

Different toolchains can produce different UUIDs. For local testing, run
`codesign --force --sign - ./kotux-unsigned` on a copy.
""".encode()
    out, name = output.parent, output.name
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        path = Path(tmp) / name
        with path.open("wb") as f, gzip.GzipFile(filename="", mode="wb", fileobj=f, mtime=0) as gz:
            with tarfile.open(fileobj=gz, mode="w") as archive:
                for key, data in files.items():
                    item = tarfile.TarInfo(key)
                    item.size = len(data)
                    item.mode = 0o755 if key == "kotux" else 0o644
                    archive.addfile(item, io.BytesIO(data))
        record = f"{digest(path)}  {name}\n"
        checksum = Path(tmp) / (name + ".sha256")
        checksum.write_text(record)
        # Never overwrite a previously packaged binary or checksum.
        os.link(path, out / name)
        try:
            os.link(checksum, out / checksum.name)
        except OSError:
            (out / name).unlink()
            raise
        print(uuid, record, end="")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path, help="trusted source-release JSON beside the source tarball")
    parser.add_argument("--output", type=Path, default=Path("dist"))
    args = parser.parse_args()
    source = json.loads(args.manifest.read_text())
    version = source["version"]
    require(re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+(?:-[A-Za-z0-9.-]+)?", version), "invalid version")
    require(re.fullmatch(r"[0-9a-f]{40}", source["commit"]), "invalid revision")
    require(source["source"] == f"kotux-{version}-source.tar.gz", "wrong source name")
    archive = args.manifest.with_name(source["source"])
    require(digest(archive) == source["sha256"], "wrong source checksum")
    args.output.mkdir(exist_ok=True, parents=True)
    output = args.output / f"kotux-{version}-{source['commit'][:12]}-macosx.tar.gz"
    require(not output.exists() and not output.with_suffix(".gz.sha256").exists(),
            f"refusing to replace {output.name} or its checksum")
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run(["tar", "-xzf", archive, "-C", tmp], check=True)
        root = Path(tmp) / f"kotux-{version}"
        for name, field in [(".revision", "commit"), ("VERSION", "version"), ("kernel/release", "linux")]:
            require((root / name).read_text().strip() == source[field], f"wrong {field}")
        header = (root / "include/kotux/Machine.h").read_text()
        require(re.search(r"^#define MACHINE_ABI (0x[0-9A-Fa-f]+)", header, re.M)[1] == source["wire"],
                "wrong wire ABI")
        legacy = {"d64ce1a874d8c25f8a2c245099d538e3dcf8d4e9", "bf4ea3bd6b7d7c5c823830bdecceef1ea1561cd1"}
        patch = legacy_target(root) if source["commit"] in legacy else None
        env = dict(os.environ, MACOSX_DEPLOYMENT_TARGET="27.0", FAULT_TESTS="0")
        subprocess.run(["scripts/build.sh", "native"], cwd=root, env=env, check=True)
        package(root, source, output, patch)


if __name__ == "__main__":
    main()
