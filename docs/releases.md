# Releases and compatibility

Kotux uses semantic versioning independently of Linux. [VERSION](../VERSION)
is the project version. The current stable release is
[Kotux 1.0.4](https://github.com/jojule/kotux/releases/tag/v1.0.4).
Use the [complete source archive](https://github.com/jojule/kotux/releases/download/v1.0.4/kotux-1.0.4-source.tar.gz)
for an offline build. It includes the pinned Linux and iSH archives.

Kotux 1.0.4 fixes a race that could corrupt incoming data during parallel
transfers. One guest CPU could process a TCP acknowledgement while another
handled a network interrupt. The two paths could overwrite each other's
data even when they held locks for different sockets. The GOLP driver
now uses a separate 64 KiB receive buffer per guest CPU for TCP, UDP and
ICMP. With six configured CPUs this adds 320 KiB of static storage.

See [the receive integrity test](building.md#check-concurrent-receive-integrity)
for a local reproduction using concurrent streams with distinct contents.

Existing Machine ABI 1.0 clients work unchanged. The fix does not depend
on optional providers. Halted disks can boot on 1.0.4. Resume a suspended
machine with its original executable, save work and shut down before
switching to the new executable.

For macOS, [build the native service from source](building.md#macos-service).
The prebuilt downloads are unsigned extensions for iPhone, iPad and the
ARM64 iOS Simulator. The [experimental visionOS adapter](embedding.md#native-visionos)
builds from source and runs in the host process.

| Property | Release v1.0.4 | What it identifies |
| --- | --- | --- |
| Project release | 1.0.4 | Versioned source and documented client contract |
| Upstream Linux | 6.18.68 | Guest kernel baseline, independently upgraded |
| [Kotux Machine ABI](machine-interface.md) | 1.0 | Interface for virtual CPUs, guest memory and virtual devices |
| Checkpoint format | 7 | Record layout. Publication marker format is 3 |
| Build identity | Mach-O UUID | Exact linked kernel executable or framework for a platform |
| Source identity | Git commit and SHA-256 | Commit and checksum of the complete source archive |

## Extension identity

Keep each unsigned `LinuxKernel` executable with its matching `Kotux.json`.
The manifest records the source commit, target platform, executable SHA-256
and Mach-O UUID. The [release notes](https://github.com/jojule/kotux/releases/tag/v1.0.4)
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
