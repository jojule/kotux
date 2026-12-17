# Building Kotux

Use an Apple Silicon Mac with Xcode, command line tools, the target SDKs,
Python 3, Git, LLVM 22 and GNU Make 4. The platform targets use ARM64 and
the mobile deployment target is 26.0. Choose a full Xcode installation with
DEVELOPER_DIR when multiple installations are present.

```sh
git clone https://github.com/jojule/kotux.git
cd kotux
export LLVM_BIN=/opt/homebrew/opt/llvm/bin
export GMAKE=gmake
export JOBS=8
scripts/build.sh native
scripts/test.sh
```

| Argument | SDK | Output under .build/ |
| --- | --- | --- |
| native | macosx | native/kotux and native/boot plus archives |
| ios | iphonesimulator | ios/ |
| device | iphoneos for phones and tablets | device/ |
| xrsimulator | xrsimulator | xrsimulator/ |
| xros | xros | xros/ |

Each directory contains kernel.a, libKotuxService.a and libKotuxClient.a.
Append `-profile` to build a service that checks the dirty map against a
full scan. `FAULT_TESTS=1 scripts/build.sh native` also produces separate
fault and disconnected-socket test executables. These variants are for
development. Build one variant of a given SDK at a time.

## iPhone and iPad extensions

Run `scripts/build.sh device` for a phone or tablet, or `scripts/build.sh ios`
for the simulator. These commands also compile the Swift entry point and
link the complete ARM64 ExtensionFoundation executable. No parent application,
developer account or signing key is needed. Use a clean Git checkout or an
extracted source release carrying the original `.revision`.

The two files in `.build/device/extension/` (or `.build/ios/extension/`)
travel together. `LinuxKernel` is unsigned. `Kotux.json` records its SHA-256,
Mach-O UUID, platform, profile mode, version, commit, Linux release and wire
ABI. Local edits to a Git checkout mark the commit dirty. Keep the matching
`LinuxKernel.appex.dSYM` in the parent directory with the private build
records. See [embedding](embedding.md) for signing and installation.

## Source inputs

The first build fetches the release in [kernel/release](../kernel/release)
from cdn.kernel.org and the commit in [ish-revision](../kernel/ish-revision)
from ish-app/linux. It checks SHA-256 for both archives on every build.
The iSH tar is produced with Git archive, tar.umask 0002, and paths
arch/ish, COPYING and LICENSES. Supply these two files in .build/downloads/
for an offline build. See [releases](releases.md).

[scripts/prepare.sh](../scripts/prepare.sh) extracts a fresh kernel,
applies the architecture patches in [series](../kernel/series), copies the
drivers and guest supervisor, then applies lts.patch.
[mark-changes.py](../scripts/mark-changes.py) adds the patch dates to
the affected files while preserving upstream notices. [AUTHORS](../AUTHORS)
identifies the additional iSH sources carried in the patches. The cache
key covers these preparation inputs. Kbuild uses the shared configuration
and separate SDK object directories. The build checks the kernel version,
CPU limit and required features. [sections.py](../scripts/sections.py)
renames writable sections of Linux objects before linking. Host objects
keep ordinary Darwin sections. Rebuild in a fresh directory when changing
toolchains. Build paths must be usable by Kbuild, including no spaces.

## Check an actual boot

Use a halted, disposable, sparse ext4 file on APFS with /bin/bash and its
ARM64 loader. Use a whole filesystem without a partition table, 2–32 GiB,
a multiple of 1 MiB. Keep the directory writable and allow room for clones.
The test clones the file before opening it.

```sh
scripts/test.sh /absolute/path/to/test.ext4
```

The probe starts a service, checks status, accepts the mappings and audio
offer, then requests execute access to the initial PC. It can return a page
fault to Linux and retry. It prints the first instruction and closes the
connection. Running guest commands, suspending and resuming require a
virtual CPU. Do not use the probe on valuable data.
