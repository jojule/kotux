# Virtual CPU protocol

[Kotux Machine ABI 1.0](machine-interface.md) lets a client supply
the virtual CPU (vCPU) required to execute ARM64 guest userspace. Linux
schedules a task, supplies its registers and manages its virtual memory.
The vCPU executes user instructions and returns control to Linux for
system calls, faults and scheduling. The client chooses how to execute
instructions.

In a two-process deployment the kernel service and client use two forms
of local interprocess communication (IPC).

| Transport | Purpose |
| --- | --- |
| Unix stream socket | Start the machine, pass file descriptors and manage its lifecycle. |
| Shared memory | Exchange registers, exit reasons and guest address translation requests at high frequency. Both processes access the same guest RAM directly. |

Shared memory avoids a socket round trip for each vCPU handoff and copying
page contents between processes. One execution slice can involve many
translation requests. A valid cached translation lets the vCPU access RAM
without a new request. The same protocol also works with both peers in one
process.

## Shared guest memory initialization

The wire identifier is `0x54580105` on little-endian ARM64.
[Protocol.h](../include/kotux/Protocol.h) defines socket messages, [Machine.h](../include/kotux/Machine.h)
defines the shared layouts and [Channel.h](../include/kotux/Channel.h) defines synchronization.

During `START`, the service sends `ATTACH` with two or more descriptors via
`SCM_RIGHTS`, in order.

1. **Control mapping** — `MACHINE_BYTES` bytes containing the machine header,
   one slot per virtual CPU and display staging space.
2. **Guest RAM** — one file with `machine.bytes` bytes of guest physical memory.
   A client that sets `KOTUX_START_PARTS` in the reserved word of `START` can
   get 2 to 64 files instead. Then `value[0]` of `ATTACH` is the size of a window
   in bytes. Each file is `machine.bytes` long, but only file `k` holds the window
   that starts at `k * value[0]`. Map the first file over the whole range and
   each other one over its own window with `MAP_FIXED`, at the same file offset.
   `kotux_map_ram` in [Memory.h](../include/kotux/Memory.h) does this. With one
   file `value[0]` is zero. Services without `KOTUX_FEATURE_RAM_PARTS` ignore the
   request.

The service returns `EPROTONOSUPPORT` if a saved machine has several files and
the client didn't ask for them. Validate the ABI, all file sizes, vCPU count
(1–6) and RAM size (nonzero, 4 KiB aligned, at most 4 GiB). Map all files with
`MAP_SHARED` and read/write access, without host execute permission. The peers
can map them at different addresses. Close the descriptors after mapping.
Prepare a worker for each active vCPU before acknowledging `ATTACH`. The final
`START` reply follows the acknowledgement.

## Virtual CPU execution

Each virtual CPU has its own `struct processor`. Only the current owner
writes its non-atomic fields. Publish the slot with release ordering and
acquire it before reading the peer's reply. Bit 0 of `turn` selects the owner
(0 for Linux, 1 for the vCPU). Bit 1 indicates a waiting peer. The helpers in
[Channel.h](../include/kotux/Channel.h) wait in a low-power state for up to 250 µs
before they sleep on the shared address. Waking a peer that sleeps takes longer
than most traps. The waiting thread occupies a core meanwhile. If a slice takes
less than 250 µs, a virtual CPU that computes therefore keeps two host threads
running. Each side compiles its own wait. A client built with an older header
still works, but it sleeps after 12 µs and Linux then has to wake it.

| Operation | Sender | Receiver's action |
| --- | --- | --- |
| `RUN_USER` | Linux | Load the ARM64 registers, check the translation epoch and begin user execution. |
| `TRANSLATE` | vCPU | Check the current task's mapping and return a guest RAM page offset or `UINT64_MAX`. |
| `IDENTIFY` (optional) | vCPU | Verify that an executable address still maps to the supplied RAM page. Return its backing file information if eligible, or `kind = 0`. |
| `TRAP` | vCPU | Accept the updated registers and exit reason, take interrupts on this virtual CPU again, then handle the event in Linux. |

