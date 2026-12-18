#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check real extension pairs, including mismatched and relabeled manifests."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
installer = root / 'apple/ios/artifact.py'
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('variant', choices=['ios', 'device'])
variant = parser.parse_args().variant
platform = 'iphoneos' if variant == 'device' else 'iphonesimulator'
normal = root / '.build' / variant / 'extension'
checked = root / '.build' / (variant + '-verify') / 'extension'


def install(source, mode, config, error=None):
    with tempfile.TemporaryDirectory() as dest:
        env = dict(os.environ, KOTUX_ARTIFACT_DIR=str(source), CONFIGURATION=config,
                   PLATFORM_NAME=platform, TARGET_BUILD_DIR=dest, EXECUTABLE_PATH='LinuxKernel')
        env.pop('KOTUX_VERIFY_DIRTY', None)
        if mode:
            env['KOTUX_VERIFY_DIRTY'] = 'YES'
        result = subprocess.run([sys.executable, '-B', installer], env=env,
                                capture_output=True, text=True)
        output = Path(dest) / 'LinuxKernel'
        if error:
            assert result.returncode and error in result.stderr, result.stderr
            assert not output.exists()
        else:
            assert result.returncode == 0, result.stderr
            assert output.read_bytes() == (source / 'LinuxKernel').read_bytes()


install(normal, False, 'Release')
install(checked, True, 'Debug')
install(checked, False, 'Debug', 'verify_dirty mismatch')
install(normal, True, 'Debug', 'verify_dirty mismatch')
for config in ('Release', 'Beta'):
    install(checked, True, config, 'requires Debug')
with tempfile.TemporaryDirectory() as tmp:
    pair = Path(tmp) / 'extension'
    shutil.copytree(checked, pair)
    manifest = pair / 'Kotux.json'
    info = json.loads(manifest.read_text())
    info.pop('verify_dirty')
    manifest.write_text(json.dumps(info))
    install(pair, False, 'Release', 'JSON boolean')
    manifest.write_text(json.dumps(dict(info, verify_dirty=0)))
    install(pair, False, 'Release', 'JSON boolean')
    manifest.write_text(json.dumps(dict(info, verify_dirty=False)))
    install(pair, False, 'Release', 'marker mismatch')
print('PASS', platform, 'installation, Debug guard, manifest type and binary mode')
