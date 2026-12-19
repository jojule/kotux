# Architecture

Kotux builds a Linux kernel, a Darwin service and an independent client
library. The service hosts one Linux machine. The host application supplies
a virtual CPU (vCPU) to execute ARM64 guest userspace instructions.
Each client chooses how to execute guest instructions. All clients use
the same protocol to report register state and exit reasons to Kotux.

[Kotux Machine ABI 1.0](machine-interface.md) is the documented
interface for virtual CPUs, guest memory and virtual devices. Guest tasks
use the Linux ARM64 system call ABI. The vCPU reports a system call as a
virtual CPU exit. Linux dispatches the call on behalf of the guest task.

```text
Host application and virtual CPU
    |  control socket, optional file socket
    |  shared control pages and guest RAM
    v
Kotux service  <---->  disk, checkpoints and Darwin sockets
    |
Linux with arch/ish, ARM64 system calls and virtual devices
    |
Guest tasks, filesystems, networking and drivers
```

## Ownership

- **kernel/** pins Linux and iSH, configures the build and carries patches,
  drivers and the default local supervisor. The build overlays iSH's
  `arch/ish` on Linux and applies patches that also adapt parts of iSH
  outside that directory. See [source origins](../AUTHORS).
- **service/** owns the Linux image and its writable sections, native
  workers, persistent storage and virtual hardware. Each live mapping has
  one service owner. Linux starts virtual CPU execution with `RUN_USER`
  and receives an exit reason with `TRAP`. See the
  [virtual CPU protocol](protocol.md).
- **apple/** provides the Swift extension entry point and the lifecycle
  adapter for a serial in-process worker on visionOS.
- **include/kotux/** defines the Kotux Machine ABI. **client/** maps descriptors
  and assists with startup and guest address translation. It links
  independently of Linux. **examples/** contains a minimal consumer.

The process boundary has a cost on each transition. The vCPU and Linux exchange
registers and guest address translation requests through shared memory.
With a valid cached translation the vCPU can access guest RAM directly.
Workers can sleep on a shared word. Control traffic uses a serialized
socket and must continue while user execution is active.

## Where the service runs

On iOS and iPadOS, an app extension hosts the kernel in a separate process.
On macOS, the client launches the native `kotux` executable as a separate
process. In both cases, the service can terminate independently of the host.

The experimental native visionOS adapter runs the service in a framework
inside the host process. It shares the host’s address space, permissions
and signal handlers. A service failure can terminate the host.
See [embedding](embedding.md) and the [trust model](../SECURITY.md).
