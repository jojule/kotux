#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check a packaged Mac service against the source release before publication."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tarfile
import tempfile


def digest(data):
    return hashlib.sha256(data).hexdigest()


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("source", type=Path, help="trusted Kotux source manifest")
parser.add_argument("archive", type=Path, help="Mac tarball beside its .sha256 file")
args = parser.parse_args()
source = json.loads(args.source.read_text())
path = args.archive
assert path.name == f"kotux-{source['version']}-{source['commit'][:12]}-macosx.tar.gz"
assert path.with_suffix(".gz.sha256").read_text() == f"{digest(path.read_bytes())}  {path.name}\n"
with tarfile.open(path) as tar, tempfile.TemporaryDirectory() as tmp:
    expected = {"kotux", "Kotux.json", "COPYING", "BUILD.md"}
    assert all(m.isfile() for m in tar)
    info = json.load(tar.extractfile("Kotux.json"))
    for key in ("version", "commit", "linux"):
        assert info[key] == source[key]
    assert info["source_sha256"] == source["sha256"]
    assert info["abi"] == source["wire"] and info["verify_dirty"] is False
    assert info["minimum"] == "27.0" and info["platform"] == "macosx"
    if "patch_sha256" in info:
        expected.add("macos.patch")
        assert digest(tar.extractfile("macos.patch").read()) == info["patch_sha256"]
    assert sorted(tar.getnames()) == sorted(expected)
    assert source["source"].encode() in tar.extractfile("BUILD.md").read()
    assert tar.getmember("kotux").mode == 0o755
    binary = Path(tmp) / "kotux"
    binary.write_bytes(tar.extractfile("kotux").read())
    binary.chmod(0o755)
    assert digest(binary.read_bytes()) == info["sha256"]

    def tool(*args):
        return subprocess.check_output(["xcrun", *args, binary], text=True)

    assert "LC_CODE_SIGNATURE" not in tool("otool", "-l")
    assert re.search(r"platform\s+MACOS\s+minos\s+27\.0\s+", tool("vtool", "-show-build"))
    assert tool("lipo", "-archs").strip() == "arm64"
    assert tool("dwarfdump", "--uuid").split()[1] == info["uuid"]
    subprocess.run(["codesign", "--force", "--sign", "-", binary], check=True)
    subprocess.run(["codesign", "--verify", "--strict", binary], check=True)
    assert tool("dwarfdump", "--uuid").split()[1] == info["uuid"]
    print("PASS unsigned Mac service and locally signed copy", info["version"], info["uuid"])
