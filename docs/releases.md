# Releases and compatibility

Kotux uses semantic versioning independently of Linux. [VERSION](../VERSION)
is the project version. The current stable release is
[Kotux 1.0.7](https://github.com/jojule/kotux/releases/tag/v1.0.7).
Use the [complete source archive](https://github.com/jojule/kotux/releases/download/v1.0.7/kotux-1.0.7-source.tar.gz)
for an offline build. It includes the pinned Linux and iSH archives.

Kotux 1.0.7 fixes four errors that could make a guest or a program fail. Use it
instead of 1.0.6.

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

These changes came with 1.0.6:

- **Disk writes.** The first disk write after an automatic save no longer waits
  while APFS copies the block map of the disk image. That took longer the more
  pieces the image had. See [disk images](checkpoints.md#disk-images).
- **Automatic saves.** A command that starts after a pause can finish before the
  next save, which waits for at most one second. See
  [bursts of guest work](checkpoints.md#bursts-of-guest-work).
- **Memory.** A host thread of its own flushes guest RAM, also while Linux
  writes out its files. Otherwise a guest under heavy load could wait for storage
  for a long time on a device with a short list of changed areas. See
  [checkpoints](checkpoints.md).
- **Atomic operations.** Locks and atomic operations use the host CPU's own
  instructions, and per-CPU data plain memory accesses. Long loops in the kernel
  deliver interrupts.

The [changelog](../CHANGELOG.md) also lists the fixes in 1.0.5 for crashes after
a restore and for networking.

Existing Machine ABI 1.0 clients work unchanged. Halted disks can boot on
1.0.7. Resume a suspended machine with its original executable, save work and
shut down before switching to the new executable.

For macOS, [build the native service from source](building.md#macos-service).
The prebuilt downloads are unsigned extensions for iPhone, iPad and the
ARM64 iOS Simulator. The [experimental visionOS adapter](embedding.md#native-visionos)
builds from source and runs in the host process.

| Property | Release v1.0.7 | What it identifies |
| --- | --- | --- |
| Project release | 1.0.7 | Versioned source and documented client contract |
| Upstream Linux | 6.18.68 | Guest kernel baseline, independently upgraded |
| [Kotux Machine ABI](machine-interface.md) | 1.0 | Interface for virtual CPUs, guest memory and virtual devices |
| Checkpoint format | 7 | Record layout. Publication marker format is 3 |
| Build identity | Mach-O UUID | Exact linked kernel executable or framework for a platform |
| Source identity | Git commit and SHA-256 | Commit and checksum of the complete source archive |

## Extension identity

Keep each unsigned `LinuxKernel` executable with its matching `Kotux.json`.
The manifest records the source commit, target platform, executable SHA-256
and Mach-O UUID. The [release notes](https://github.com/jojule/kotux/releases/tag/v1.0.7)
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
5. After review, tag the tested commit and make the matching source and
   notices available with the release. A development build is not a tag.
