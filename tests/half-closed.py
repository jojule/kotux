#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check that a forwarded connection goes on in one direction after the other has ended.

Run serve in a disposable guest and visit on the host. See docs/building.md.
"""

import hashlib
import socket
import sys
import threading
import time

PLACES = 64  # CLIENTS in service/network.c
LIMIT = 60  # HALF_OPEN in the kernel
seen = {}  # what the server has read on connections that it ended first


def read_all(connection):
    data = bytearray()
    while part := connection.recv(65536):
        data += part
    return bytes(data)


def answer(connection):
    with connection:
        head = b''
        while not head.endswith(b'\n'):
            head += connection.recv(1)
        kind, argument = head.decode().split()
        if kind == 'reply':  # after the end of the request, and after a while
            data = read_all(connection)
            time.sleep(float(argument))
            connection.sendall(hashlib.sha256(data).digest() + data)
        elif kind == 'first':  # the server ends its direction before it reads
            connection.sendall(argument.encode() * 1000)
            connection.shutdown(socket.SHUT_WR)
            seen[argument] = hashlib.sha256(read_all(connection)).hexdigest()
        elif kind == 'seen':
            for _ in range(100):
                if argument in seen:
                    break
                time.sleep(.1)
            connection.sendall(seen.get(argument, 'nothing').encode())
        else:  # never says anything, and doesn't care that nobody listens
            read_all(connection)
            time.sleep(10 * LIMIT)


def serve(port):
    with socket.create_server(('127.0.0.1', port), backlog=2 * PLACES) as server:
        print('ready', flush=True)
        while True:
            threading.Thread(target=answer, args=(server.accept()[0],), daemon=True).start()


def ask(port, line, data=b'', limit=30):
    with socket.create_connection(('127.0.0.1', port), limit) as connection:
        connection.sendall(line.encode() + b'\n' + data)
        connection.shutdown(socket.SHUT_WR)
        return read_all(connection)


def together(n, check):
    """Run check(i) in n threads and return how many were right."""
    right = []

    def run(i):
        try:
            if check(i):
                right.append(i)
        except OSError:
            pass  # closed too early, or no answer in time
    threads = [threading.Thread(target=run, args=(i,)) for i in range(n)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    return len(right)


def visit(port, places):
    def reply(i):
        data = bytes([i]) * (1 + i * 5000)
        return ask(port, f'reply {i % 4 / 2}', data) == hashlib.sha256(data).digest() + data

    def first(i):
        with socket.create_connection(('127.0.0.1', port), 30) as connection:
            connection.sendall(b'first %d\n' % (1000 + i))
            if read_all(connection) != b'%d' % (1000 + i) * 1000:
                return False
            data = bytes([i]) * (1 + i * 5000)
            for start in range(0, len(data), 50000):
                connection.sendall(data[start:start + 50000])
                time.sleep(.01)
        return ask(port, f'seen {1000 + i}') == hashlib.sha256(data).hexdigest().encode()

    def silent(_):
        start = time.monotonic()
        rest = ask(port, 'silent 0', limit=2 * LIMIT)
        return not rest and LIMIT - 5 < time.monotonic() - start < LIMIT + 15

    good = True
    for name, check in (('answers after the end of the request', reply),
                        ('requests after the end of the answer', first),
                        ('connections given up', silent),
                        ('answers in the places of those', reply)):
        right = together(places, check)
        good &= right == places
        print(f'{right} of {places} {name}', flush=True)
    print('PASS' if good else 'FAIL', 'connections that are half closed')
    return not good


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == 'serve':
        serve(int(sys.argv[2]))
    elif len(sys.argv) in (3, 4) and sys.argv[1] == 'visit':
        sys.exit(visit(int(sys.argv[2]), int(sys.argv[3]) if len(sys.argv) == 4 else PLACES))
    else:
        sys.exit(f'Usage: {sys.argv[0]} serve PORT | visit PORT [CONNECTIONS]')
