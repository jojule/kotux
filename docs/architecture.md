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

## Interrupt delivery

A host thread that has an interrupt for a guest CPU sets a bit in that CPU's
pending word, then wakes the CPU if it is idle or pokes its vCPU. Linux
handles pending interrupts when it enables them, in `cpu_relax()`, in
`cond_resched()` and after each vCPU slice. Kernel code is never interrupted
at any other point and is never preempted. Most checks find an empty word and
return without walking the interrupt sources.

## Atomic operations and memory ordering

Kernel code runs natively. Atomic operations, acquire and release are
single instructions of the host CPU, as in Linux's arm64 port. Taking or
releasing a lock is therefore not a full memory barrier, and neither is an
atomic operation that returns no value. Code in `arch/ish` that needs a full
barrier must add one. `switch_mm()` and the TLB flush do so to agree on
which CPUs may use a page table. A terminal launch does so before it
publishes its slot.

An unlock and a later lock on the same CPU must still order what surrounds
them, and RCU relies on a full barrier there. STLR followed by LDAR or CASA
gives that. LDAPR does not, and neither does a plain load with a read barrier.
So acquire loads use LDAR, and so do the slow paths of the queued locks.

Per-CPU operations are plain memory accesses. That is safe only while
[interrupts are delivered](#interrupt-delivery) as described above. Restore
the generic operations before adding asynchronous delivery or kernel
preemption.

## Guest CPU time

Linux accounts for guest CPU time on scheduler ticks. In 1.0.0 every
tick appeared to interrupt kernel work, so even a loop running entirely
in userspace could report all its CPU time as system time.

The 1.0.1 fix samples the [vCPU turn](protocol.md) when the timer
interrupt is queued. A client turn represents guest userspace. A service
turn covers work such as handling system calls and translating addresses.
By the time Linux handles a pending interrupt, the service has the turn
again. Kotux therefore keeps the sampled mode with the interrupt until
delivery. Linux still accounts for each tick once, including idle time.

These are guest CPU estimates. The split can vary with the execution
engine and tick timing. CPU time summed across threads can exceed elapsed
time. See the [guest regression test](building.md#check-guest-cpu-time).
