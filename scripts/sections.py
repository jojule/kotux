#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Give Linux writable globals distinct sections in Darwin's static archive.

The load commands have fixed-width names. Neither symbol offsets nor archive
indexes change. Host objects retain normal sections and are never restored.
"""
from pathlib import Path
import struct
import sys

names = {b'__data': b'__kotux_data', b'__bss': b'__kotux_bss', b'__common': b'__kotux_common'}
# Kbuild's full paths distinguish native POSIX glue from Linux objects such
# as net/core/page_pool_user.o and fs/notify/inotify/inotify_user.o. These
# hold mutable notifier chains and sysctls that must survive a new process.
objects = iter(Path(sys.argv[3]).read_text().splitlines())
archive = bytearray(Path(sys.argv[1]).read_bytes())
assert archive[:8] == b'!<arch>\n'
offset, count = 8, 0
while offset < len(archive):
    header = archive[offset:offset+60]
    assert header[:3] == b'#1/' and header[58:60] == b'`\n'
    length = int(header[3:16])
    offset += 60
    member = archive[offset:offset+length].rstrip(b'\0')
    obj = offset + length
    size = int(header[48:58])
    offset += size + (size & 1)
    if member.startswith(b'__.SYMDEF'):
        continue
    source = Path(next(objects))
    assert source.name.encode() == member, (source, member)
    if source.match('arch/ish/kernel/*_user.o'):
        continue
    magic, cpu, _, kind, commands = struct.unpack_from('<5I', archive, obj)
    assert (magic, cpu, kind) == (0xfeedfacf, 0x100000c, 1), member
    start = obj + 32
    for _ in range(commands):
        cmd, size = struct.unpack_from('<II', archive, start)
        if cmd == 0x19:  # LC_SEGMENT_64
            sections, = struct.unpack_from('<I', archive, start+64)
            for i in range(sections):
                pos = start + 72 + 80*i
                name, seg = struct.unpack_from('<16s16s', archive, pos)
                name = name.rstrip(b'\0')
                if seg.rstrip(b'\0') == b'__DATA' and name in names:
                    struct.pack_into('<16s', archive, pos, names[name])
                    count += 1
        start += size
assert next(objects, None) is None
assert count > 100
Path(sys.argv[2]).write_bytes(archive)
