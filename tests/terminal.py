#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the supervisor's terminal redirections without booting a guest."""
import os
from pathlib import Path
import subprocess

# Use an actual PTY in place of the guest slot, leaving the redirections intact.
init = Path(__file__).resolve().parents[1] / 'kernel/local-init'
redirect, = (line.strip() for line in init.read_text().splitlines() if '/dev/ttyP$slot' in line)
script = 'exec ' + redirect.replace('/dev/ttyP$slot', '$1') + r"""
printf 'payload\n' | {
    IFS= read -r data && [[ "$data" == payload ]] &&
    IFS= read -r key <&2 && [[ "$key" == q ]]
}
"""

master, slave = os.openpty()
try:
    os.write(master, b'q\n')
    subprocess.run(['/bin/bash', '-c', script, 'terminal', os.ttyname(slave)],
                   timeout=5, check=True)
finally:
    os.close(slave)
    os.close(master)
print('PASS terminal input on stderr with piped stdin')
