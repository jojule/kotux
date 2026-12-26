#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Run in an otherwise idle guest. See docs/building.md.
"""Does a program that never uses the disk stand still while another program on
the same CPU waits for storage?"""

import os
import signal
import sys
import tempfile
import time

SIZE = 96 << 20
os.sched_setaffinity(0, {max(os.sched_getaffinity(0))})
with tempfile.TemporaryFile(dir='.') as file:
    file.write(bytes(SIZE))
    file.flush()
    os.fsync(file.fileno())
    read, write = os.pipe()
    writer = os.fork()
    if not writer:
        os.close(read)
        # Overwrite the file, so that this program flushes the disk itself.
        spent, end, count = 0, time.monotonic() + 10, 0
        while time.monotonic() < end:
            os.pwrite(file.fileno(), os.urandom(1 << 20) * (SIZE >> 20), 0)
            start = time.monotonic()
            os.fdatasync(file.fileno())
            spent += time.monotonic() - start
            count += 1
        os.write(write, f'{spent} {count}'.encode())
        os._exit(0)
    os.close(write)
    stops = []
    while not os.waitpid(writer, os.WNOHANG)[0]:
        start = time.monotonic()
        time.sleep(.002)
        stops.append(time.monotonic() - start - .002)
    result = os.read(read, 100)
    if not result:
        sys.exit('FAIL: the writer ended early')
    spent, count = map(float, result.split())

long = [stop for stop in stops if stop > .01]
print(f'{count:.0f} flushes took {spent:.1f} s. The other program stood still for '
      f'{sum(long):.1f} s, at most {max(stops) * 1000:.0f} ms at a time.')
if sum(long) > spent / 4:
    sys.exit('FAIL')
print('PASS')
