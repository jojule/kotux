#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Run as root in an otherwise idle guest. See docs/building.md.
"""Wake a real-time task every millisecond while another task on its CPU keeps
overwriting a large cached file with single writes."""

import os
import signal
import sys
import tempfile
import time

data = bytes(160 << 20)
os.sched_setaffinity(0, {max(os.sched_getaffinity(0))})
with tempfile.TemporaryFile(dir='.') as file:
    os.pwrite(file.fileno(), data, 0)
    writer = os.fork()
    while not writer:
        os.pwrite(file.fileno(), data, 0)
    late = []
    try:
        os.sched_setscheduler(0, os.SCHED_FIFO, os.sched_param(50))
        end = time.monotonic() + 5
        while time.monotonic() < end:
            start = time.monotonic()
            time.sleep(.001)
            late.append((time.monotonic() - start) * 1000 - 1)
    finally:
        os.kill(writer, signal.SIGKILL)
        os.waitpid(writer, 0)

slow = sum(delay > 5 for delay in late)
print(f'{len(late)} wakeups, {slow} over 5 ms late, longest {max(late):.1f} ms')
sys.exit(slow > len(late) / 100)
