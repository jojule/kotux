# Releases and compatibility

Kotux uses semantic versioning independently of Linux. [VERSION](../VERSION)
is the project version. The current stable release is
[Kotux 1.1.1](https://github.com/jojule/kotux/releases/tag/v1.1.1).
Use the [complete source archive](https://github.com/jojule/kotux/releases/download/v1.1.1/kotux-1.1.1-source.tar.gz)
for an offline build. It includes the pinned Linux and iSH archives.

Kotux 1.1.1 keeps Machine ABI 1.0 and checkpoint format 8.

- **Restore.** After a completed suspend, Kotux can reuse the saved RAM
  and disk without scanning both in full. A crash, a failed save or a
  change to the saved files triggers verification. See
  [After a finished suspend](checkpoints.md#after-a-finished-suspend).
- **Disk repair.** Kotux defragments the disk in short rounds while Linux
  is idle. Starting or resuming a machine no longer waits for this work.
- **Mac.** The unsigned Apple silicon package targets macOS 27.0.

Kotux 1.1.0 introduced the following changes.

- **Storage and recovery.** Clients can negotiate guest RAM in 256 MiB
  files. Busy guests write less often. If a busy guest ends without a
  suspend, recent work can be lost. Suspend before closing the machine.
  Full verification checks disk blocks against their saved digests
  with four threads. See [checkpoints](checkpoints.md).
- **Applications.** A program can reserve a contiguous 341 GiB range of
  virtual addresses. This lets .NET reserve its heap with the default
  settings. The kernel also supports native zlib decompression through
  `/dev/kotux-inflate`.
- **Networking.** Port forwarding wakes on activity and handles up to 64
  active connections. Programs can finish sending a request and still
  receive the response.
- **Clients.** Existing clients can continue to use one RAM file. A client
  can opt into receiving information about nearby pages in one request.
  See the [protocol](protocol.md) and the full [changelog](../CHANGELOG.md).

Kotux 1.0.9 shortens the time in which programs stand still during a save, and
Linux and the virtual CPUs work together faster:

- **Saves.** A host thread waits for storage before a save, no longer a virtual
  CPU. On slow storage, an automatic save that would stop the guest for long is
  put off, for two minutes at most. The newest automatic save can then be two to
  three minutes old. A client must not take new generations as the only sign of
  life. A flush of the disk that Linux itself asks for still holds up a virtual
  CPU, so a guest that writes many files can still stand still for seconds on
  slow storage. See [checkpoints](checkpoints.md).
- **Disk images.** Each save breaks the disk image into more pieces, which slows
  the guest's disk down after every save. An image in 20,000 pieces or more is
  written out again when the machine starts. See
  [disk images](checkpoints.md#disk-images).
- **Hand-overs.** Both sides of the machine channel wait longer before they
  sleep, and page faults interrupt fewer CPUs. Rebuild a client to get the full
  benefit. It must not cache a refused translation. See
  [the protocol](protocol.md).

Kotux 1.0.8 fixed three errors that can cost work. Don't use earlier versions:

- **Suspended guests that could not be restored.** On a busy device, a suspend
  could report success although its files did not match. The next start then went
  back to the save before. This error came with 1.0.5.
- **Guests that hung for good.** After a stall of more than 21 seconds, Linux's
  report about it could go on forever. All earlier versions have this error.
- **Memory that was thrown away.** When memory ran short, Linux could drop pages
  that a program had written to after `madvise(MADV_FREE)` or a read from swap.
  All earlier versions have this error. See
  [the test](building.md#check-writes-to-clean-pages).

Kotux 1.0.7 fixed four errors that could make a guest or a program fail:

- **Locks.** An unlock and a later lock on the same CPU no longer ordered
  everything that Linux relies on. No failure is known from it, but the ARM
  architecture allows rare ones. This error came with 1.0.6. See
  [memory ordering](architecture.md#atomic-operations-and-memory-ordering).
- **Writing a file from its own mapping.** A program that wrote a page of a file
  from a mapping of the same page, before it had touched it, hung forever.
- **System calls that lose a page.** A system call that copied data to or from
  the program's memory could stop halfway or fail with `EFAULT` when another
  thread forked or dropped the page at that moment. See
  [the test for both](building.md#check-copies-from-and-to-untouched-memory).
- **Signals.** A signal cleared memory on the stack that Linux leaves alone. With
  libffi 3.4, Python could then call a C function with zeros instead of its
  arguments, and a write to an open file failed with `EBADF`. See
  [the signal frame test](building.md#check-the-signal-frame).

The [changelog](../CHANGELOG.md) also lists the faster work after a pause in
1.0.6, and the fixes in 1.0.5 for crashes after a restore and for networking.

Existing Machine ABI 1.0 clients work unchanged. Halted disks can boot on
1.1.1. Resume a suspended machine with its original executable, save work and
shut down before switching to the new executable.

For macOS, [build the native service from source](building.md#macos-service)
or use the unsigned `macosx` package when available. The `iphoneos` and
`iphonesimulator` packages contain the extensions for iPhone, iPad and the
ARM64 iOS Simulator. The [experimental visionOS adapter](embedding.md#native-visionos)
builds from source and runs in the host process.

| Property | Release v1.1.1 | What it identifies |
| --- | --- | --- |
| Project release | 1.1.1 | Versioned source and documented client contract |
| Upstream Linux | 6.18.68 | Guest kernel baseline, independently upgraded |
| [Kotux Machine ABI](machine-interface.md) | 1.0 | Interface for virtual CPUs, guest memory and virtual devices |
| Checkpoint format | 8 | Record layout. Publication marker format is 3 |
| Build identity | Mach-O UUID | Exact linked kernel executable or framework for a platform |
| Source identity | Git commit and SHA-256 | Commit and checksum of the complete source archive |

## Extension identity

Keep each unsigned `LinuxKernel` extension or Mac `kotux` executable with
its matching `Kotux.json`.
The manifest records the source commit, target platform, executable SHA-256
and Mach-O UUID. The [release notes](https://github.com/jojule/kotux/releases/tag/v1.1.1)
list the UUID for each download.

## Change policy

Release infrequently. Batch reviewed changes when there is a reason to
replace a kernel. Security or data integrity fixes can justify an earlier
release. A project patch update is for compatible fixes, a minor update
adds compatible features and a major update permits breaking changes.
An upstream kernel update alone does not dictate a project version.

Keep wire operation numbers, field widths, enum values, alignment, meanings
and bounds stable throughout Kotux Machine ABI 1.x. Negotiate optional features
and define safe behavior when the provider is absent. A breaking change needs a
new major ABI and a distinct wire identifier. The 1.0 wire identifier is
0x54580105. Never infer checkpoint compatibility from ABI compatibility,
Linux version, project version or matching source.

## Repository setup

When making the repository public, enable Issues and
[private vulnerability reporting](https://docs.github.com/en/code-security/how-tos/report-and-fix-vulnerabilities/configure-vulnerability-reporting/configure-for-a-repository).
Verify that the form linked from [Security](../SECURITY.md) opens for a
signed-in contributor without write access and that the maintainer has
notifications enabled. Check the website's source links against the
published branch.

## Source and build records

1. Select the version and verify Linux, iSH, patches, license notices and
   hashes. Build all target SDKs from a clean checkout. Run the tests and
   record hardware, OS, toolchain, configuration and observed limitations.
2. From the clean commit with both cached inputs, run
   `scripts/source-release.py`. It produces a source tarball and JSON
   manifest in dist/. The archive contains the tracked tree and the two
   upstream archives in .build/downloads/. Rebuild a freshly unpacked copy
   offline. Verify the archive digest against the manifest.
3. Record the UUID from `dwarfdump --uuid` on each final linked kernel
   image, together with its SDK, architecture, flags, build tools, source
   manifest and any additional source or build instructions required by
   that distribution. The source manifest alone cannot name a future
   binary. Keep the exact executable, matching symbols and source together.
4. For iOS, keep the exact unsigned extension pair and its matching dSYM.
   A GitHub Release can carry the pair as a single archive together with
   the source archive and source manifest. For example, from a clean build:

   ```sh
   name=kotux-$(cat VERSION)-$(git rev-parse --short=12 HEAD)-iphoneos
   tar -czf "dist/$name.tar.gz" -C .build/device/extension LinuxKernel Kotux.json
   shasum -a 256 "dist/$name.tar.gz" > "dist/$name.tar.gz.sha256"
   ```

   Keep signing assets and app-specific data outside the release. Verify
   the package checksum from a trusted source before importing a binary.
5. Build the unsigned Mac service from the same trusted source manifest
   and its adjacent archive. Run these commands from the packaging checkout.

   ```sh
   version=$(cat VERSION)
   manifest=dist/kotux-$version.json
   python3 -B scripts/macos-release.py "$manifest"
   python3 -B tests/macos-release.py "$manifest" dist/kotux-"$version"-*-macosx.tar.gz
   ```

   Include the Mac tarball and its `.sha256` file with the other platforms.
   Add the tarball digest to SHA256SUMS for new releases. Keep existing
   tags, source archives and checksums intact when adding a Mac package
   to 1.0.9 or 1.1.0. Use that release's source manifest and publish the
   separate checksum. The packager builds in a fresh directory, targets
   macOS 27.0 and removes the linker signature from a copy. It includes
   the build instructions and any required target patch in the package.
   Verify the UUID and executable sections against any shipped helper.
6. After review, tag the tested commit and make the matching source and
   notices available with the release. A development build is not a tag.