Linux pins the virtual CPU for the slice and takes no interrupt on it until the
slice is over. It does not hold the task's memory map lock, so another thread can
change a mapping meanwhile. Linux then sets `irq` and waits for the end of the slice
before it frees a page or relies on a revoked access right, and it advances the
translation epoch before the next slice. So a vCPU that does not yield holds up
the other thread. A translation or identification request temporarily hands the
slot back to Linux. Linux fills in the result and hands the same slot back
to the vCPU, which continues the slice. Only `TRAP` completes a normal slice.
To read the guest monotonic clock during the slice, add `clock_bias` to
the host's `CLOCK_UPTIME_RAW` value in nanoseconds.

## Virtual CPU exit

The vCPU must check `irq` during execution, atomically consume a pending
interrupt and yield promptly. Before handing the slot back to Linux,
add the number of completed instructions to `retired`, save the registers,
set `command = TRAP` and fill in `reason` as follows.

| Exit reason | Saved `regs.pc` | Other fields |
| --- | --- | --- |
| `TIMESLICE` | Next instruction to execute | Use this exit to yield for an interrupt. |
| `SYSCALL` | Instruction after the ordinary `SVC` | Save the call number and arguments as described below. |
| `PAGE_FAULT` | Faulting instruction, so Linux can retry it | Put the exact guest virtual address in `address` and the access type in `permission`. |
| `ALIGNMENT` | Faulting instruction | Put the misaligned guest virtual address in `address`. |
| `BREAKPOINT` or `UNDEFINED` | Address of the `BRK` or undefined instruction | Linux delivers the corresponding signal. |

On disconnect, wake waiting workers and stop them before unmapping memory.

## Guest address translation

Guest programs use ordinary Linux virtual addresses and system calls.
The vCPU implements the processor side of memory access. It asks
Linux to translate an address for the currently scheduled task. Linux
owns the page tables, decides permissions and resolves page faults.

For example, consider a program writing to a new anonymous mapping.

1. The program issues `mmap`. The vCPU returns `TRAP` with reason `SYSCALL`. Linux
   establishes the virtual mapping and returns a guest virtual address.
2. On the first store, the vCPU requests `TRANSLATE` with `WRITE_PAGE`.
   If there is no writable page yet, Linux returns `UINT64_MAX`. The vCPU
   reports `PAGE_FAULT` at the store so Linux can handle it.
3. If Linux resolves the fault and resumes the instruction, the vCPU retries
   translation. On success it writes at its own RAM base plus the returned
   page offset plus the low 12 bits of the guest address.

Apply these rules for every access, including instruction fetches and atomics.

- Request exactly one of `READ_PAGE`, `WRITE_PAGE` or `EXEC_PAGE`. Use a
  translation only for the granted access. Check every page touched by a
  cross-page access before writing. A valid page offset is 4 KiB aligned
  and below `machine.bytes`.
- Discard cached translations on a new attachment or a change in that vCPU's
  `translations` epoch. Linux advances the epoch on address space changes
  and translation flushes. Incremental checkpoints also invalidate writable
  grants so Linux can track writes in the next interval.
- With the `KOTUX_FEATURE_TLB_RANGES` offer a client may retain unrelated
  grants on an epoch change. At the start of `RUN_USER`, for each epoch
  `n` from the last observed epoch up to but excluding `translations`,
  discard all permissions for the 4 KiB guest pages in `[first, limit)`
  in `machine.tlb[cpu].spans[n % KOTUX_TLB_SLOTS]`. Invalidate aliases in
  instruction caches and hardware TLBs as well. The handoff publishes the
  entire interval. These slots belong to this live CPU only.
  **Flush everything** on first use, wraparound, more than 64 missed
  epochs, malformed bounds or any zero limit. Address space changes and
  checkpoint cuts that expire writable grants always use zero limits.
  No grants or log entries are serialized. The record format is unchanged
  and suspended guests still require the matching service executable.
  Clients without this offer must continue to discard all grants on any
  epoch change.
