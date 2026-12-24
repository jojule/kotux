#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check that Linux keeps what a program writes to a clean, writable page.

MADV_FREE and a read from swap leave such pages. As root, also test with a
swap file in the current folder. Run it in a disposable guest.
"""

import ctypes
import mmap
import os
import struct
import sys
import tempfile

PAGE, COUNT = 4096, 2000
SIZE = PAGE * COUNT
READ, WRITE = mmap.PROT_READ, mmap.PROT_WRITE
PRIVATE, SHARED = mmap.MAP_PRIVATE, mmap.MAP_SHARED
MADV_PAGEOUT = 21
SYS_FUTEX, WAKE_OP = 98, 128 | 5  # arm64, private futex

libc = ctypes.CDLL(None, use_errno=True)
libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]


def fresh(kind=PRIVATE):
    return mmap.mmap(-1, SIZE, kind | mmap.MAP_ANONYMOUS)


def address(m):
    return ctypes.addressof(ctypes.c_char.from_buffer(m))


def fill(m, value):
    for i in range(0, SIZE, PAGE):
        struct.pack_into('<I', m, i, value)


def count(m, value):
    return sum(struct.unpack_from('<I', m, i)[0] == value for i in range(0, SIZE, PAGE))


def reclaim(m):
    m.madvise(MADV_PAGEOUT)


def lazily_freed():
    m = fresh()
    fill(m, 1)
    m.madvise(mmap.MADV_FREE)
    return m


def unused():
    """Without a write Linux may drop the pages. Otherwise this proves nothing."""
    m = lazily_freed()
    reclaim(m)
    return count(m, 0)


def store():
    m = lazily_freed()
    fill(m, 2)
    reclaim(m)
    return count(m, 2)


def system_call():
    m = lazily_freed()
    with tempfile.TemporaryFile() as f:
        f.write(struct.pack('<I', 2) * (SIZE // 4))
        f.seek(0)
        assert f.readinto(m) == SIZE
    reclaim(m)
    return count(m, 2)


def futex():
    m = lazily_freed()
    other, zero = ctypes.c_uint32(0), ctypes.c_long(0)
    for i in range(0, SIZE, PAGE):  # add 4 to the word, wake nobody
        assert not libc.syscall(SYS_FUTEX, ctypes.byref(other), WAKE_OP, 1, zero, ctypes.c_void_p(address(m) + i), 1 << 28 | 4 << 12)
    reclaim(m)
    return count(m, 5)


def protect():
    m = lazily_freed()
    fill(m, 2)
    for protection in (READ, READ | WRITE):
        assert not libc.mprotect(address(m), SIZE, protection)
    reclaim(m)
    return count(m, 2)


def after_fork():
    m = lazily_freed()
    fill(m, 2)
    child = os.fork()
    if not child:
        fill(m, 3)
        reclaim(m)
        os._exit(count(m, 3) != COUNT)
    if os.waitpid(child, 0)[1]:
        return 0
    reclaim(m)
    return count(m, 2)


def swapped(kind):
    m = fresh(kind)
    fill(m, 1)
    for value in (2, 3):
        reclaim(m)
        assert count(m, value - 1) == COUNT, 'the first pass lost pages'
        fill(m, value)
    reclaim(m)
    return count(m, 3)


def swapped_private():
    return swapped(PRIVATE)


def swapped_shared():
    return swapped(SHARED)


def swapped_protect():
    m = fresh()
    fill(m, 1)
    reclaim(m)
    assert count(m, 1) == COUNT
    fill(m, 2)
    for protection in (READ, READ | WRITE):
        assert not libc.mprotect(address(m), SIZE, protection)
    reclaim(m)
    return count(m, 2)


def swap_on(name, size=64 << 20):
    with open(name, 'wb') as f:
        os.chmod(name, 0o600)
        f.write(bytes(size))
        f.seek(1024)
        f.write(struct.pack('<III', 1, size // PAGE - 1, 0))
        f.seek(PAGE - 10)
        f.write(b'SWAPSPACE2')
        f.flush()
        os.fsync(f.fileno())
    assert not libc.swapon(name.encode(), 0), os.strerror(ctypes.get_errno())


def main():
    tests = [unused, store, system_call, futex, protect, after_fork]
    name = None
    if not os.geteuid():
        name = tempfile.mktemp(prefix='swap-', dir=os.getcwd())
        tests += [swapped_private, swapped_shared, swapped_protect]
    failed = 0
    for test in tests:
        if test is swapped_private:
            swap_on(name)
        try:
            kept = test()
        except AssertionError as error:
            kept = repr(error)
        if kept != COUNT:
            failed += 1
            print('FAIL', test.__name__, kept, 'of', COUNT, 'pages are right', flush=True)
    if name:
        libc.swapoff(name.encode())
        os.unlink(name)
    if failed:
        sys.exit(1)
    print('PASS', len(tests), 'checks of writes to clean pages', '' if name else '(without swap, which needs root)')


main()
