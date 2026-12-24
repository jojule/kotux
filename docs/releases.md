# Releases and compatibility

Kotux uses semantic versioning independently of Linux. [VERSION](../VERSION)
is the project version. The current stable release is
[Kotux 1.0.8](https://github.com/jojule/kotux/releases/tag/v1.0.8).
Use the [complete source archive](https://github.com/jojule/kotux/releases/download/v1.0.8/kotux-1.0.8-source.tar.gz)
for an offline build. It includes the pinned Linux and iSH archives.

Kotux 1.0.8 fixes three errors that can cost work. Use it instead of all earlier
versions.

- **Suspended guests that could not be restored.** On a busy device, a suspend
  could report success although its files did not match. The next start found an
  integrity failure and went back to the save before, so newer work was lost. It
  took more than 16 MiB of changed memory and a vCPU that was slow to stop. This
  error came with 1.0.5.
- **Guests that hung for good.** When a CPU was held or the guest's process was
  frozen for more than 21 seconds, Linux could report a stall and print the
  stacks of running tasks. That report could go on forever. Work since the last
  save was lost. All earlier versions have this error.
- **Memory that was thrown away.** Linux did not notice when a program wrote to a
  page that it had released with `madvise(MADV_FREE)`, or that had come back from
  swap. When memory ran short, Linux dropped the page, and the program found zeros
  or old data. Files on disk that a program changes through a shared mapping were
  not affected. All earlier versions have this error. See
  [the test](building.md#check-writes-to-clean-pages).

It also improves suspends:

- **Suspend under load.** Programs wait from the request on, so they no longer
  add work while Linux writes out its files. A client can also cancel a suspend
  while the save before it is still being published. See
  [checkpoints](checkpoints.md).
- **Clock.** When a suspended guest goes on in the same process, its clock
  continues from where the vCPUs stopped. The time to write out the last save
  used to count, and Linux could take it for a stalled CPU.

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
1.0.8. Resume a suspended machine with its original executable, save work and
shut down before switching to the new executable.

For macOS, [build the native service from source](building.md#macos-service).
The prebuilt downloads are unsigned extensions for iPhone, iPad and the
ARM64 iOS Simulator. The [experimental visionOS adapter](embedding.md#native-visionos)
builds from source and runs in the host process.

| Property | Release v1.0.8 | What it identifies |
| --- | --- | --- |
| Project release | 1.0.8 | Versioned source and documented client contract |
| Upstream Linux | 6.18.68 | Guest kernel baseline, independently upgraded |
| [Kotux Machine ABI](machine-interface.md) | 1.0 | Interface for virtual CPUs, guest memory and virtual devices |
| Checkpoint format | 7 | Record layout. Publication marker format is 3 |
| Build identity | Mach-O UUID | Exact linked kernel executable or framework for a platform |
| Source identity | Git commit and SHA-256 | Commit and checksum of the complete source archive |

## Extension identity

Keep each unsigned `LinuxKernel` executable with its matching `Kotux.json`.
The manifest records the source commit, target platform, executable SHA-256
and Mach-O UUID. The [release notes](https://github.com/jojule/kotux/releases/tag/v1.0.8)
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
