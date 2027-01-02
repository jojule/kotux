# Changes

## Unreleased

- Let a host keep selected files off the Linux disk, for example logins. Programs find them
  under their usual paths, and the host stores them and decides who may use them. The disk
  refuses files with their names, whichever way a program tries to create them. This is off
  unless a host asks for it. Linux then has no trace of it, and saved machines are the same
  as before. See [Protected files](docs/protected-files.md).

## [1.1.1](https://github.com/jojule/kotux/releases/tag/v1.1.1) · 2026-12-31

- Restore a suspended machine without reading its RAM and its disk image. After a suspend
  that has finished, all files of the save are in storage and nobody writes to them any
  more. A signed note says so, and it is good for one start. The suspend also leaves the
  digests of all pages and the clone of RAM that it makes in any case. On a phone with 1 GiB
  of RAM and 5.3 GiB on the disk, a restore takes 0.1 instead of 4.3 s. After a crash or
  a failed save, everything is still compared with its digest. So are the disk image and the
  files with RAM if they have changed since the suspend. See
  [After a finished suspend](docs/checkpoints.md#after-a-finished-suspend).
- Don't rewrite a fragmented disk image before a restore or a boot any more. That took
  almost 20 s on the same phone. While the guest is idle, repair the worst blocks instead,
  in rounds of a few seconds and in a copy that takes the place of the live disk if
  the guest has not written to it.
- Don't copy a fragmented RAM base before a restore either. That took 3 to 7 s for 1 GiB,
  and again at each restore until a save wrote a new base.
- Report a suspend before the oldest disk image is deleted, and keep the disk image that the
  start before has replaced until the guest is quiet, but for a minute at most. A restore used
  to wait for that one. Deleting an image in many pieces takes up to a second.
- Wait up to 3 s for a kernel that has been killed, not 0.75. While it clones or deletes a
  file in many pieces it can't end, and a start right after that could fail with "Resource
  temporarily unavailable".
- Don't count holes as pieces of a disk image. Newer systems describe them like data, so a
  sparse image could look fragmented.
- Ask APFS for the next hole of a file once per stretch of data instead of once per
  megabyte. It looks at all pieces of the file on the way. With RAM in small pieces that took
  several times as long as reading it. Restores and the first save after a boot are faster.

## [1.1.0](https://github.com/jojule/kotux/releases/tag/v1.1.0) · 2026-12-28

- Write far less to storage while the guest works. iPadOS and iOS keep a short list
  of changed areas for each mapped file. So that it never filled up, guest RAM was
  flushed up to ten times a second, which wrote the same pages again and again.
  Guest RAM now lies in files of 256 MiB, which are too small to fill their lists,
  and is flushed every ten seconds. A client that can map several files says so in
  `START`, see the [protocol](docs/protocol.md). Others still get a single file.
- Rest between automatic saves while the guest works, for 3 to 10 seconds depending on
  how much the last one wrote. They used to follow each other about once a second.
  If a busy guest ends without a suspend, up to about 15 seconds of work can be lost.
  Finished work is still saved within a few seconds, and a suspend saves everything.
- After a failed save, write a complete new base also if little has changed. Small
  saves and suspends kept building on the previous generation, and kept failing if
  one of its files was damaged or missing.
- Check the disk image with four threads when a machine is restored. A single one read
  and hashed all of its data, which took most of the time of a restore. Every block is
  still compared with its saved digest.
- Delete the files of a failed save at once. On a nearly full volume they kept the
  space that the next save needed, and saves could fail until the guest was halted.
- Use checkpoint format 8, which records the size of the files of guest RAM. A backup
  still holds guest RAM in one file. Making one now copies the used RAM.
- Run user code without holding the mmap lock, and page faults with the lock of their
  own mapping only. In a program with several busy threads, `mmap()`, `munmap()` and
  `mprotect()` used to wait until all of them had trapped, usually for the next tick.
- Leave idle virtual CPUs alone when a mapping changes. They compare a counter when
  they return to the program, and drop their translations only if something changed.
- Let programs reserve up to 341 GiB of addresses in one piece instead of 170. .NET ended
  with "GC heap initialization failed" unless its heap was limited. `mmap()` now searches
  downwards from the stack, as on other 64-bit ports.
- Describe the 32 pages around an address when a client asks for one, if it wants that
  (`KOTUX_FEATURE_NEARBY`). About a sixth of the questions is left. Older clients work
  as before.
- Wake the port forwarding when there is something to do. It used to look for data and
  for new connections at every tick, so an answer over a forwarded port took 12 ms
  instead of 0.15, and each open port cost CPU time all day.
- Keep a forwarded connection open until both sides have ended. A visitor that closes its
  sending side after the request got no answer. If nothing moves for 60 seconds after the
  first end, it is closed.
- Never use the host's number of a forwarded connection from before a restore. It could
  belong to a new connection by then, which then stood still or could get old bytes.
- Map up to 16 pages at once for a program that fills fresh memory from one end to the
  other.
- Let the scheduler use idle virtual CPUs. It did not know that they share a cache and
  let a woken task wait behind a busy one.
- Let an idle virtual CPU wait for up to 50 µs in a low-power state before it sleeps, as
  long as that pays off, and share its next deadline with the timer thread in memory.
- End waits of up to 20 ms on time. A sleep of 10 ms ended 1.2 ms late.
- Read ext4's journal ahead. `fsync()` often waited until the OS had read the old
  contents of the journal from storage, and the virtual CPU with it.
- Copy the vector registers only when a task switches or needs them, look up the current
  task once per function, and use single instructions for atomic exchanges, bit
  searches and short copies.
- Report the address of the program to seccomp filters and in `SIGSYS`. They saw an
  address inside the kernel.
- Count page faults once in `getrusage()` and `/proc/PID/stat`.
- Let a guest task sleep in Linux while the disk waits for storage. The disk driver
  used to wait on a virtual CPU, and every program with a timer or other work on
  that CPU stood still too: at each flush, while the OS held up writes because a lot
  of data was on its way to storage, and after each save for as long as APFS copied
  the block map of the disk image, up to seconds with a fragmented one.
- Let the guest read its disk while APFS copies the block map after a save. Only
  writes wait.
- Read and write up to 1 MB of a disk request with one host call instead of one for
  every 4 KB, and let other tasks run between the calls. On a Mac this almost doubles
  the speed at which large files reach storage.
- Pause the background flush of guest RAM during that copy. After a save that had
  cloned guest RAM, it could not finish earlier, and a virtual CPU that wrote to
  one of the pages being flushed waited as well.
- Leave out the constant flush of guest RAM on Macs with more than 32 GB. Their
  list of changed areas is long enough for any guest. This more than halves what a
  busy guest writes to storage there.
- Decode zlib streams for guest programs. `/dev/kotux-inflate` passes them to
  Linux's own inflater, which runs natively.
- Keep connections to the SSH port that a client passes at the start when the time
  of a session is over. The relay used to end all of them if it noticed the
  deadline before the session was closed.
- Serve 64 forwarded connections at once instead of 16, and let 64 more wait in line.
  A browser keeps up to six for each server, so a page with three of them could load
  only in part. Idle connections beyond 16 cost no additional CPU time.
- After a restore, no longer close a descriptor number of the process before. It could
  stand for any other file by then. This needed a connection that ended within 20 ms
  before the save while it waited for memory.
- Copy aligned values of 2 and 4 bytes to and from programs at once, also at the end
  of a longer copy. Another thread could see half of one, and crash if a `pwrite()`
  changed code that it was running. `sendfile()` and similar calls that write to a
  mapped file can still split such values.

## [1.0.9](https://github.com/jojule/kotux/releases/tag/v1.0.9) · 2026-12-24

- Prepare a save on a host thread while Linux goes on. The save thread used to
  wait for storage on a virtual CPU, and every program with a timer or other work
  on that CPU waited too. With slow storage that took up to two seconds at every
  save, and far longer if more than a quarter of guest RAM had changed.
- Put off an automatic save whose pause would take more than a second plus a
  twentieth of the time since the last one. It goes ahead after two minutes in any
  case. A manual save or a suspend is never put off.
- Start a suspend sooner while an automatic save is being prepared, and leave out
  a flush before it that only took time.
- Write a disk image out again when a machine starts, if it is in 20,000 pieces or
  more. Each save breaks it into more, and the guest's disk then stands still for
  a moment after every save, for up to two seconds with 130,000 pieces. This needs
  free space of four times its size. The console shows the number of pieces and
  why an image was not written again.
- Wait up to 250 µs in a low-power state for the other side of the machine channel
  before sleeping. Rebuild the client to get the full benefit. Clients built with
  an older header still work.
- Interrupt only the CPU that took a page fault when the fault makes a page
  present. A client must not cache a refused translation.

Machine ABI 1.0 and checkpoint format 7 are unchanged. Restoring a suspended
guest still requires the executable that saved it.

## [1.0.8](https://github.com/jojule/kotux/releases/tag/v1.0.8) · 2026-12-24

The first three changes fix errors that can cost work.

- Publish exactly the guest RAM that a suspend has hashed. A CPU that was slow to
  fall asleep for a save could still write to its stack after the save had copied
  it. A suspend with more than 16 MiB of changed memory then reported success, but
  the next start found an integrity failure and went back to the save before it.
  This error came with 1.0.5. On a Mac under heavy load it hit 6 of 135 suspends.
  A CPU that stops for a save also no longer wakes those that already sleep.
- Keep memory that a program writes after `madvise(MADV_FREE)` or after a read from
  swap. Linux did not notice such writes. When memory ran short, it dropped the
  pages, and the program found zeros or old data. All earlier versions have this
  error. Files on disk that a program changes through a shared mapping were not
  affected.
- End a stack trace whose frame pointers lead back down the stack. When a CPU
  was held or the guest's process was frozen for more than 21 seconds, Linux
  could report a stall and print the stacks of running tasks. Their frame
  pointers are out of date and could form a circle. The report then never ended,
  and the guest hung for good. All earlier versions have this error.
- Suspend faster under load. Programs now wait from the request on. They used to
  go on changing files and memory until the vCPUs stopped, so there was always
  more to write. On a Mac with storage slowed to 300 MB/s, the median of eight
  suspends fell from 16 to 7 seconds. With 100 MB/s it changed little.
- Let a client cancel a suspend while the save before it is still being published.
- Continue the guest's clock from where the vCPUs stopped when a suspended guest
  goes on in the same process. The time to write out the last save used to count,
  and Linux could take it for a stalled CPU.

Machine ABI 1.0 and checkpoint format 7 are unchanged. Restoring a suspended
guest still requires the executable that saved it.

## [1.0.7](https://github.com/jojule/kotux/releases/tag/v1.0.7) · 2026-12-24

- Take a contended lock with LDAR, and use it for all acquire loads. Since
  1.0.6 an unlock and a later lock on the same CPU did not order everything
  that Linux relies on, and RCU even needs a full barrier there.
- Do not handle a page fault while Linux copies with page faults disabled. A
  program that wrote a file from its own, not yet touched mapping of the same
  page waited forever for a page lock that it held itself.
- Repeat the page fault when another thread takes the page away before a system
  call has copied to or from it. A fork at that moment made the call stop
  halfway or fail with `EFAULT`.
- Write only the used part of a signal frame. The kernel cleared all 4.7 KB.
  Linux does not touch the reserved part just below the old stack pointer.
  libffi 3.4 has the arguments of a call there for two instructions, so a
  signal at that moment made Python call a function with zeros.

Machine ABI 1.0 and checkpoint format 7 are unchanged. Restoring a suspended
guest still requires the executable that saved it.

## [1.0.6](https://github.com/jojule/kotux/releases/tag/v1.0.6) · 2026-12-23

- Flush guest RAM from a host thread of its own. The flush used to stop while
  Linux wrote out its files before a save. With a limit like an iPad's, a guest
  under heavy load on a Mac could then wait for storage for over a minute.
- Deliver pending interrupts in `cond_resched()` too, so that a long loop in
  the kernel does not delay timers and other CPUs.
- Use single host instructions for Linux's atomic operations, acquire and
  release, and plain accesses for per-CPU data. The generic versions took a
  spinlock or masked interrupts for each one.
- Order the scheduler's lock, TLB flushes and terminal launches with explicit
  full barriers instead of relying on those of the slower operations.
- Keep the first disk write after an automatic save from waiting while APFS
  copies the block map of the disk. The writer thread now causes that copy.
  A save of an unchanged disk clones the previous image and causes none.
- Let a command that starts after a pause finish before the automatic save
  that its work makes due. The save waits for at most one second.

Machine ABI 1.0 and checkpoint format 7 are unchanged. Restoring a suspended
guest still requires the executable that saved it.

## [1.0.5](https://github.com/jojule/kotux/releases/tag/v1.0.5) · 2026-12-23

- Fix crashes and stuck timers after restoring a guest in a new process. The
  kernel image had a different address there, and the restore also changed
  numbers that looked like its old addresses. The kernel now runs at the same
  address in every process, so nothing has to be changed. Where that isn't
  possible, as in the native visionOS framework, the two numbers that caused
  the crashes no longer look like addresses.
- Copy the changed pages in a save instead of cloning live guest RAM. The
  clones broke its file into ever smaller pieces, so pauses took longer with
  use until the guest was booted again. Only the first save after a boot,
  suspends and very large changes still clone.
- Flush the disk, and RAM if it will be cloned, before pausing guest CPUs. The
  pause only waits for what changed since then.
- Flush guest RAM in the background, also with automatic saves off. iPadOS keeps
  a short list of changed areas for each file, and the guest had to wait for
  storage each time it was full.
- Keep two saved generations instead of up to three, and delete the older one
  after each save instead of during the next pause.
- Preserve dynamic per-CPU allocations when resuming in a new host process,
  including guests running multiple Docker containers.
- Skip page tables during checkpoint pointer relocation so guest physical
  addresses above 4 GiB remain intact.
- Compute CRC32C with the host CPU's instructions instead of a byte table.
  ext4 checksums several blocks for every file it creates or changes.
- Return at once when no interrupt is pending instead of walking every
  source each time Linux enables interrupts.
- Leave out four clock reads for each vCPU slice. Two of them only served a
  debug message about slices longer than 50 ms, which is gone.
- Advance the writes epoch only for files that a client has identified as
  code. Creating or writing any other file no longer makes clients check
  their code again.
- Fix a guest panic that any program could cause by closing a UDP socket. Two
  sockets that shared a port were enough when one of them connected, as
  servers do for each client. So were twelve sockets in one port hash slot.
  The twelfth also had no network access, and a refused bind left its host
  port open. Taking the network interface down led to the same panic.
- Fix a crash while receiving TCP data when the guest's memory is too
  fragmented for a large segment. The GOLP driver now sends smaller ones, and
  tries again shortly if none fits. The data waits in the host socket.
- Reset a TCP connection when the host has lost or revoked its socket, for
  example while an app was suspended. The kernel stopped, or the connection
  hung.
- Send resets with the sequence number that the guest expects. A connection
  from before a restore now fails on the next packet. It used to hang until
  the guest gave up.

Machine ABI 1.0 and checkpoint format 7 are unchanged. Restoring a suspended
guest still requires the executable that saved it.

## [1.0.4](https://github.com/jojule/kotux/releases/tag/v1.0.4) · 2026-12-21

- Fix intermittent data corruption during concurrent network receives.
  The GOLP driver now uses a separate receive buffer for each guest CPU
  so another CPU cannot overwrite bytes while a packet is being copied.
  Machine ABI 1.0 and checkpoint format 7 are unchanged.

## [1.0.3](https://github.com/jojule/kotux/releases/tag/v1.0.3) · 2026-12-19

- Fix intermittent TCP timeouts and socket reference-count warnings.
  Queued events now take a reference to a live socket by ID. Late events
  for closed sockets are ignored, including during concurrent UDP turnover.
  Machine ABI 1.0 remains unchanged.

## [1.0.2](https://github.com/jojule/kotux/releases/tag/v1.0.2) · 2026-12-19

- Fix a guest freeze when UDP socket teardown overlaps TCP traffic.
  The network driver now defers local interrupts until it releases
  the shared socket table lock. Machine ABI 1.0 remains unchanged.

## [1.0.1](https://github.com/jojule/kotux/releases/tag/v1.0.1) · 2026-12-19

- Fix guest CPU accounting so Linux reports user and system time separately.
  Existing Machine ABI 1.0 clients require no changes.

## [1.0.0](https://github.com/jojule/kotux/releases/tag/v1.0.0) · 2026-12-18

- Linux 6.18.68 with a Darwin port based on arch/ish and ARM64 guest userspace.
- Adapted iSH memory allocation, Mach-O linking and IPv4 listeners to the
  Linux 6.18 tree. See [upstream sources and changes](AUTHORS).
- Kotux Machine ABI 1.0 for virtual CPUs, guest memory and virtual devices.
- Terminal and desktop channel profiles, virtual graphics, input, audio and files.
- Local checkpoint format 7 with matched executable recovery.
- Bounded duplex audio deferral, opt-in interaction scheduling and capture wait timing.
- Guard Linux block I/O counters against address relocation during restore.
- Optional per-CPU invalidation ranges and shared address space optimizations.
- Name dirty-page verification builds with the `-verify` suffix. Update
  Xcode settings to `KOTUX_VERIFY_DIRTY` and read `verify_dirty` in new manifests.
- Native build and boot probe, Swift extension and visionOS framework adapter.
