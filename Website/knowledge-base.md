# Kotux knowledge base

[Project overview](https://kotux.org/) · [Documentation](https://kotux.org/docs/) · [Source code](https://github.com/jojule/kotux) · [Report a bug](https://github.com/jojule/kotux/issues) · [Report a vulnerability privately](https://github.com/jojule/kotux/security/advisories/new)

## What is Kotux?

Kotux is an open source port of the Linux kernel to Apple silicon. Kotux 1.1.1 supports iOS, iPadOS and macOS. Native visionOS support is experimental. All four platforms use the same kernel port and Kotux Machine ABI 1.0.

Linux runs as native code inside a Darwin process. The Apple operating system continues to run the device. Inside the guest, Linux schedules tasks, manages memory, mounts filesystems, drives virtual devices and handles Linux system calls. The embedding application supplies a virtual CPU (vCPU) to execute ARM64 userspace instructions and a disk containing the guest programs.

[How Kotux works](https://kotux.org/docs/architecture/)

### How do I run Linux or open a Linux terminal on my iPhone or iPad?

[Download Tuxigami from the App Store](https://apps.apple.com/app/id6849389133). Tuxigami uses Kotux to run Linux directly on your iPhone or iPad. You can open a shell without building Kotux, installing Xcode or connecting to a remote server.

### What does the Kotux download include for developers?

The [Kotux repository](https://github.com/jojule/kotux) distributes source code for developers. It includes the kernel port, a service, Apple integration code, public headers, a client library and a small boot example. To open an interactive terminal on a device, an embedding application must provide the vCPU, root filesystem, terminal interface and application lifecycle. The repository does not ship a ready-to-install terminal app, a complete vCPU or a Linux distribution image.

To try the kernel itself, start with the [Mac quick start](https://kotux.org/#quick-start). To develop an application, follow the [embedding guide](https://kotux.org/docs/embedding/).

### What runs natively? Does Kotux emulate Linux?

The Linux kernel itself runs natively. The host supplies the virtual CPU. Clients can use different ways of executing ARM64 guest instructions as long as they follow the same register, memory and exit protocol. A guest application uses the Linux ARM64 system call ABI. When it makes a system call, the vCPU returns control to Linux, which handles the call for that task. The **Kotux Machine ABI** is the separate interface between a host and the kernel service.

The [homepage diagram](https://kotux.org/) shows four layers, from top to bottom.

1. **Guest userspace** contains ARM64 programs and libraries from the guest disk. The host's vCPU executes their instructions.
2. **The Kotux Linux kernel and service** manage tasks, virtual memory, system calls, storage and virtual devices.
3. **iOS, iPadOS, macOS or visionOS** provides the underlying process, memory, filesystem and socket services.
4. **Apple silicon** runs the Apple operating system and the native Kotux kernel code.

The documented guest architecture is ARM64. A program also needs its loader, libraries and any required guest services. The presence of a kernel feature alone does not establish that a particular application or distribution will work.

### Which platforms does Kotux support? Which use a separate process?

| Platform | How Kotux runs | Support |
| --- | --- | --- |
| iOS | App extension in a separate process | Supported |
| iPadOS | App extension in a separate process | Supported |
| macOS | Native executable in a separate process | Supported |
| visionOS | Framework in the host app’s process | Experimental |

Each service hosts one Linux machine. Native visionOS shares the host's address space, permissions, signal handlers and failure domain. A failure there can terminate the host. See [platform integration](https://kotux.org/docs/embedding/).

### Who created Kotux? What does the name mean?

[Joonas Lehtinen](https://jole.fi/) created and maintains Kotux. The Finnish word *siemenkota*, often shortened to *kota*, describes the part of an apple that holds its seeds. *Kota* also means a shelter. **Ko** represents the Apple integration that gives the kernel a home. **Tux** refers to the Linux penguin.

### Which version does this guide describe?

This guide covers [Kotux 1.1.1](https://github.com/jojule/kotux/releases/tag/v1.1.1). Check the version and commit of the checkout you are using when comparing behavior.

| Identifier | Value in this revision |
| --- | --- |
| Kotux project version | `1.1.1` (stable) |
| Linux kernel | `6.18.68` |
| Kotux Machine ABI | `1.0` |
| Wire identifier | `0x54580105` |
| Checkpoint record format | `8` |
| Publication marker format | `3` |

The project version, Linux version and ABI have independent meanings. A matching version number alone cannot identify the executable required to resume a saved machine. See [releases and compatibility](https://kotux.org/docs/releases/).

### What changed in Kotux 1.1.1?

After a finished suspend, Kotux can resume without reading the entire disk and RAM. It still verifies the save after a crash, a failed save or a change to the saved files. Disk defragmentation runs in short rounds while Linux is idle. The Mac package targets macOS 27.0.

### What changed in Kotux 1.1.0?

Full verification checks the saved disk with four threads. Clients can opt into 256 MiB RAM files to reduce writes to storage. Automatic saves are further apart while Linux is busy. Suspend the machine before closing it to keep the latest work.

The kernel can reserve 341 GiB of contiguous virtual address space for a program, so .NET can start with its default heap settings. Port forwarding wakes on activity and handles up to 64 active connections. Guest programs can use `/dev/kotux-inflate` for native zlib decompression.

### What changed in earlier versions?

Kotux 1.0.9 shortens the time in which programs stand still during a save. A host thread now waits for storage before a save, no longer a virtual CPU. On slow storage, an automatic save that would stop the guest for long is put off, for two minutes at most. A disk image that many saves have broken into pieces is written out again when the machine starts. Linux and the virtual CPUs also hand over to each other faster. Kotux 1.0.8 fixed three errors that can cost work, so don't use earlier versions: suspended guests that could not be restored, a report about a stalled CPU that never ended, and memory that Linux threw away although a program had written to it. Kotux 1.0.7 fixed locks that had lost some of their memory ordering, a hang of programs that write a file from its own mapping, system calls that stopped halfway during a fork, and signals that replaced the arguments of a function that Python calls through libffi. Kotux 1.0.6 made work after a pause faster. Kotux 1.0.5 fixed crashes after a restore and three ways in which networking could stop the kernel. See the [changes](https://kotux.org/docs/releases/).

Existing Machine ABI 1.0 clients can use 1.1.1 without changes. A halted disk can boot directly on the new version. A suspended guest needs its original kernel executable until it shuts down.

### Why did `time` report almost all CPU time as system time?

Kotux 1.0.0 classified guest userspace execution as kernel work when accounting for timer ticks. Kotux 1.0.1 fixes the split between `user` and `sys` without requiring client changes. Short commands can finish between ticks. For multithreaded programs, total CPU time can exceed elapsed time. See [guest CPU time](https://kotux.org/docs/architecture/#guest-cpu-time) and the [regression test](https://kotux.org/docs/building/#check-guest-cpu-time).

### Can I use Kotux in a Mac application? Where is the Mac download?

Yes. The standalone macOS service is a supported way to embed Kotux in an application on a Mac with Apple silicon. Build it from source with `scripts/build.sh native` and [launch it as a separate process](https://kotux.org/docs/embedding/#macos). The executable is `.build/native/kotux`. The example client is `.build/native/boot`.

The [1.1.1 release](https://github.com/jojule/kotux/releases/tag/v1.1.1) provides the [complete source archive](https://github.com/jojule/kotux/releases/download/v1.1.1/kotux-1.1.1-source.tar.gz) with Linux and iSH for offline builds. Look for a `macosx` package for Apple silicon under release assets. Follow the [Mac instructions](https://kotux.org/docs/building/#macos-service) to verify and sign a copy or build from source. The iOS extension downloads run on iPhone, iPad or the ARM64 iOS Simulator.

## Getting started on a Mac

### How do I build Kotux and run the tests?

Use a Mac with Apple silicon, Xcode, its command line tools, Git, Python 3, LLVM 22 and GNU Make 4. Choose a checkout path without spaces. Run these commands in a terminal.

```sh
git clone https://github.com/jojule/kotux.git
cd kotux
git switch --detach v1.1.1
scripts/build.sh native
scripts/test.sh
```

The first build fetches and checks the pinned Linux and iSH sources. The native build produces `.build/native/kotux` (the service) and `.build/native/boot` (the example client). The tests without an image check the ABI, resource profiles, services and simulated vCPU exchanges. To check an actual Linux boot, supply a disposable disk as described below.

[Build instructions](https://kotux.org/docs/building/) · [Test script](https://github.com/jojule/kotux/blob/main/scripts/test.sh)

### How do I test a real boot? Why does the example stop before a shell?

Use a halted, disposable, sparse ext4 image on APFS. The file must contain a whole filesystem, without a partition table. Use a size of 2–32 GiB in multiples of 1 MiB. The image needs an ARM64 `/bin/bash` and its loader. Keep the directory writable with room for clones. Never use a valuable disk for a probe.

After building the native target, replace the example path with the absolute path to your test image.

```sh
scripts/test.sh /absolute/path/to/test.ext4
```

The script clones the image for the test. The [boot probe](https://github.com/jojule/kotux/blob/main/examples/boot.c) starts the service, maps guest RAM, waits for Linux to schedule the first task and requests execute access to its first instruction. A line beginning `PASS Linux handed off PC` means the handoff worked. The probe reads the instruction and disconnects **before executing it**. A shell prompt requires a client that keeps executing guest instructions.

### Which build target should I use?

Run `scripts/build.sh TARGET` from the repository root. Mobile builds target ARM64 with a deployment target of 26.0. A deployment target describes the build configuration and does not certify every device or OS version.

| Target | SDK | Intended use |
| --- | --- | --- |
| `native` | `macosx` | Standalone macOS kernel service and boot probe |
| `ios` | `iphonesimulator` | iPhone or iPad simulator |
| `device` | `iphoneos` | Physical iPhone or iPad |
| `xrsimulator` | `xrsimulator` | visionOS simulator (experimental) |
| `xros` | `xros` | Apple Vision Pro (experimental) |

The archives are `kernel.a`, `libKotuxService.a` and `libKotuxClient.a` in `.build/TARGET/`. For example, `scripts/build.sh device` produces archives for a physical phone or tablet. On iOS and iPadOS the build also produces an unsigned extension executable and manifest. The embedding project packages and signs the extension.

Append `-verify` to a target, for example `scripts/build.sh native-verify` or `scripts/build.sh device-verify`, to compare dirty-page tracking against a full RAM scan during development. A mismatch prevents publication of that checkpoint. The extension manifest `Kotux.json` records `verify_dirty` as a boolean. For a verification extension, select the matching artifact directory (such as `.build/device-verify/extension`) and set `KOTUX_VERIFY_DIRTY=YES` in Debug only. Normal builds use `verify_dirty: false`. Build one variant of a given SDK at a time. `FAULT_TESTS=1 scripts/build.sh native` also builds fault and disconnected-socket test executables. See the [build script](https://github.com/jojule/kotux/blob/main/scripts/build.sh).

### How do I fix a missing compiler, Make or SDK?

For `Apple Silicon required`, check that the build environment reports `arm64`. For `Linux 6.18 requires LLVM 22 and GNU Make 4`, check that `LLVM_BIN` points to the directory containing the LLVM tools and `GMAKE` names the GNU Make executable. The [build guide](https://kotux.org/docs/building/) uses these examples. Adjust them for your installation.

```sh
export LLVM_BIN=/opt/homebrew/opt/llvm/bin
export GMAKE=gmake
export JOBS=8
scripts/build.sh native
```

If the SDK cannot be located, check that the selected Xcode includes the target SDK. Set `DEVELOPER_DIR` to select the appropriate full Xcode installation when several are installed. After changing toolchains, use a fresh build directory. For a reproducible report, record the target, tool versions, exact command and first failing diagnostic.

### Can I build offline? Where do Linux and iSH come from?

Kotux overlays the pinned iSH `arch/ish` port on Linux, applies patches and adds its drivers and supervisor. [AUTHORS](https://github.com/jojule/kotux/blob/main/AUTHORS) describes additional adapted code and its origins. The build verifies both upstream archives by SHA-256 on every build.

For offline use, extract the [complete 1.1.1 source archive](https://github.com/jojule/kotux/releases/download/v1.1.1/kotux-1.1.1-source.tar.gz). It includes both matching archives in `.build/downloads/`. The exact filenames and checksums are in [linux.sha256](https://github.com/jojule/kotux/blob/main/kernel/linux.sha256) and [ish.sha256](https://github.com/jojule/kotux/blob/main/kernel/ish.sha256). The iSH input is a Git archive of `arch/ish`, `COPYING` and `LICENSES` at the pinned revision, created with `tar.umask=0002`. A generic repository download can have different contents or metadata. If verification fails, obtain the matching input and check it again. Keep the pinned checksums intact.

## Guest disks, startup and consoles

### What does a guest disk need beyond the boot probe?

For a full local boot, the default [supervisor](https://github.com/jojule/kotux/blob/main/kernel/local-init) expects a Debian-style filesystem with Bash, util-linux, iproute2, a `dev` account and a root home. Linux starts `/bin/bash` with `/dev/kotux-init`. The supervisor mounts the basic filesystems, then transfers control to `/etc/kotux/init` if it is executable. A replacement supervisor owns the rest of startup and shutdown.

The default local path uses the built-in supervisor as PID 1. It does not run the disk's usual systemd or cloud-init startup sequence. To diagnose missing services, first check which supervisor the guest actually started. [Boot and consoles](https://kotux.org/docs/virtual-devices/#boot-and-consoles)

### Why did my hostname, DNS or APT settings change?

**First boot can modify a writable guest disk.** The default supervisor performs cloud-image setup when `/etc/cloud` is a directory, the `dev` account is missing and `/etc/kotux-initialized` is absent. It creates `dev`, sets the hostname to `kotux`, rewrites `/etc/hosts`, replaces `/etc/resolv.conf` with a single resolver at `1.1.1.1`, configures APT to prefer gzip indexes and writes the marker. DNS queries can then go to that external resolver.

To keep existing settings, provision `dev` or supply an executable `/etc/kotux/init` before first boot. Work on a disposable copy when evaluating an unfamiliar image. [Default startup script](https://github.com/jojule/kotux/blob/main/kernel/local-init)

### How does a Kotux client open a guest terminal or run a command?

With a working vCPU, the default supervisor reports readiness through `/dev/kotux-launch` and prints `Kotux console ready` on tty1. The supplied console descriptors give root access. Keep them private. For ordinary interactive sessions use `OPEN` for the `dev` account. `ROOT` explicitly starts a root login.

- Slots 0–8 support interactive sessions. A `COMMAND` on these slots returns to an interactive shell when the program exits.
- Slots 9–16 are additional unprivileged pseudoterminals. Slot 17 is for graphical login. Slots 9–17 require `COMMAND` and close on program exit.
- `COMMAND` takes nonempty NUL-terminated arguments followed by one extra NUL. The limit is 8,192 bytes. For example, `/bin/echo\0hello\0\0` encodes two arguments. The supervisor passes an argument vector directly.
- `READ` and `WRITE` are nonblocking. Handle short transfers and limit each to 65,536 bytes. Use `RESIZE` for dimensions, `IS_ROOT` to check the session and `CLOSE` to hang up.

The extended `TERMINALS` poll reports active slots and profile flags. Wait for bit 25 before choosing the login policy. See [terminal messages](https://kotux.org/docs/virtual-devices/#terminal-messages).

### How much memory and how many CPUs can a guest use?

The service chooses a profile from the device family, reported physical memory, processor count and 4 GiB preference. The ABI allows up to six vCPUs and 4 GiB of guest RAM. These are ceilings. Read the actual count and RAM size during `ATTACH`.

| Example profile | Guest RAM by default | Normal / maximum CPUs |
| --- | --- | --- |
| Reference device | 1,024 MiB | 2 / 2 |
| Phone with nominal 8 GiB | 1,536 MiB | 2 / 3 |
| Tablet with nominal 8 GiB | 2,048 MiB | 3 / 4 |
| Tablet with nominal 12 GiB | 3,072 MiB | 4 / 6 |
| Vision device | 2,048 MiB | 2 / 4 |

These examples assume enough reported processors. The 4 GiB preference applies to phones and tablets reporting at least 11 GiB of physical memory. Thermal conditions, constrained operation and memory pressure can reduce the terminal workload's budget. `CONDITIONS` updates host conditions and `PRESSURE` signals a memory warning. [Profile selection](https://github.com/jojule/kotux/blob/main/service/resources.c) · [Profile examples](https://github.com/jojule/kotux/blob/main/tests/test-profiles.c)

## Embedding Kotux in an application

### Which parts belong in the client and which belong in the service?

Build headers, service and libraries from the same Kotux revision. The client includes `<kotux/Client.h>` from `include/` and can link `libKotuxClient.a` independently. The service links `kernel.a` and `libKotuxService.a`. Public clients use the documented headers under `include/kotux/`.

The client supplies the vCPU, disk, console descriptors, user interface, permission prompts and lifecycle management. The service owns the running Linux machine, persistent storage and kernel state. The client and service communicate over a local Unix stream socket and shared mappings. File access can use an additional dedicated stream.

[Embedding guide](https://kotux.org/docs/embedding/) · [Client API](https://github.com/jojule/kotux/blob/main/include/kotux/Client.h) · [Example client](https://github.com/jojule/kotux/blob/main/examples/boot.c)

### How do I launch the macOS service?

For each machine, create a connected Unix stream socket pair and launch `.build/native/kotux` in a separate process with the service end duplicated onto file descriptor 3. Close redundant handles and use the other end for the control protocol. The service exits when it sees end of file, including when a vCPU worker is waiting. The [boot example](https://github.com/jojule/kotux/blob/main/examples/boot.c) shows the socket setup. Running the executable alone omits the client connection. After a clean halt or durable suspension, close the client socket and wait for the process to exit.

### How do I connect an iPhone or iPad extension?

1. Build or download the [unsigned extension](https://kotux.org/docs/building/#iphone-and-ipad-extensions) and keep `LinuxKernel` and `Kotux.json` together. Create an ExtensionFoundation extension target without a compile or link phase. Use the matching [extension settings](https://github.com/jojule/kotux/blob/main/apple/ios/Extension.xcconfig) and set `KOTUX_SOURCE` and `KOTUX_ARTIFACT_DIR`. Place the extension bundle ID under the host ID.
2. Declare a non-UI extension point in the host. Use its full identifier for `KOTUX_EXTENSION_POINT` in the [extension plist](https://github.com/jojule/kotux/blob/main/apple/Info.plist). Set `KOTUX_APP_GROUP` to the same provisioned group in [both targets' entitlements](https://github.com/jojule/kotux/blob/main/apple/Shared.entitlements). Store the disk and checkpoint files in that shared container.
3. Follow the [embedding guide](https://kotux.org/docs/embedding/#ios-and-ipados) to install the pair with `apple/ios/artifact.py` and include the privacy manifest. Embed and sign the extension. Verify the UUID against `Kotux.json`. Do not relink or strip the executable.
4. Discover the extension by bundle ID. Launch an `AppExtensionProcess`, open an XPC connection and transfer the service socket once through `attach(_:reply:)`. A zero reply means the socket is ready. Retain the process and connection during operation.
5. After a clean halt or durable suspension, close the socket and wait for termination before launching a replacement. Stop workers and discard translations and mappings on disconnect.

### Why does extension startup return ENOEXEC or EALREADY?

For `ENOEXEC`, check that the packaged executable matches the extension pair for this platform and release. Inspect it with `otool -l` and check for `__kotux_data`, `__kotux_bss` and `__percpu`. Kotux’s linker sets up these sections. Use the original executable and its matching manifest if a packaging step stripped or relinked the binary.

For `EALREADY` from the Swift attachment method, check whether the same extension instance already accepted a stream. Each instance accepts one attachment. A second machine start on an already active service can also return `EALREADY`. [Extension startup](https://kotux.org/docs/embedding/#ios-and-ipados)

### Why does native visionOS reject the extension point?

Kotux's [documented installation tests](https://kotux.org/docs/embedding/#native-visionos) reported `AppexBundleUnknownExtensionPointIdentifier` for the app-defined extension on a physical Apple Vision Pro running visionOS 27.3 (24N311). Both a plist declaration and a compiler-generated binding failed. The 27.2 and 27.3 simulators also rejected the app-defined point. These observations apply to the tested configurations.

The experimental native adapter embeds a dynamic framework with [Lifecycle.c](https://github.com/jojule/kotux/blob/main/apple/visionos/Lifecycle.c). Export only `_machine_serve`, call `machine_serve(fd)` on a serial background queue with a fresh socket pair and run only one instance in the process. Quiesce and wait for a durable suspension or halt before disconnecting. Match saved state to the framework UUID. Direct linking has different licensing implications from a separate client process. See [Kotux licensing](https://kotux.org/license/).

## Kotux Machine ABI and virtual CPU implementation

### How do START and ATTACH work?

The [Kotux Machine ABI](https://kotux.org/docs/machine-interface/) uses local little-endian ARM64 messages. Serialize each control request, body and response on one Unix stream. Keep servicing control traffic while vCPU workers run. A normal reply has operation zero. Interpret `value[0]` according to the operation, since it can be a status, count, value or positive Darwin errno.

1. Optionally send `FILE_CHANNEL` with its connected stream before `START`. Send `START` with console input and output descriptors, in that order. For local boot use the absolute disk path, an empty key and port zero.
2. Check for immediate failure. On success the service sends `ATTACH` with the control descriptor first and guest RAM second. Validate the offer, ABI major, file sizes, CPU count and RAM size. Ignore unknown feature bits.
3. Map control and RAM with `MAP_SHARED`, read/write access and no host execute permission. Prepare a worker for each active vCPU. Acknowledge `ATTACH` with the result, `KOTUX_ACCEPT` and a supported subset of the offered services. Selecting zero optional services is valid.
4. Read the final `START` reply. On failure close the connection, stop workers and release any successful mappings. On normal operation poll `STATUS` asynchronously.

The [C client library](https://github.com/jojule/kotux/blob/main/client/Client.c) provides `kotux_start` for local boot, `kotux_status`, `kotux_map`, `kotux_unmap` and `kotux_translate_page`. Zero-initialize `struct kotux_client`. The optional ready callback starts workers before acknowledgment. The caller owns its descriptors. Stop workers before unmapping.

### What causes EPROTO or EPIPE during startup?

Check that both sides use the same wire identifier, `0x54580105`. The older `0x54580101` identifier is reserved for an earlier layout. Check the 56-byte header, body length, zeroed reserved fields and descriptor count. Send descriptors on the header with `SCM_RIGHTS`. `START`, `EXPORT` and `ARCHIVE` each require a 2,048-byte `struct paths` with two zero-filled, NUL-terminated 1,024-byte buffers.

`EPROTO` can indicate an unexpected reply, incompatible offer or invalid mapping. `EPIPE` can indicate a failed transfer or disconnected peer. Close a malformed or partially consumed stream. Reconnect with fresh mappings instead of trying to find the next frame. [Wire format](https://github.com/jojule/kotux/blob/main/include/kotux/Protocol.h) · [Shared layout](https://github.com/jojule/kotux/blob/main/include/kotux/Machine.h)

### What does the virtual CPU have to implement?

Each active vCPU has a shared `struct processor`. Linux schedules a task and sends `RUN_USER`. The vCPU loads the registers, checks the translation epoch and executes instructions. It can temporarily hand the slot to Linux for `TRANSLATE` or `IDENTIFY`. A normal slice ends when the vCPU saves registers, accounts for completed instructions in `retired` and returns `TRAP` with a reason.

Only the owner writes non-atomic slot fields. Bit 0 of `turn` selects Linux (0) or the vCPU (1). Bit 1 signals a waiting peer. Use release/acquire ordering and the [channel helpers](https://github.com/jojule/kotux/blob/main/include/kotux/Channel.h). Check `irq`, consume interrupts atomically and yield promptly.

The guest sees `AT_HWCAP = 0x7b` and `fp asimd aes pmull sha1 sha2`. A general-purpose vCPU must implement the advertised features. `ATTACH` feature bits describe machine facilities. They do not negotiate the instruction set. Preserve the general registers, SP, PC, TPIDR_EL0, SIMD state, NZCV, FPCR and FPSR. Clear exclusive reservations across slices. [Virtual CPU protocol](https://kotux.org/docs/protocol/)

### Which program counter should the vCPU return to Linux?

| Exit reason | Saved PC and accompanying state |
| --- | --- |
| `SYSCALL` for an ordinary `SVC` | Advance by four bytes. Put the call number in `x8` and arguments in `x0` through `x5`. Linux normally returns the result in `x0`. |
| `TIMESLICE` | Next instruction to execute. Use this to yield for an interrupt. |
| `PAGE_FAULT` | Faulting instruction. Report the exact guest virtual address and access type. |
| `ALIGNMENT` | Faulting instruction. Report the misaligned address. |
| `BREAKPOINT` or `UNDEFINED` | Address of the triggering instruction. |

For example, `SVC` at `0x400080` returns PC `0x400084`. Linux handles any required restart. A failed instruction fetch at exactly 2^39 is a special signal return. Report `SYSCALL` with `x8 = 139` for `rt_sigreturn`. Other failed fetches are execute faults. [System call delivery](https://kotux.org/docs/protocol/#linux-arm64-system-call-delivery)

### How do shared memory and guest page faults work?

Both peers map the entire guest RAM file, possibly at different host addresses. Linux owns the guest page tables and checks permissions for the current task. The vCPU requests one of `READ_PAGE`, `WRITE_PAGE` or `EXEC_PAGE`. A successful translation gives a 4 KiB-aligned page offset below `machine.bytes`. Add the low 12 bits of the guest address to the page base.

- A missing writable page on the first store to a new mapping can be normal. `UINT64_MAX` from `TRANSLATE` or `EFAULT` from `kotux_translate_page` calls for a `PAGE_FAULT` exit. If Linux resolves it and resumes the instruction, retry translation at the same PC.
- Use a translation only for its granted access. Validate every page of a cross-page write before changing memory. Never repeat an external effect after it has completed.
- Discard translations on attachment and whenever the vCPU's `translations` epoch changes. Checkpoint cuts also invalidate writable grants so the next interval can track writes.
- Exchange guest addresses and offsets. Keep host pointers and kernel structures private. The vCPU must enforce guest permissions because the shared mapping itself permits access to all guest RAM.

[Guest address translation](https://kotux.org/docs/protocol/#guest-address-translation)

### Can I identify the file behind an executable page?

Use `IDENTIFY` during a slice with the guest address, `EXEC_PAGE` and translated RAM offset. Keep the RAM offset separately because a successful reply replaces `offset` with the file-relative byte offset. Check `kind` first. Zero means unavailable, 1 a clean ext4 page, 2 the protected main executable and 3 another clean file page that requires rechecking before reuse. Treat `image` as a diagnostic name. Check both the global writes epoch and the vCPU translation epoch. [Executable mapping information](https://kotux.org/docs/protocol/#executable-mapping-information)

## Graphics, sound and shared files

### How do I start a graphical session?

The default supervisor signals graphical boot when `/etc/kotux/desktop` exists and `/dev/kotux-display` is present. The host chooses whether to start a desktop. Check the extended `TERMINALS` result for desktop channels (bit 24), completed profile selection (bit 25) and graphical boot (bit 26). Use `COMMAND` on slot 17 for the graphical login. The guest disk must provide the programs to run.

The [device helpers](https://github.com/jojule/kotux/blob/main/include/kotux/Device.h) indicate desktop eligibility at 7 GiB of reported memory for tablets and vision devices, or 11 GiB for phones. These checks describe device resources. They do not install a desktop environment.

### Why is my display blank or ignoring input?

One guest presenter can open `/dev/kotux-display` at a time. It submits tightly packed XRGB8888 pixels from a readable regular file. Logical sizes range from 128 × 72 to 1280 × 720. The host can compose a larger native output. A commit contains a 24-byte prefix plus 16 bytes per damage rectangle, up to 16 rectangles. Only a 16-rectangle commit uses the full 280 bytes.

Use `DISPLAY_SIZE` to request geometry and `DISPLAY` with revision zero for a full refresh. A zero result means there is no surface. Keep the previous pixels for an unchanged revision. For a new revision, copy the dirty spans before the next request. The stride is four bytes per pixel times the current width.

Send `DISPLAY_INPUT` with the current revision and pointer coordinates normalized to 0–65535. A return of 1 means accepted, 0 means the queue is full and −1 means rejected. An old revision cannot address a replacement presenter. [Display and input](https://kotux.org/docs/virtual-devices/#display-and-input) · [Display definitions](https://github.com/jojule/kotux/blob/main/include/kotux/Display.h)

### How do optional GPU, input, media and audio services work?

The host selects services during `ATTACH`. Check the negotiated mask before relying on a provider. [Services.h](https://github.com/jojule/kotux/blob/main/include/kotux/Services.h) defines version 1, twelve slots and a 16 KiB body limit. `SERVICE_TAKE` returning `EAGAIN` means the queue is empty. Validate the 48-byte prefix, type, version, reserved fields and payload size. Match each `SERVICE_REPLY` to its epoch and ID. A cancellation carries no body.

- GPU and input use virtio split queues. `SERVICE_GPU_READ` applies only to the outstanding transfer. Reset invalidates pending tokens and GPU bindings.
- The `/dev/kotux-services` mailbox allows one outstanding request per open handle. The default supervisor grants the `dev` user access when `/etc/kotux/media` is present. Providers define supported operations.
- ALSA supports one playback and one capture stream. Use 48 kHz interleaved signed 16-bit stereo PCM, 1,920–15,360 bytes per period. `PLAY` supplies samples, `RECORD` requests a period and `STOP` releases a stream. Pace replies at the actual sample rate, including silence. The provider controls microphone consent.

Discard stale work after reset, replacement or restore. Revoke audio access on disconnect. [Optional services](https://kotux.org/docs/virtual-devices/#optional-services)

### Why is /mnt/ios empty or unavailable?

A guest mount alone grants no access to host files. The host must supply a dedicated stream through `FILE_CHANNEL` before `START` and service requests on it. The default supervisor mounts `iosfiles` at `/mnt/ios` with `nosuid,nodev,noexec`. If startup reports `Files unavailable`, check the file channel, guest mount tools and provider. A custom supervisor must arrange its own mount.

The [file protocol](https://kotux.org/docs/virtual-devices/#files) uses a 32-byte request, a mount-relative path beginning with `/` and a 40-byte reply. The maximum transfer is 32,768 bytes. Errors here use positive **Linux** errno values. Only `IOS_READ` and `IOS_LIST` return reply bodies. Preserve stable inode numbers. Listing offsets count entries, while file read and write offsets count bytes.

Resolve each request against current host grants, including both sides of a rename. Never treat the guest path as an arbitrary host path or reuse an old grant after restore. [File message definitions](https://github.com/jojule/kotux/blob/main/include/kotux/Files.h)

## Networking and port forwarding

### Does Kotux support IPv6? Can other devices reach my guest server?

Kotux uses IPv4 backed by Darwin sockets. The base configuration disables IPv6. Opening a socket inside the guest does not expose it on the host or local network. The client must explicitly authorize forwarding. Choose loopback for local access. Wi-Fi sharing requires the selected interface, a matching IPv4 address and any required host permissions. [Networking](https://kotux.org/docs/networking/)

### How do I forward a guest port temporarily?

1. Use `PORTS_VERSION` to detect listener changes and `PORTS` to read the list. Obtain the current nonzero listener ID. Refresh the list if its version changes.
2. Choose a port from 1024–65535, excluding 2222, 2223 and the boot listener port. Start a session while the guest is running or saving. A positive duration of 1–7,200 seconds sets the shared deadline. `SESSION` with port zero starts a session without a listener.
3. Send `FORWARD` with the port, listener ID, interface index, IPv4 address and duration. Use zero index and address for loopback. For Wi-Fi use the selected index and matching `WIFI` result. Use host byte order for ports and seconds, network byte order for the IPv4 address. Use duration zero to join an existing session.
4. Use `CLOSE_PORT` for one forward or `END_SESSION` for all timed forwards. `PAUSE_NETWORK` also closes the boot listener.

A replacement listener gets a new ID even on the same port. For `ESTALE`, refresh the listener list and obtain fresh authorization. For `EADDRNOTAVAIL`, recheck the selected interface and address. For `EBUSY`, check the machine state and whether the requested duration matches the session state. Treat network loss, suspension and restoration as disconnects. [Timed forwarding](https://kotux.org/docs/networking/#timed-forwarding) · [Forwarding implementation](https://github.com/jojule/kotux/blob/main/service/network.c)

### Is a boot listener the same as a timed forward?

No. A local `START` uses port zero and an empty key. Other combinations require `/sbin/kotux-init` on the disk. A nonempty key must be the 68-character base64 blob of an SSH Ed25519 **public** key, without the type prefix or comment. Linux receives it as `kotuxkey`. With both a key and a nonzero port, the service listens on that IPv4 loopback TCP port and relays to guest port 2222. Keep private keys out of startup messages and support reports. [Guest DNS and boot](https://kotux.org/docs/networking/#guest-dns-and-boot)

## Saving, suspending and recovering a machine

### What should I keep together?

Keep the writable ext4 disk and its sibling `.machine` directory together in private local storage with cloning, durable synchronization, locking and atomic replacement. The directory holds the local authentication key. Retain the exact linked kernel executable or framework needed for saved state. **Neither the disk nor its checkpoint is encrypted by Kotux.**

The service parks vCPUs, copies the changed RAM pages or clones RAM, synchronizes and clones the disk, and publishes an authenticated marker last. The first save scans RAM. Later saves track changed pages. An ordinary save can allow execution to resume while publication finishes. A final suspension waits for durable publication. [Checkpoint lifecycle](https://kotux.org/docs/checkpoints/)

### How can I tell whether it is safe to disconnect?

A successful `REQUEST` reply means the request was accepted. Send `REQUEST` with 0 for a save or 1 for suspension. `QUIESCE` pauses networking and requests background suspension. Poll `STATUS` to learn the outcome.

| State | Meaning and next step |
| --- | --- |
| 0 | Offline. An idle service can perform archive operations. |
| 1 | Running. A running guest may have changes after the last published generation. |
| 2 | Halted. A clean halt retires the live checkpoint marker. |
| 3 | Saving. Wait for completion before treating a suspension as durable. |
| 4 | Durably suspended. The checkpoint has been published. It can be exported. |
| 5 | Paused after a failed final save. Keep the instance alive for retry or continuation. Inspect `LAST_ERROR`. |
| 6 | Client-side indication of disconnect. It does not confirm that a save finished. |

`CANCEL` can cancel an unclaimed quiesce. `CONTINUE` can resume a parked machine. For a clean halt, save work first. A supervisor with `CAP_SYS_BOOT` can sync and write the single byte `H` to `/dev/kotux-launch`. Wait for the halted state. [Machine control operations](https://kotux.org/docs/machine-interface/#control-operations)

### Why did a periodic save appear to pause?

While the guest works, periodic saves are 3 to 10 seconds apart, or more if a save takes long. Keyboard and click activity can defer one until 650 ms after input. This ends three seconds after the last cut, or two seconds after the save was first due if that is later. On slow storage, a periodic save whose pause would take long is put off, for two minutes at most. Simultaneous playback and capture can also defer periodic cuts. Each direction expires after three seconds of inactivity. Explicit suspension and memory pressure take precedence.

Check `GENERATION` and `SAVED` for the generation and capture time. `DURATION` measures save time in milliseconds and `PAUSE_MS` measures frozen time. `CHANGED` counts changed 4 KiB RAM pages. `PROGRESS` is a fraction encoded as double bits and is negative when unmeasured. [Device activity](https://kotux.org/docs/virtual-devices/) · [Control reference](https://kotux.org/docs/machine-interface/)

### Can I resume after rebuilding Kotux or moving a disk?

A suspended machine contains native kernel state. Recovery checks the executable identity, records, marker, RAM and disk. A rebuild from the same source can produce a different Mach-O UUID. Matching Linux, ABI or checkpoint versions alone is insufficient. Keep the exact executable and matching storage. Never import native saved state from another user or device.

After process loss, only a published generation is recoverable. Later work may be lost. If a checkpoint is ambiguous or fails verification, **preserve the original disk and its entire sibling directory**. Work on a separate copy. Never infer a valid save from filenames, delete the authentication key to force a boot or overwrite the only copy. A disk-only copy contains filesystem data and cannot restore live processes. [Recovery and trust](https://kotux.org/docs/checkpoints/)

### What is the difference between export, backup, restore, clone and disk copy?

`EXPORT` works on a durably suspended machine in state 4. Supply a new destination directory. The following `ARCHIVE` operations need an idle service in state 0 and the absolute disk path.

| Operation | What it does |
| --- | --- |
| `KOTUX_BACKUP` | Copies the published checkpoint to a new directory. |
| `KOTUX_RESTORE` | Verifies a backup and installs it for the original machine. |
| `KOTUX_CLONE` | Creates a new disk and, when present, a verified checkpoint with a fresh local authentication key. |
| `KOTUX_DISK` | Copies just the ext4 disk to a new file, using the published disk image when present. |
| `KOTUX_GROW` | Enlarges a halted disk with no current checkpoint. Supply a larger decimal target size in GiB, up to 32. The filesystem grows at mount. |

`EXPORT` and `KOTUX_BACKUP` produce `disk.ext4`, `memory.ram` and `execution.state`. The local authentication key stays in the original `.machine` directory. A backup directory alone does not provide everything needed to resume. [Disk and checkpoint operations](https://kotux.org/docs/machine-interface/#disks-and-checkpoints)

## Security, licensing and project support

### Can I safely run an untrusted guest?

Kotux assumes trusted kernel code, client code and disk images. It does not provide hardened isolation for hostile guests. A defect in the port, virtual CPU or device implementation can expose host process permissions. A separate process alone does not enforce guest memory access rules.

Protect console and `ATTACH` descriptors. Validate all device messages and guest byte ranges. Use explicit, time-limited network grants. Revoke file, audio and forwarding access on disconnect. Keep disk data, keys and native state private. [Security and trust boundaries](https://kotux.org/docs/security/)

### What license does Kotux use?

The [Kotux license](https://kotux.org/license/) assigns terms by component. Preserve each file's notices, exceptions and applicable upstream terms.

| Component | Terms stated in the repository |
| --- | --- |
| Upstream Linux and iSH code | Original licenses and exceptions |
| Linux kernel with Kotux changes and drivers | `GPL-2.0 WITH Linux-syscall-note` under the kernel's COPYING terms |
| Individual original driver implementations | `GPL-2.0-only` |
| Original GPLv2-only Linux UAPI headers | `GPL-2.0 WITH Linux-syscall-note` |
| Kernel service, checkpoint engine, Apple entry points, local supervisor and kernel build and packaging scripts | `GPL-2.0-only` |
| Public Kotux Machine ABI headers, IPC and synchronization helpers, client library and examples | MIT |
| Original documentation, protocol specification, website code and artwork | MIT |

The Linux syscall note covers user programs using kernel services through normal system calls. The public Kotux headers have their own MIT terms. For a specific file, check its SPDX identifier, [LICENSE](https://github.com/jojule/kotux/blob/main/LICENSE), [license texts](https://github.com/jojule/kotux/tree/main/LICENSES) and [source origins](https://github.com/jojule/kotux/blob/main/AUTHORS).

### Can an independently written client use its own license?

For original code under the Kotux authors' control, the [interoperability clarification](https://kotux.org/license/) says that an independently written client communicating as a separate program through the documented Kotux Machine ABI may be distributed under its own license alongside Kotux. The clarification includes implementing a vCPU, sharing guest memory, exchanging registers, requesting translations and providing virtual devices.

The clarification excludes copying GPL code into a client and linking a client with the kernel or service. It leaves Kotux's own distribution terms unchanged and grants no rights on behalf of Linux, iSH or other third parties. The in-process native visionOS framework involves direct linking. The separate-program clarification does not cover that configuration.

### How are releases identified and source archives prepared?

Kotux uses semantic versioning independently of Linux. Patch releases cover compatible fixes, minor releases add compatible features and major releases permit breaking changes. The 1.x machine contract keeps wire operations, field widths, alignment, values, meanings and bounds stable. New optional capabilities require negotiation and defined behavior when absent.

From a clean commit with both verified upstream inputs cached, run `scripts/source-release.py`. The [packaging script](https://github.com/jojule/kotux/blob/main/scripts/source-release.py) writes a source archive and JSON manifest under `dist/`. The archive includes the tracked tree and both inputs under `.build/downloads/`. Verify the SHA-256 against the manifest and rebuild an unpacked copy offline.

Record each final linked image's UUID with `dwarfdump --uuid`, its SDK, architecture, flags, toolchain and source manifest. Retain the exact executable, symbols, matching source and build instructions. A source manifest identifies the inputs to the build. It cannot predict the UUID of a future executable. [Release process](https://kotux.org/docs/releases/)

### Where do I get help or report a bug?

Search [Kotux GitHub Issues](https://github.com/jojule/kotux/issues) for ordinary bugs, build failures and documentation problems. If the problem is new, [open an issue](https://github.com/jojule/kotux/issues/new) with a small reproduction. Include the following details when relevant.

- Kotux version from `VERSION` and commit from `git rev-parse HEAD`.
- Device, operating system, SDK, build target and toolchain versions.
- Exact command or steps, expected result and observed behavior.
- First relevant diagnostic, operation, state or error code with private details removed.

For a startup problem, distinguish build failure, installation failure, service attachment, Linux boot and first userspace execution. For a failed save, include the last observed `STATUS` and `LAST_ERROR` if available. Keep disk images, checkpoint data, credentials and unredacted logs out of reports. [Reporting guidance](https://kotux.org/docs/contributing/#reporting-a-problem)

### How do I report a suspected vulnerability?

Use the [private vulnerability reporting form](https://github.com/jojule/kotux/security/advisories/new). If the form is unavailable, email Joonas Lehtinen at the address on [jole.fi](https://jole.fi/). Keep the report out of public issues. Include the release or commit, platform, likely impact and minimal reproduction steps. Omit disk images, checkpoint data, credentials and unredacted logs. [Security reporting instructions](https://kotux.org/docs/security/#reporting-problems)

### How can I contribute?

Follow the [contribution guide](https://kotux.org/docs/contributing/). Keep the public client buildable with only the public Kotux headers. Keep host-specific UI, identities, credentials, disk images and policy outside the repository. Preserve upstream notices and mark original files with the applicable SPDX identifiers.

Include a focused test and documentation for behavior changes. Explain the impact on older clients, absent providers, halted disks and suspended machines. Run `scripts/test.sh` and build affected platforms. For persistence or memory changes, exercise a real guest save, process replacement, restore and clean halt on a disposable disk. Record the SDKs and hardware actually tested.

### How can I preview changes to kotux.org?

The site builds from the repository's README, documentation, license and version definitions. With Node.js 24 and npm, run these commands from the repository root.

```sh
cd Website
npm ci
npm run dev
```

Open the local address printed by Vite. For a one-time build and preview use `npm run build` followed by `npm run preview`. Run `npm test` in `Website/` to rebuild and check the pages, guide coverage, links, assets, release metadata and attribution. [Website development guide](https://github.com/jojule/kotux/blob/main/Website/README.md)
