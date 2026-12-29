# SPDX-License-Identifier: GPL-2.0-only
"""Carry patch dates into the freshly prepared source tree after all hunks apply."""
from collections import defaultdict
from datetime import date
from pathlib import Path
import re


def mark_changes(tree, kernel):
    revisions = defaultdict(set)
    layers = [*(kernel / "series").read_text().splitlines(), "lts.patch",
              *(kernel / "layers").read_text().splitlines()]
    for layer in layers:
        patch = (kernel / "patches" / layer).read_text()
        header = re.fullmatch(r"Kotux changes on ([0-9, -]+)", patch.splitlines()[0])
        targets = re.findall(r"^\+\+\+ b/(\S+)$", patch, re.M)
        if not header or not targets:
            raise ValueError(f"Missing change dates or target paths in {layer}")
        dates = {date.fromisoformat(d) for d in header[1].split(", ")}
        for name in targets:
            path = tree / name
            path.resolve().relative_to(tree)
            revisions[path].update(dates)

    for path, dates in revisions.items():
        # Keep SPDX tags and interpreter directives in their original positions.
        lines = path.read_bytes().splitlines(keepends=True)
        pos = 0
        if lines and lines[0].startswith(b"#!"):
            pos += 1
        if pos < len(lines) and b"SPDX-License-Identifier:" in lines[pos]:
            pos += 1
        stamp = "Modified by Kotux in patches dated " + ", ".join(map(str, sorted(dates))) + "."
        if path.suffix in (".c", ".h", ".S"):
            comment = f"/* {stamp} */"
        elif path.name.startswith("Makefile") or path.name in ("Kbuild", "Kconfig", "ld-version.sh", "head-object-list.txt"):
            comment = f"# {stamp}"
        else:
            raise ValueError(f"Unknown comment syntax for {path}")
        lines.insert(pos, (comment + "\n").encode("ascii"))
        path.write_bytes(b"".join(lines))


if __name__ == "__main__":
    mark_changes(Path.cwd(), Path(__file__).resolve().parents[1] / "kernel")
