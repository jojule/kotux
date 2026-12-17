# SPDX-License-Identifier: GPL-2.0-only
"""Verify an unsigned Kotux binary before handing its bundle to Xcode for signing."""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

root = Path(__file__).resolve().parents[2]
platforms = {'ios': 'iphonesimulator', 'device': 'iphoneos'}


def require(condition, message):
    if not condition:
        raise SystemExit('error: Kotux extension: ' + message)


def revision():
    # Check for our own repository before consulting any containing checkout.
    if (root / '.git').exists():
        def git(*args):
            return subprocess.check_output(['git', '-C', root, *args], text=True).strip()
        return git('rev-parse', 'HEAD') + ('-dirty' if git('status', '--porcelain') else '')
    return (root / '.revision').read_text().strip()


def properties(platform, profile):
    header = (root / 'include/kotux/Machine.h').read_text()
    return dict(version=(root / 'VERSION').read_text().strip(), commit=revision(),
                linux=(root / 'kernel/release').read_text().strip(),
                abi=re.search(r'^#define MACHINE_ABI (0x[0-9a-fA-F]+)', header, re.M)[1],
                platform=platform, profile=profile)


def uuid(path):
    row = subprocess.check_output(['xcrun', 'dwarfdump', '--uuid', path], text=True)
    match = re.fullmatch(r'UUID: ([0-9A-Fa-f-]{36}) \(arm64\) .*', row.strip())
    require(match, f'expected one arm64 image in {path}')
    return match[1].upper()


def verify(folder, platform, profile):
    binary = folder / 'LinuxKernel'
    manifest = folder / 'Kotux.json'
    require(binary.is_file() and manifest.is_file(), f'missing Kotux artifact in {folder}')
    info = json.loads(manifest.read_text())
    for key, value in properties(platform, profile).items():
        require(info[key] == value, f'{key} mismatch in {manifest}, expected {value}')
    require(info['sha256'] == hashlib.sha256(binary.read_bytes()).hexdigest(),
            'binary checksum mismatch')
    require(uuid(binary) == info['uuid'], 'binary UUID mismatch')
    load = subprocess.check_output(['xcrun', 'vtool', '-show-build', binary], text=True)
    expected = 'IOS' if platform == 'iphoneos' else 'IOSSIMULATOR'
    require(re.search(r'platform\s+' + expected + r'\b', load), 'binary platform mismatch')
    return info


if __name__ == '__main__':
    env = os.environ
    folder = Path(env['KOTUX_ARTIFACT_DIR'])
    profile = env.get('KOTUX_PROFILE') == 'YES'
    require(not profile or env['CONFIGURATION'] == 'Debug', 'profiling requires Debug')
    info = verify(folder, env['PLATFORM_NAME'], profile)
    dest = Path(env['TARGET_BUILD_DIR']) / env['EXECUTABLE_PATH']
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(folder / 'LinuxKernel', dest)
    dest.chmod(0o755)
    print('Installed Kotux', info['version'], info['commit'], info['uuid'])