- With the `KOTUX_FEATURE_NEARBY` offer a client can store 1 in
  `machine.nearby_wanted` before it acknowledges `ATTACH`. Each granted
  `TRANSLATE`, and each `IDENTIFY` with a nonzero `kind`, then also describes the
  32 pages of the aligned group around `address` in `machine.nearby[cpu]`, as
  [Nearby.h](../include/kotux/Nearby.h) says. Such a word is as good as an answer
  of its own to the same question at that moment. Every rule for a translation
  holds for it, and expiring a guest page expires its word too. A zero, or a
  permission that is missing, says nothing. Ask then. Linux offers a writable page
  only if the next checkpoint looks at that page in any case. After an executable
  question the words also carry what `IDENTIFY` would answer, and `TRANSLATE` sets
  `kind` too. Compare the write epoch from before the question for these, as below.
- Never cache a refusal (`UINT64_MAX`). Ask again on the next access. Linux does
  not advance the epoch when it only maps a page or adds a permission.
- Exchange guest addresses and offsets. Keep host pointers, callbacks and
  Linux data structures out of protocol messages. The vCPU must treat Linux
  page tables and other kernel storage as opaque.

**Trust model.** Both peers can read and write the entire guest RAM mapping,
including pages used by Linux itself. A guest task has access only to the
pages Linux authorizes for it. Enforcing that distinction requires a trusted
vCPU implementation. The shared mapping alone cannot enforce guest permissions.

## ARM64 details

`x[0..30]` are the general registers. `sp`, `pc` and `thread` hold SP,
PC and TPIDR_EL0. The SIMD register file is 32 pairs of little-endian
64-bit words. Transfer NZCV, FPCR and FPSR with the general registers.
Do not carry an exclusive reservation across slices. User addresses are
below 2^39.

Kotux advertises a fixed ARM64 instruction set to guest programs. The
ELF auxiliary vector's `AT_HWCAP` mask is `0x7b` and `/proc/cpuinfo` lists
`fp asimd aes pmull sha1 sha2`. A vCPU running general guest software
must support those features. The feature bits exchanged during `ATTACH`
describe machine services and do not negotiate instruction support.

## Linux ARM64 system call delivery

For an ordinary `SVC`, advance `regs.pc` by four bytes before returning
`TRAP` with reason `SYSCALL`. For example, an `SVC` at `0x400080` returns
`regs.pc = 0x400084`. Linux uses the saved PC directly and rewinds it by
four bytes if the call needs to restart. The Linux ARM64 system call
number is in `x8` and the arguments are in `x0`–`x5`. Linux dispatches
the call for the scheduled guest task and returns the result in `x0`
on a normal return.

A fetch at exactly 2^39 is the synthetic signal return address. On failed
execute translation there, return `TRAP` with reason `SYSCALL` and `x8` set
to 139 (`rt_sigreturn`). Treat other failed fetches as execute faults.

## Executable mapping information

For `IDENTIFY`, put the guest virtual address in `address`, set
`permission = EXEC_PAGE` and put the translated guest RAM page offset in
`offset`. Linux rechecks the mapping. On success it replaces `offset`
with the file-relative byte offset of the requested address and supplies
a short diagnostic name in `image`. Keep the original RAM offset separately.

Read `kind` before using the result. Zero means unavailable, 1 a clean
ext4 page, 2 the protected main executable, and 3 another clean file page
that must be checked again before reuse. A name is never proof of file
identity. Observe the global writes epoch as well as the per-vCPU
translation epoch. Linux advances the writes epoch before it lets a task
write to a regular file from which `IDENTIFY` has inspected a page. Writers
of other files leave it alone. Read the epoch before sending `IDENTIFY` and
compare it again after checking the page contents.

## Guest buffers

Optional client operations that read or write guest buffers obey the same
page rules. Check address arithmetic, bounds and every output page before
an irreversible effect. If Linux must resolve a fault, retry at the same
PC. Never repeat a completed external effect.
