#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Run in a guest, in a folder on its disk. See docs/building.md.
"""Do direct reads and writes work with memory at any address? Linux then passes a
request to the disk driver in parts that begin and end within a sector."""

import mmap
import os
import random
import sys
import tempfile

PAGE, PAGES = 4096, 32
SIZE = PAGE * PAGES


def scattered():
    """Memory whose pages are seldom neighbours in RAM, so that each is a part of its own."""
    memory = mmap.mmap(-1, SIZE + 4 * PAGE)
    pages = list(range(PAGES + 4))
    random.shuffle(pages)
    for page in pages:
        memory[page * PAGE] = 1
    return memoryview(memory)


random.seed(1)
cases = wrong = 0
with tempfile.TemporaryDirectory(dir='.') as folder:
    path = folder + '/file'
    for shift in 0, 16, 100, 256, 512, 1008, 1024, 2064:
        for writing in True, False:
            for buffers in 1, 3:
                data, memory = os.urandom(SIZE), scattered()
                with open(path, 'wb') as file:
                    file.write(bytes(SIZE) if writing else data)
                    file.flush()
                    os.fsync(file.fileno())
                    os.posix_fadvise(file.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
                parts = [memory[shift:shift + SIZE]]
                if buffers == 3:
                    parts = [memory[shift:shift + 100], memory[PAGE + shift:shift + SIZE],
                             memory[SIZE + 2 * PAGE + 200:SIZE + 3 * PAGE + 100]]
                at = 0
                for part in parts if writing else []:
                    part[:] = data[at:at + len(part)]
                    at += len(part)
                fd = os.open(path, os.O_RDWR | os.O_DIRECT)
                moved = os.pwritev(fd, parts, 0) if writing else os.preadv(fd, parts, 0)
                os.close(fd)
                with open(path, 'rb') as file:
                    result = file.read() if writing else b''.join(parts)
                cases += 1
                if moved != SIZE or result != data:
                    wrong += 1
                    at = next((i for i in range(SIZE) if result[i] != data[i]), None)
                    print(f'{"write" if writing else "read"}, {buffers} buffers at page offset {shift}: '
                          f'{moved} bytes, the first wrong one is {at}')

print(f'{wrong} of {cases} cases are wrong.')
if wrong:
    sys.exit('FAIL')
print('PASS')
