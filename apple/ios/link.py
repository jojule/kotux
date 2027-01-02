# SPDX-License-Identifier: GPL-2.0-only
"""Link an ExtensionFoundation executable without an embedding app or signing identity."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

from artifact import platforms, properties, require, root, uuid

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('variant', choices=['ios', 'device', 'ios-verify', 'device-verify'])
parser.add_argument('--test-output', type=Path, help='simulate an upgrade by linking a new simulator UUID')
args = parser.parse_args()
platform = platforms[args.variant.split('-')[0]]
verify_dirty = args.variant.endswith('-verify')
build = root / '.build' / args.variant
output = args.test_output or build / 'extension'
require(not args.test_output or platform == 'iphonesimulator', 'test UUIDs require the simulator')
target = 'arm64-apple-ios26.0' + ('-simulator' if platform == 'iphonesimulator' else '')
sdk = subprocess.check_output(['xcrun', '--sdk', platform, '--show-sdk-path'], text=True).strip()
guard = '_kotux_ram_verify' if verify_dirty else '_kotux_ram_map'
flags = ['-e', '_NSExtensionMain', '-no_adhoc_codesign', '-u', guard,
         '-force_load', build / 'kernel.a', '-force_load', build / 'libKotuxService.a', '-lcompression',
         '-sectalign', '__DATA', '__percpu_first', '1000', '-sectalign', '__DATA', '__tracepoints', '20']
if args.test_output:
    flags.append('-random_uuid')
output.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
    binary = Path(tmp) / 'LinuxKernel'
    subprocess.run(['xcrun', '--sdk', platform, 'swiftc', '-sdk', sdk, '-target', target,
                    '-parse-as-library', '-application-extension', '-O', '-g',
                    '-module-name', 'LinuxKernel', '-import-objc-header', root / 'service/Service.h',
                    root / 'apple/ios/KotuxService.swift', '-o', binary,
                    *(item for flag in flags for item in ('-Xlinker', flag))], check=True)
    symbols = binary.with_suffix('.dSYM')
    require(uuid(symbols) == uuid(binary), 'missing matching debug symbols')
    subprocess.run(['xcrun', 'strip', '-S', binary], check=True)
    info = properties(platform, verify_dirty)
    info.update(uuid=uuid(binary), sha256=hashlib.sha256(binary.read_bytes()).hexdigest())
    require(uuid(symbols) == info['uuid'], 'UUID changed while stripping debug information')
    manifest = Path(tmp) / 'Kotux.json'
    manifest.write_text(json.dumps(info, sort_keys=True, indent=2) + '\n')
    # Keep symbols outside the public binary package.
    if not args.test_output:
        dest = build / 'LinuxKernel.appex.dSYM'
        if dest.exists():
            shutil.rmtree(dest)
        symbols.rename(dest)
    binary.replace(output / binary.name)
    manifest.replace(output / manifest.name)
    print('Kotux', output, info)
