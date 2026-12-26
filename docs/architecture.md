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

## Disk access

The disk driver reads and writes the image with one host call for up to 1 MB of a
request, also if that lies in many pieces of memory. Other tasks can run between the
calls. A call that waits for storage must not run on a vCPU: it would hold up every
program that has a timer or other work there. That can happen to any call. Once a lot
of data is on its way to storage, or while something is being flushed, the OS holds up
even writes that only go into its cache, some for 100 ms and more. Reads from storage
take several times as long then.

So up to four host threads make these calls, and the task sleeps in Linux:

- all calls for 128 KB or more
- smaller ones while a save, a flush of guest RAM or a flush of the disk that may
  take long uses storage, while one of the threads has been held up for more than a
  millisecond, and for a tenth of a second after a call that took that long

Other small calls take microseconds. For them a thread would cost more than it
brings, and the vCPU makes them itself. If one is held up after all, that vCPU stands
still until it is over. A thread that has finished looks out for the
next call for up to 250 µs, in a low-power state, because waking it takes longer than
most calls.

A request also waits while APFS copies the
[block map of the disk](checkpoints.md#disk-images) after a save or a suspend. The
driver asks the service before each call, and the task sleeps until then.

A flush takes as long as storage needs. Flushes have numbers, only one is under
way at a time, and each covers all requests that were over before it began. A host
thread makes them, and programs that flush at the same time share one. Many flushes
and requests are over sooner than a task can fall asleep and wake up again. The vCPU
therefore waits for up to 250 µs, in a low-power state, before the task sleeps.

Handing over a flush that ends within that time brings nothing. When all cores
are busy, the thread can even take far longer to get one than the flush takes. So
the vCPU flushes by itself if the last eight flushes were that quick, less than
128 KB were written since, and neither a save nor the flush of guest RAM uses
storage at the moment. If storage stalls just then, that vCPU stands still.

Only one flush runs at a time, and a task that sleeps gives its vCPU to others. So
several programs that flush small writes all the time get less done than with a flush
on each vCPU. Flushing there while guest RAM is being flushed as well would be faster,
but would hold up everything else on these vCPUs whenever storage is slow.

An interrupt wakes the task. It goes to the vCPU on which the task fell asleep.
The task also looks again by itself after 48 ms, because no interrupt comes from
a service process that is gone. A restored guest doesn't expect an answer from
the old process: it asks for another flush, and makes the request again. That does
no harm, because for Linux the request is not over yet, so nothing newer can be in
the same place.

A cut can fall into a request or a flush. In its pause a save waits for requests and
a flush that are under way: a request changes the disk or guest RAM, and the OS may
tell only that flush about an error. Requests that no thread has begun are dropped,
and the driver asks again after the cut, because the disk may have to be copied
first. Once a read, write or flush of the guest has failed, nothing is
saved any more. The service knows of that before the task can sleep, so no save
contains a failed request. If a flush of the save itself fails, that save is not
published, and the next one tries again.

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
