#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check a live 5 GiB anonymous mapping across a fresh-process guest resume."""

import mmap
import os
from pathlib import Path
import signal
import struct
import subprocess
import sys
import threading
import time

STATE = Path(os.environ.get("KOTUX_HIGH_RAM_TEST_STATE", "/tmp/kotux-high-ram-resume"))
SIZE = 5 * (1 << 30)
PAGE = os.sysconf("SC_PAGESIZE")
PAGES = SIZE // PAGE
SEED = 0x51C7A4F09D3E2B68
TIMEOUT = 600


def value(page):
    return (SEED + page * 0x9E3779B97F4A7C15) & 0xFFFFFFFFFFFFFFFF


def rss_kib():
    for line in Path("/proc/self/status").read_text().splitlines():
        if line.startswith("VmRSS:"):
            return int(line.split()[1])
    raise RuntimeError("VmRSS is unavailable")


def publish(name, content):
    temporary = STATE / (name + ".new")
    temporary.write_text(content + "\n")
    temporary.replace(STATE / name)


def process_state(pid):
    try:
        fields = Path(f"/proc/{pid}/stat").read_text().split()
    except FileNotFoundError:
        return None
    return fields[2], fields[21]


def worker():
    requested = threading.Event()
    signal.signal(signal.SIGUSR1, lambda *_: requested.set())
    with mmap.mmap(-1, SIZE, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS,
                   prot=mmap.PROT_READ | mmap.PROT_WRITE) as memory:
        for page in range(PAGES):
            struct.pack_into("<Q", memory, page * PAGE, value(page))
        before = rss_kib()
        if before <= 4 * (1 << 20):
            raise RuntimeError(f"Expected more than 4 GiB resident, got {before} KiB")
        ticks = process_state(os.getpid())[1]
        publish("ready", f"pid={os.getpid()} start_ticks={ticks} pages={PAGES} rss_kib={before}")
        requested.wait()
        for page in range(PAGES):
            found = struct.unpack_from("<Q", memory, page * PAGE)[0]
            if found != value(page):
                publish("checked", f"FAIL page={page} expected={value(page):x} found={found:x}")
                return 1
        after = rss_kib()
        if after <= 4 * (1 << 20):
            publish("checked", f"FAIL post-resume RSS only {after} KiB")
            return 1
        publish("checked", f"PASS pages={PAGES} rss_before_kib={before} rss_after_kib={after}")
        return 0


def alive(pid):
    state = process_state(pid)
    return state is not None and state[0] != "Z"


def wait_for(name, pid):
    deadline = time.monotonic() + TIMEOUT
    while time.monotonic() < deadline:
        path = STATE / name
        if path.exists():
            return path.read_text().strip()
        if not alive(pid):
            break
        time.sleep(0.25)
    log = (STATE / "worker.log").read_text(errors="replace")[-2000:]
    raise RuntimeError(f"Worker failed or timed out waiting for {name}\n{log}")


def start():
    STATE.mkdir(parents=True, exist_ok=False)
    with (STATE / "worker.log").open("wb") as log:
        process = subprocess.Popen([sys.executable, __file__, "worker"],
                                   stdin=subprocess.DEVNULL, stdout=log,
                                   stderr=subprocess.STDOUT, start_new_session=True)
    (STATE / "pid").write_text(str(process.pid) + "\n")
    print(wait_for("ready", process.pid), flush=True)
    print("PASS 5 GiB anonymous mapping is ready for suspend", flush=True)


def check():
    ready = (STATE / "ready").read_text().strip()
    if (STATE / "checked").exists():
        raise RuntimeError("This memory holder has already been checked")
    pid = int((STATE / "pid").read_text())
    fields = dict(part.split("=", 1) for part in ready.split())
    state = process_state(pid)
    if int(fields["pid"]) != pid or not state or state[0] == "Z" or state[1] != fields["start_ticks"]:
        raise RuntimeError("Original memory holder is missing")
    os.kill(pid, signal.SIGUSR1)
    result = wait_for("checked", pid)
    if not result.startswith("PASS "):
        raise RuntimeError(result)
    print(result, flush=True)
    print("PASS original memory holder verified after fresh-process resume", flush=True)


if __name__ == "__main__":
    if len(sys.argv) != 2 or sys.argv[1] not in {"start", "check", "worker"}:
        raise SystemExit("Usage: high-ram-resume.py start | check")
    if sys.argv[1] == "worker":
        raise SystemExit(worker())
    if sys.argv[1] == "start":
        start()
    else:
        check()
