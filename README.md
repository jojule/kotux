# Kotux

Kotux brings the Linux kernel to iOS, iPadOS, macOS and visionOS.
The kernel runs as native code on Apple silicon inside a Darwin process.
The host application supplies a root filesystem and a virtual CPU (vCPU)
that executes ARM64 guest programs. Those programs use the Linux ARM64
system call ABI.

**Development · 1.2.0-dev** uses LZ4 for [local checkpoint state](docs/checkpoints.md).
Keep the previous executable for existing suspended machines. Backups still
use raw format 8 records and require the matching kernel to resume.

**Stable release · [Kotux 1.1.1](https://github.com/jojule/kotux/releases/tag/v1.1.1)** · Linux 6.18.68 · checkpoint format 8.
The [complete source archive](https://github.com/jojule/kotux/releases/download/v1.1.1/kotux-1.1.1-source.tar.gz)
includes Linux and iSH. See [Mac builds and unsigned packages](docs/building.md#macos-service)
and [extensions for iPhone, iPad and the ARM64 iOS Simulator](docs/building.md#iphone-and-ipad-extensions).

[Kotux 1.1.1](CHANGELOG.md) resumes a cleanly suspended machine without
rereading all of RAM and disk. It defragments the disk while Linux is idle.
To upgrade a suspended machine, resume it with the exact kernel that saved it,
save your work and shut down. Start the halted disk with the new kernel.

Created by [Joonas Lehtinen](https://jole.fi/). The [kotux.org website](Website/README.md)
is built from the documentation in this repository.

## Supported platforms

All four platforms use the same Linux kernel port and
[Kotux Machine ABI 1.0](docs/machine-interface.md). Apple silicon is required.

| Platform | How Kotux runs | Support |
| --- | --- | --- |
| [iOS](docs/embedding.md#ios-and-ipados) | App extension in a separate process | Supported |
| [iPadOS](docs/embedding.md#ios-and-ipados) | App extension in a separate process | Supported |
| [macOS](docs/embedding.md#macos) | Native executable in a separate process | Supported |
| [visionOS](docs/embedding.md#native-visionos) | Framework in the host app’s process | Experimental |

## Try Kotux on your Mac

Build the standalone kernel service on a Mac with Apple silicon.
You’ll need Xcode, Git, Python 3, LLVM 22 and GNU Make 4.

```sh
git clone https://github.com/jojule/kotux.git
cd kotux
git switch --detach v1.1.1
scripts/build.sh native
scripts/test.sh
```

The build produces the service at `.build/native/kotux` and an example
client at `.build/native/boot`. To [test a Linux boot](docs/building.md#check-an-actual-boot),
run `scripts/test.sh /path/to/test.ext4` with a disposable ARM64 ext4 image.
The probe starts the service and stops at the first userspace instruction.

## How it fits together

- [Architecture](docs/architecture.md) describes the Linux port and service boundary.
- [Embedding](docs/embedding.md) covers the Apple entry points, signing inputs and client library.
- [Kotux Machine ABI](docs/machine-interface.md) defines framing, startup and lifecycle.
- [Virtual CPU protocol](docs/protocol.md) covers execution, exits and guest address translation.
- [Virtual devices](docs/virtual-devices.md) covers guest boot, terminals, graphics, input, audio and files.
- [Networking](docs/networking.md) explains listeners and forwarding grants.
- [Checkpoints](docs/checkpoints.md) covers suspension, recovery and limitations.
- [Releases and compatibility](docs/releases.md) explains which identities to preserve.
- [Security](SECURITY.md) and [contributing](CONTRIBUTING.md) describe trust assumptions and local checks.

## Reporting problems

Search [GitHub Issues](https://github.com/jojule/kotux/issues) to see
whether someone has reported the problem. If it’s new, open an issue
with [steps to reproduce it](CONTRIBUTING.md). Report suspected
vulnerabilities [privately](SECURITY.md).

## Why Kotux?

The Finnish word *siemenkota* names the part of an apple that holds the
seeds. It’s usually called *kota* for short. The *ko* in Kotux comes from
*kota*, also a Finnish word for a shelter. It stands for the Apple
integration that gives the kernel a home.
*Tux*, the Linux penguin, names what runs inside.

## License and origins

Kotux builds on [Linux](https://www.kernel.org/) and the
[iSH Linux port](https://github.com/ish-app/linux). Our kernel changes and
drivers follow the same GPLv2 terms and Linux syscall exception as both
upstream kernels. We preserve upstream file licenses and exceptions.

The service, checkpoint engine and Swift extension entry point use
GPL-2.0-only. The [local supervisor](kernel/local-init) is available under
GPL-2.0-only or MIT, including [the copy in 1.0.3](LICENSES/Local-supervisor.txt).
The Kotux Machine ABI headers, IPC helpers, client library,
examples and original documentation use MIT. See [LICENSE](LICENSE) for
the component licenses and our clarification on interoperability with
independently written clients.
