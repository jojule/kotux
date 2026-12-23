#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check that the Mac holds a port for each UDP port that a guest binds.

Run serve on the Mac and check in a disposable guest. See docs/building.md.
"""

import ctypes
import errno
import os
import socket
import subprocess
import sys

ANY, GUEST, LOOPBACK = '0.0.0.0', '10.0.0.1', '127.0.0.1'
PORT = 3123


def serve(address):
    """Tell the guest which port of this Mac each of its datagrams came from."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
        udp.bind((address, 0))
        print(*udp.getsockname(), flush=True)
        while True:
            token, sender = udp.recvfrom(8)
            if sender[0] == address:
                udp.sendto(token + b'%d' % sender[1], sender)


def bind(address, port=PORT, share=1):
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.settimeout(1)
    udp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, share)
    try:
        udp.bind((address, port))
    except OSError:
        udp.close()
        raise
    return udp


def ask(udp, mac):
    """Return the port that the Mac used for udp. There is no answer if the
    Mac holds no port for it."""
    token = os.urandom(8)
    for _ in range(5):
        udp.sendto(token, mac)
        try:
            answer = udp.recv(64)
        except socket.timeout:
            continue
        if answer.startswith(token):
            return int(answer[8:])
    raise RuntimeError(f'No answer for {udp.getsockname()}')


def disconnect(udp):
    unspecified = bytes(16)
    if ctypes.CDLL(None).connect(udp.fileno(), unspecified, len(unspecified)):
        raise RuntimeError('Cannot disconnect')


def crowded_slot(mac):
    """Linux looks for conflicts in another way when a hash slot has more than
    ten sockets. Ports 4096 apart share a slot in guests of up to 8 GiB."""
    sockets = [bind(GUEST, PORT + 4096 * i) for i in range(14)]
    for udp in sockets:
        ask(udp, mac)
    for udp in sockets:
        udp.close()

    sockets = [bind(LOOPBACK) for _ in range(14)]
    try:
        bind(LOOPBACK, share=0)
    except OSError as error:
        assert error.errno == errno.EADDRINUSE, error
    else:
        raise RuntimeError('Bound a port that is in use')
    for udp in sockets:
        udp.close()


def connected(mac):
    """A socket that connects leaves the port to those that share it."""
    for target, user in ((LOOPBACK, 9), 1), (mac, 0):
        pair = bind(ANY), bind(ANY)
        pair[0].connect(target)
        assert ask(pair[user], mac) == PORT
        pair[1 - user].close()
        assert ask(pair[user], mac) == PORT
        pair[user].close()

    first = bind(ANY)
    first.connect((LOOPBACK, 9))
    second = bind(LOOPBACK)
    disconnect(first)
    second.close()
    assert ask(first, mac) == PORT
    first.connect(mac)
    assert ask(first, mac) == PORT
    first.close()


def interface_down(mac):
    """A socket keeps its port while the network interface is down."""
    udp = bind(ANY)
    for command in ('link set golp down', 'link set golp up',
                    'route add default dev golp scope link'):
        subprocess.run(['ip', *command.split()], check=True)
    assert ask(udp, mac) == PORT
    udp.close()


def check(mac):
    steps = [crowded_slot, connected]
    if os.geteuid() == 0:
        steps.append(interface_down)
    for step in steps:
        step(mac)
        print('ok', step.__name__, flush=True)
    print('PASS', len(steps), 'UDP listener checks')


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == 'serve':
        serve(sys.argv[2])
    elif len(sys.argv) == 4 and sys.argv[1] == 'check':
        check((sys.argv[2], int(sys.argv[3])))
    else:
        raise SystemExit('Usage: udp-listeners.py serve ADDRESS | check ADDRESS PORT')
