# Kotux

Kotux runs a Linux kernel on Apple Silicon for iOS, iPadOS and visionOS.
It also builds a standalone macOS service for development and testing.
Linux runs as native code inside a Darwin process. The host supplies a
virtual CPU (vCPU) that executes ARM64 guest userspace instructions.
On iPhone and iPad, the kernel runs in a separate app extension process.
[Apple Vision Pro support](docs/embedding.md) is experimental. The native
visionOS adapter currently runs in the host process.

[Kotux Machine ABI 1.0](docs/machine-interface.md) is the documented
interface for virtual CPUs, guest memory and virtual devices. Guest
programs use the Linux ARM64 system call ABI.

**[Kotux 1.0.0](https://github.com/jojule/kotux/releases/tag/v1.0.0)** · Linux 6.18.68 · checkpoint format 7.
The release includes complete source and unsigned extensions for iPhone,
iPad and the ARM64 iOS Simulator.

To run applications, supply an ARM64 root filesystem and a virtual CPU.
The supplied boot probe reaches the first user instruction without
executing it.

Created by [Joonas Lehtinen](https://jole.fi/). The [kotux.org website](Website/README.md)
is built from the documentation in this repository.

## Try it on a Mac

On Apple Silicon with Xcode, Git, Python 3, LLVM 22 and GNU Make 4 installed, run

```sh
git clone https://github.com/jojule/kotux.git
cd kotux
scripts/build.sh native
scripts/test.sh
```

To exercise a real Linux handoff, pass a disposable ARM64 ext4 image with
/bin/bash to `scripts/test.sh /path/to/test.ext4`. The test uses a private
copy. See [building](docs/building.md) for prerequisites and platform builds.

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
GPL-2.0-only. The Kotux Machine ABI headers, IPC helpers, client library,
examples and original documentation use MIT. See [LICENSE](LICENSE) for
the component licenses and our clarification on interoperability with
independently written clients.
