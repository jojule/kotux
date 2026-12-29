#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Run in a Linux guest where no other program uses /dev/kotux-inflate.
"""Compare the kernel's zlib decoder with the one in Python, then check its limits."""
import ctypes
import errno
import fcntl
import mmap
import os
import random
import struct
import sys
import threading
import time
import zlib

DEVICE = '/dev/kotux-inflate'
REQUEST = struct.Struct('=QQIIIIII')
COMMAND = 3 << 30 | REQUEST.size << 16 | ord('K') << 8 | 0xe1
LIMIT = 32 << 20
SECONDS = int(sys.argv[1]) if len(sys.argv) > 1 else 20
libc = ctypes.CDLL(None, use_errno=True)


def call(file, source, length, target, room, flags=0):
    """Return consumed, produced and Adler-32, or the error."""
    request = bytearray(REQUEST.pack(source, target, length, room, 0, 0, 0, flags))
    try:
        fcntl.ioctl(file, COMMAND, request)
    except OSError as e:
        return e.errno
    return REQUEST.unpack(request)[4:7]


class Pages:
    """Memory that ends right before a page without any access."""
    def __init__(self, size):
        self.size = (size + 4095) & ~4095
        self.map = mmap.mmap(-1, self.size + 4096)
        self.start = ctypes.addressof(ctypes.c_char.from_buffer(self.map))
        self.end = self.start + self.size
        assert not libc.mprotect(ctypes.c_void_p(self.end), 4096, 0)

    def put(self, data):
        ctypes.memmove(self.end - len(data), data, len(data))
        return self.end - len(data)


def expected(stream, room):
    """What Python's zlib says about the same stream."""
    d = zlib.decompressobj()
    try:
        data = d.decompress(stream, room + 1)
    except zlib.error:
        return None
    if len(data) > room or not d.eof:
        return None
    return data, (len(stream) - len(d.unused_data), len(data), zlib.adler32(data))


def compare(file, stream, room, source, target):
    """Both ends lie right before a protected page, so any excess would fault."""
    want = expected(stream, room)
    guard = b'\xa5' * 64
    ctypes.memmove(target.end - room - 64, guard + bytes(room), 64 + room)
    got = call(file, source.put(stream), len(stream), target.end - room, room)
    assert ctypes.string_at(target.end - room - 64, 64) == guard
    if want is None:
        assert got in (errno.EBADMSG, errno.ENOSPC, errno.EOPNOTSUPP), (got, len(stream), room)
    else:
        assert got == want[1], (got, want[1])
        assert ctypes.string_at(target.end - room, got[1]) == want[0]
    return want is not None


def samples():
    r = random.Random(1)
    words = [bytes(r.choices(b'etaoinshrdlucmfw', k=r.randint(2, 9))) for _ in range(400)]
    text = b' '.join(r.choices(words, k=120000))
    noise = r.randbytes(300000)
    far = noise[:32000] + text[:700] + noise[:32000]
    for data in (text, noise, far, bytes(500000)):
        for size in (0, 1, 2, 63, 64, 255, 4000, 40000, 65535, 65536, 65537, 131072, 300000):
            for level, bits, strategy in ((0, 15, 0), (1, 15, 0), (6, 15, 0), (9, 15, 0), (6, 9, 0),
                                          (6, 12, 0), (6, 15, zlib.Z_FIXED), (6, 15, zlib.Z_HUFFMAN_ONLY)):
                c = zlib.compressobj(level, zlib.DEFLATED, bits, 8, strategy)
                part = data[:size]
                yield part, c.compress(part) + c.flush()


def main():
    source, target = Pages(1 << 20), Pages(1 << 20)
    file = os.open(DEVICE, os.O_RDWR | os.O_CLOEXEC)
    streams = list(samples())
    for data, stream in streams:
        assert compare(file, stream, len(data), source, target)
        assert compare(file, stream + b'\x78\x9c next', len(data) + 1, source, target)
        if data:
            assert not compare(file, stream, len(data) - 1, source, target)
        assert not compare(file, stream[:-1], len(data) + 9, source, target)
    print(f'{len(streams)} streams, each with exact, spare and missing room, and cut short')

    # Damaged streams. The kernel may only accept what zlib accepts.
    r, end, tried, accepted = random.Random(2), time.monotonic() + SECONDS, 0, 0
    small = [s for s in streams if len(s[1]) < 20000]
    while time.monotonic() < end:
        data, stream = r.choice(small)
        stream = bytearray(stream)
        for _ in range(r.randint(1, 3)):
            stream[r.randrange(len(stream))] ^= 1 << r.randrange(8)
        accepted += compare(file, bytes(stream), len(data) + r.randint(0, 300), source, target)
        tried += 1
    print(f'{tried} damaged streams, {accepted} still valid')

    data = b'hello' * 20
    stream = zlib.compress(data)
    at, to = source.put(stream), target.start
    c = zlib.compressobj(zdict=b'hello')
    preset = c.compress(data) + c.flush()
    assert call(file, target.put(preset), len(preset), source.start, 100) == errno.EOPNOTSUPP
    at = source.put(stream)
    for room in range(100):
        assert call(file, at, len(stream), target.end - room, room) == errno.ENOSPC
    for error, request in (
            (errno.EINVAL, (at, 0, to, 100)), (errno.EINVAL, (at, LIMIT + 1, to, 100)),
            (errno.EINVAL, (at, len(stream), to, LIMIT + 1)), (errno.EINVAL, (at, len(stream), to, 100, 1)),
            (errno.EINVAL, (at, len(stream), at + len(stream) - 1, 100)), (errno.EINVAL, (at, len(stream), at - 99, 100)),
            (errno.EFAULT, (at, len(stream) + 1, target.end - 99, 100)), (errno.EFAULT, (source.end - 5, 6, to, 100)),
            (errno.EFAULT, (at, len(stream), target.end - 99, 100)), (errno.EFAULT, (at, len(stream), 1 << 63, 100)),
            (errno.EFAULT, (2 ** 64 - 1, 1, to, 100)), (errno.EFAULT, (0, len(stream), to, 100))):
        assert call(file, *request) == error, (error, request)
    assert not libc.mprotect(ctypes.c_void_p(target.start), 4096, mmap.PROT_READ)
    assert call(file, at, len(stream), to, 100) == errno.EFAULT
    assert not libc.mprotect(ctypes.c_void_p(target.start), 4096, mmap.PROT_READ | mmap.PROT_WRITE)
    for command, argument, error in ((COMMAND + 1, bytearray(40), errno.ENOTTY), (COMMAND, 0, errno.EFAULT)):
        try:
            fcntl.ioctl(file, command, argument)
        except OSError as e:
            assert e.errno == error
        else:
            raise AssertionError(command)
    print('limits, errors and memory without access')

    files = [file] + [os.open(DEVICE, os.O_RDWR | os.O_CLOEXEC) for _ in range(31)]
    try:
        os.open(DEVICE, os.O_RDWR)
    except OSError as e:
        assert e.errno == errno.EBUSY
    else:
        raise AssertionError('no limit')
    for f in files[4:]:
        os.close(f)
    failed = []

    def work(number):
        try:
            mine, r = (Pages(1 << 20), Pages(1 << 20)), random.Random(number)
            for _ in range(150):
                data, stream = r.choice(streams)
                assert compare(files[number // 2], stream, len(data), *mine)
        except BaseException as e:
            failed.append(repr(e))
    # Two threads share each file.
    threads = [threading.Thread(target=work, args=(i,)) for i in range(8)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert not failed, failed
    print('32 open files, 8 threads that share 4 of them')
    print('PASS')


if __name__ == '__main__':
    main()
