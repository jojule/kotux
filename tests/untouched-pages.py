#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check system calls that copy from or to memory that is not mapped yet.

Run it in a disposable guest. See docs/building.md.
"""

import ctypes
import errno
import mmap
import os
import signal
import sys
import tempfile
import threading
import time
import warnings

PAGE = 4096
READ, WRITE = mmap.PROT_READ, mmap.PROT_WRITE
SHARED, PRIVATE, ANONYMOUS = mmap.MAP_SHARED, mmap.MAP_PRIVATE, mmap.MAP_ANONYMOUS
DATA = bytes(i * 7 % 251 for i in range(4 * PAGE))
RACE = 10  # seconds
SYS_FUTEX, WAIT, WAKE_OP = 98, 128, 128 | 5  # arm64, private futexes

libc = ctypes.CDLL(None, use_errno=True)
libc.mmap.restype = ctypes.c_void_p
libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
for name in ('read', 'write', 'pread'):
    getattr(libc, name).restype = ctypes.c_ssize_t
    getattr(libc, name).argtypes = [ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t]
libc.pread.argtypes += [ctypes.c_long]
libc.open.argtypes = [ctypes.c_void_p, ctypes.c_int]
libc.madvise.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]


def fresh(fd=-1, flags=PRIVATE | ANONYMOUS, protection=READ | WRITE, size=len(DATA)):
    """Map memory without touching it."""
    address = libc.mmap(None, size, protection, flags, fd, 0)
    assert address != ctypes.c_void_p(-1).value, os.strerror(ctypes.get_errno())
    return address


def file(folder, data=DATA):
    f = tempfile.TemporaryFile(dir=folder)
    f.write(data)
    f.flush()
    f.seek(0)
    return f.fileno(), f


def write_own_page(folder, flags):
    for start, size in ((0, len(DATA)), (0, 100), (PAGE - 3, 7), (5, 2 * PAGE)):
        fd, keep = file(folder)
        os.lseek(fd, start, 0)
        assert libc.write(fd, fresh(fd, flags) + start, size) == size
        assert os.pread(fd, len(DATA) + 1, 0) == DATA


def write_shifted_page(folder, flags):
    fd, keep = file(folder)
    os.lseek(fd, 1, 0)
    assert libc.write(fd, fresh(fd, flags) + PAGE, PAGE - 1) == PAGE - 1
    assert os.pread(fd, len(DATA) + 1, 0) == DATA[:1] + DATA[PAGE:2 * PAGE - 1] + DATA[PAGE:]


def write_other_file(folder, flags):
    source, keep = file(folder)
    fd, keep_too = file(folder, b'')
    assert libc.write(fd, fresh(source, flags), len(DATA)) == len(DATA)
    assert os.pread(fd, len(DATA) + 1, 0) == DATA


def read_into(folder, flags):
    source, keep = file(folder)
    if flags & ANONYMOUS:
        address = fresh()
    else:
        target, keep_too = file(folder, bytes(len(DATA)))
        address = fresh(target, flags)
    assert libc.read(source, address, len(DATA)) == len(DATA)
    assert ctypes.string_at(address, len(DATA)) == DATA


def pipe(folder, flags):
    source, keep = file(folder)
    r, w = os.pipe()
    assert libc.write(w, fresh(source, flags), len(DATA)) == len(DATA)
    address = fresh()
    assert libc.read(r, address, len(DATA)) == len(DATA)
    assert ctypes.string_at(address, len(DATA)) == DATA


def path(folder, flags):
    name = b'/proc/self/status\0'
    source, keep = file(folder, bytes(PAGE - 9) + name + bytes(3 * PAGE))
    assert libc.open(fresh(source, flags) + PAGE - 9, os.O_RDONLY) >= 0


def futex(folder, flags):
    source, keep = file(folder, b'\1\0\0\0' * (len(DATA) // 4))
    zero = ctypes.c_long(0)
    assert libc.syscall(SYS_FUTEX, ctypes.c_void_p(fresh(source, flags)), WAIT, 2, None, None, 0) == -1
    assert ctypes.get_errno() == errno.EAGAIN
    address = fresh(source, flags)  # add 4 to the second word, wake nobody
    assert libc.syscall(SYS_FUTEX, ctypes.c_void_p(fresh()), WAKE_OP, 1, zero, ctypes.c_void_p(address), 1 << 28 | 4 << 12) == 0
    assert ctypes.c_uint32.from_address(address).value == 5


def refuse(folder, flags):
    for protection in (mmap.PROT_NONE if hasattr(mmap, 'PROT_NONE') else 0, READ):
        source, keep = file(folder)
        assert libc.read(source, fresh(protection=protection), PAGE) == -1
        assert ctypes.get_errno() == errno.EFAULT
    fd, keep = file(folder)
    assert libc.write(fd, fresh(protection=0), PAGE) == -1 and ctypes.get_errno() == errno.EFAULT
    assert os.pread(fd, len(DATA) + 1, 0) == DATA


def race(folder, other):
    """Copy to and from private memory while another thread takes pages away.

    Read a cached file. Linux may end a read of /dev/zero early for a signal.
    """
    size, end, short = 4 << 20, time.monotonic() + RACE, []
    source, keep = file(folder, bytes(size))
    full = [size] * 2

    def copy(address):
        with tempfile.TemporaryFile(dir=folder) as f:
            while time.monotonic() < end and not short:
                done = [libc.pread(source, address, size, 0), libc.write(f.fileno(), address, size)]
                if done != full:
                    short.append((done, ctypes.get_errno()))
                f.seek(0)

    areas = [fresh(size=size) for _ in range(3)]
    threads = [threading.Thread(target=copy, args=(a,)) for a in areas]
    for t in threads:
        t.start()
    while time.monotonic() < end:
        other(areas, size)
    for t in threads:
        t.join()
    assert not short, short


def fork(areas, size):
    child = os.fork()
    if not child:
        os._exit(0)
    os.waitpid(child, 0)


def drop(areas, size):
    for address in areas:
        libc.madvise(address, size, mmap.MADV_DONTNEED)


def run(test, folder, flags, limit=10):
    child = os.fork()
    if not child:
        code = 1
        try:
            test(folder, flags)
            code = 0
        except BaseException as error:
            print(repr(error), 'line', error.__traceback__.tb_next and error.__traceback__.tb_next.tb_lineno, flush=True)
        os._exit(code)
    end = time.monotonic() + limit
    while time.monotonic() < end:
        done, status = os.waitpid(child, os.WNOHANG)
        if done:
            return 'failed' if status else None
        time.sleep(0.01)
    os.kill(child, signal.SIGKILL)
    return 'hung'


def main():
    failed = []
    cases = [(t, f) for t in (write_own_page, write_shifted_page, write_other_file, pipe, path, futex) for f in (SHARED, PRIVATE)]
    cases += [(read_into, f) for f in (SHARED, PRIVATE, PRIVATE | ANONYMOUS)] + [(refuse, 0)]
    for folder in ('.', '/dev/shm'):
        for test, flags in cases:
            result = run(test, folder, flags)
            if result:
                failed.append(test)
                kind = {SHARED: 'shared', PRIVATE: 'private'}.get(flags, 'anonymous')
                print('FAIL', test.__name__, folder, kind, result, flush=True)
    warnings.simplefilter('ignore', DeprecationWarning)  # a fork with threads
    for other in (fork, drop):
        result = run(race, '.', other, RACE + 50)
        if result:
            failed.append(race)
            print('FAIL race with', other.__name__, result, flush=True)
    if failed:
        sys.exit(1)
    print('PASS', 2 * len(cases) + 2, 'checks of copies from and to untouched memory')


main()
