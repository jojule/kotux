#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Package a clean Git commit with the two verified offline build inputs."""
import gzip
import io
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tarfile
import tempfile

root = Path(__file__).resolve().parent.parent
os.chdir(root)


def git(*args):
    return subprocess.check_output(["git", *args], text=True).strip()


def sha256(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


if git("status", "--porcelain", "--untracked-files=all"):
    raise SystemExit("Commit all source changes before packaging.")
commit = git("rev-parse", "HEAD")
version = Path("VERSION").read_text().strip()
if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+(?:-[A-Za-z0-9.-]+)?", version):
    raise SystemExit("Expected a semantic project version.")
prefix = "kotux-" + version
epoch = int(git("show", "-s", "--format=%ct", commit))
inputs = {}
for name in ("linux", "ish"):
    expected, filename = Path("kernel", name + ".sha256").read_text().split()
    path = Path(".build/downloads", filename)
    if not path.is_file() or sha256(path) != expected:
        raise SystemExit(f"Missing or incorrect {filename}. Run scripts/build.sh native.")
    inputs[path] = expected

dest = Path("dist")
dest.mkdir(exist_ok=True)
archive = dest / (prefix + "-source.tar.gz")
with tempfile.TemporaryDirectory(dir=dest) as tmp:
    raw = Path(tmp) / "source.tar"
    subprocess.run(["git", "archive", "--format=tar", "--prefix=" + prefix + "/",
                    "-o", raw, commit], check=True)
    with tarfile.open(raw, "a") as tar:
        revision = tarfile.TarInfo(prefix + "/.revision")
        content = (commit + "\n").encode()
        revision.size = len(content)
        revision.mtime = epoch
        tar.addfile(revision, io.BytesIO(content))
        for path in inputs:
            item = tarfile.TarInfo(f"{prefix}/{path}")
            item.size = path.stat().st_size
            item.mtime = epoch
            with path.open("rb") as src:
                tar.addfile(item, src)
    with raw.open("rb") as src, (Path(tmp)/archive.name).open("wb") as out:
        with gzip.GzipFile(filename="", mode="wb", fileobj=out, mtime=0, compresslevel=1) as gz:
            for block in iter(lambda: src.read(1 << 20), b""):
                gz.write(block)
    os.replace(Path(tmp)/archive.name, archive)

machine = Path("include/kotux/Machine.h").read_text()
checkpoint = Path("service/checkpoint.c").read_text()


def number(text, name):
    return int(re.search(r"^#define " + name + r" (\d+)", text, re.M)[1])


metadata = {
    "version": version, "commit": commit, "linux": Path("kernel/release").read_text().strip(),
    "ish": Path("kernel/ish-revision").read_text().strip(),
    "abi": f"{number(machine, 'KOTUX_ABI_MAJOR')}.{number(machine, 'KOTUX_ABI_MINOR')}",
    "wire": re.search(r"^#define MACHINE_ABI (0x[0-9a-fA-F]+)", machine, re.M)[1],
    "checkpoint": number(checkpoint, "COMPRESSED_FORMAT"),
    "inputs": {p.name: digest for p, digest in inputs.items()},
    "source": archive.name, "sha256": sha256(archive),
}
manifest = dest / (prefix + ".json")
manifest.write_text(json.dumps(metadata, indent=2, sort_keys=True) + "\n")
print(manifest.read_text(), end="")
