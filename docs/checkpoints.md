# Checkpoint lifecycle

A disk is a writable ext4 file with a sibling .machine directory. Treat
the pair as a unit. Store both on a local filesystem that supports file
cloning, durable synchronization, locking and atomic replacement.

1. With the virtual CPUs (vCPUs) still running, the service synchronizes the
   disk and prepares the copy of the changed RAM pages. It then parks the
   vCPUs, copies those pages and synchronizes and clones the disk. Ordinary
   saves can release the vCPUs after the cut. A final suspend also
   synchronizes and clones RAM and waits for durable publication.
2. The first save after a boot scans all of RAM. Later cuts track writes
   from vCPU translations and native first-write faults. At the barrier Linux
   advances translation epochs. Workers must discard writable grants. A failed
   cut merges the frozen write map back into the live map.
3. The service hashes the cut, writes the journal and state and publishes
   the authenticated current marker last. It then deletes the slot that the
   marker no longer names. Two generations remain: the current one and its
   fallback. A third exists only while a save runs. Never infer publication from
   filenames. Restoration verifies the marker, records, RAM, disk and
   kernel executable identity before using saved state.
   It reads all data of the disk image for that, in up to four threads. If
   several blocks are damaged, the error of the first one counts, as with a
   single thread. A save runs beside the guest and hashes the disk in one.
   After a suspend that has finished, a restore
   [reads neither RAM nor the disk image](#after-a-finished-suspend).
4. After a successful suspend, STATUS returns 4. A failed final checkpoint
   leaves state 5. Keep the instance alive for retry or continuation.
   The normal foreground path can cancel an unclaimed quiesce, also while the
   save before it is being published, or continue an already parked guest. A
   clean halt retires the live marker.
5. On process loss recover only a published generation. Work performed
   since that cut can be lost. Never start a cold boot over an ambiguous
   or unverified checkpoint. Preserve the original and work on a copy.

Live guest RAM and each saved base consist of files of 256 MiB, mapped side by
side. Every file is as long as guest RAM but holds data only in its own window,
so a page has the same offset in each of them. The first file is `working.ram` or
`1.ram`, the next ones are `working.1.ram`, `working.2.ram` and so on. The signed
state records the size of a window, and a restore uses that. A client that
can't map several files gets a single one.

Both processes map the live files, but nothing restores them. A clone shares
their extents, so each page that the guest writes later moves to a new one. When
every save made a clone, the file was in tens of thousands of pieces after a
few hundred saves. Flushing it and releasing old clones made each pause longer,
and restoring cloned the pieces too, so only a real boot helped.

An ordinary save therefore copies the changed pages. If they fit, they go to the
journal. Otherwise the service builds a new base from the previous generation
and those pages. A pause copies at most a quarter of guest RAM. It clones the
live files only

- for the first save after a boot, which has no write map yet, or after a
  restore at another image address, which has to check every kernel page
- if more has changed, or the volume lacks room for the copy
- after a failed save, because the previous generation may be damaged. Such a
  clone becomes the new base even if the changes would fit in the journal
- for a suspend or under memory pressure, which synchronize RAM in any case

A failed save deletes its files at once. They share their space with the live files,
so everything that the guest writes would take new space as long as they exist.

A base that shares extents with the live files is written out again in full once
the guest is quiet and no other clone has followed for 20 seconds. The guest
then overwrites its files in place again. This happens at most once a minute and
only if at least 1 GiB stays free. It reads and writes all of guest RAM, so it
never runs while the guest is busy. Large sequential writes bypass the page
cache to keep guest RAM resident.

On a Mac with 16 KiB pages, a small write may first have to read the rest of
the page. When building a new base, the service uses cached writes for at
least 1,024 runs of changed pages averaging at most four 4 KiB pages per
run. For each MiB with at least four partially changed host pages it asks
macOS to read just those pages ahead. Older SDKs omit this path. If the
filesystem declines the hint, the service resumes uncached writes. This
changes no saved bytes, sync requirements, client or provider interfaces,
or restore and kernel compatibility rules for halted and suspended disks.

A restore clones the base, in however many extents it is. Writing out new
live files first took 3 to 7 seconds per GiB on a phone. It happened again
at each restore until a save wrote a new base, because only the live files
were new.

Nothing in the pause should wait for storage or for memory. Neither should a
vCPU before it, because every program with a timer or other work on that vCPU
would wait as well. So a host thread prepares each save while Linux goes on, and
the save thread in Linux sleeps and asks again at every tick. The host thread
flushes the disk image, reads back changed pages that the OS has dropped and
claims the pages of the copy. If that takes more than half a second, or if the
guest has changed too much for the copy by then, the save clones RAM. While the
guest is busy, a sixteenth of guest RAM stays claimed for the next copy.

A clone needs all of RAM in storage. The host thread flushes it first, so the
pause only writes what the guest has changed since. With slow storage and a
guest that rewrites hundreds of megabytes, that can still take many seconds. The
service estimates it from the speed of the flush and a sample of the pages that
have changed since. If it is more than a second plus a twentieth of the time
since the last good cut, an automatic save gives up. The next attempt starts
after as long as the flush took, but not before two seconds. The limit grows,
and two minutes after the last good cut a save goes ahead in any case. Until
then the last save stays valid. A manual save never gives up. A suspend doesn't
wait for the host thread and skips this flush. It needs one in the pause in any
case, and another one before only takes time. If the request is cancelled, the
preparation starts again. With guest RAM in a single file, a save under memory
pressure skips the flush too.

A suspend has to write out everything that has changed. Programs that go on
changing files and memory in the meantime can make that take minutes, but iOS
gives an app about 30 seconds after it has left the screen. So programs wait from
the request on, before they return to user code. They hold no lock there, and no
part of a save needs a program. System calls under way go on. Signals wait, as
for a stopped process, but `SIGKILL` works. The programs go on if the suspend is
cancelled or fails, and in any case after 30 seconds. An ordinary save never makes
them wait.

The copy is written through a mapping and emptied before the file is closed, so
it stays in the page cache. An ordinary write would send it to storage during
the pause. Process memory is no alternative, since iPadOS ends the kernel
process at about 35 MiB.

For each mapped file, the OS lists the 256 KiB areas that were written to. Once
the list is full, a write to another area waits until older ones are in storage.
In Apple's public source the list has 2039 entries on devices with less than
8 GB, so 510 MiB of new or changed pages in one file could stop the guest for
seconds. Devices with 8 GB or more have 8179 entries. A file of 256 MiB has 1024
areas and can't fill either list.

A client that maps a single file needs a different protection. Only `fsync`
empties the list, so a host thread flushes RAM up to ten times a second while the
guest is busy. That can write far more to storage than the guest itself. Macs with
32 GB of usable memory or more have 32749 entries, which no guest can fill. They
leave the flush to the OS.

With several files that thread only keeps pauses short. A suspend and a save that
clones RAM need all of it in storage. So while the guest is busy, the thread flushes
RAM every ten seconds, and once more after the guest went idle, also with automatic
saves off. More often would only write the pages again that a busy guest keeps
changing. Under memory pressure, a host thread flushes RAM before the vCPUs stop.

This thread must not depend on Linux. A vCPU that waits for a full list also
holds up the Linux threads and timers on it. And before a cut Linux writes out
its files, which takes much longer with a full list. Only the pause of a save
stops the thread, after a running flush has finished or two seconds have passed,
and a copy of the [disk's block map](#disk-images).
`fsync` can miss a page that is written to while it runs. Such a page is no
longer in the list and reaches storage with the next `msync`, at the latest in a
suspend.

To compare variants on a Mac, set `KOTUX_PART_MIB` to 64, 256 or 0 for a single
file. This only exists there.

A backup keeps guest RAM in one `memory.ram`. Making one from several files
copies the used RAM instead of cloning it, which takes longer and needs that much
more space until the backup is gone. `EXPORT` does so while the guest is
suspended. An import clones `memory.ram` for each file and frees the rest of each
clone, so it copies nothing. A start removes RAM files that no saved generation
uses, but leaves the disks and states of unused slots in place.

### After a finished suspend

Reading and hashing guest RAM and the disk image takes nearly all the time of a
restore. After a suspend that has finished it can't find anything that Kotux is
responsible for: all files of the save were in storage before the marker named them,
and nobody writes to them after that. So a suspend leaves a signed note in the file
`clean`, and a restore that finds it reads neither.

- The note holds the slot, the generation and the signature of the saved state. It
  also holds three digests of the inode, size and modification time of files: one for the
  disk image, one for the files with RAM that the restore is going to use, and one for the
  base and the journal of the save. If the state
  or the image differs, the restore checks everything. So it does for a copy of the machine
  directory, after an import and after any write to the image. If only those files with RAM
  differ, it reads RAM.
- The saves after a restore need the digests of all pages. The suspend leaves its table
  of them in `clean.digests`, 8 MiB for each GiB of RAM. The restore compares the table
  with the digest of it in the signed state. If it doesn't fit, all of RAM is read.
- A suspend flushes RAM and clones it in any case. If it then writes a journal, the clone
  stays as `clean.ram`, `clean.1.ram` and so on. A restore gives these files the names of
  live RAM, and needn't apply the journal page by page. If the suspend writes a new base,
  the restore clones that as always.
- If the base or the journal has changed but the clone has not, the guest goes on with the
  clone. The next save doesn't build on those files. It writes all of RAM and the whole disk
  image anew, and the save before the changed one stays as its fallback. The same goes for a
  machine that continues in the process that has suspended it. If that process could not
  record which files the save has, or if the suspend has failed, they count as changed too.
  This save happens even if the client has turned automatic saves off, because a crash before
  it can leave nothing to restore.
- The note is written last, when the guest has stopped and nobody can cancel the suspend
  any more. That also goes for a suspend that takes over a save for memory
  pressure. Other saves, a failed suspend and one whose last directory sync
  failed leave no note. The note and the table are not flushed. If the power fails
  before they are in storage, the next restore reads what it can't trust.
- All of this is good for one start. It is deleted before the guest goes on, in a new
  process or in the one that has suspended it. A barrier makes sure that the note is gone
  from storage before anything is written to RAM. Without it, a power failure could bring
  back a note for a clone that has changed since. If that guest ends without another
  suspend, or crashes at once, the next restore checks everything. A restore that
  fails before it has the files with RAM and the disk ready leaves the note in place. If it
  had begun to use the clone, the next one applies the journal and reads RAM.
- A restore that has to go back to the save before always checks that one.
- The offline operations `KOTUX_BACKUP`, `KOTUX_CLONE` and `KOTUX_RESTORE` check
  everything, whatever the note says. `EXPORT` copies the save of a suspended machine
  without comparing it with its digests, so damage only shows at the import.

A restore that trusts the note finds nothing that storage has damaged since the
suspend, on the disk or in RAM. The guest then sees it as any other computer would. To
have everything checked once, delete `clean` before the start.

### Connections

Outgoing TCP connections do not outlive the kernel process. After a restore
in a new process, the next packet that the guest sends on an old connection
gets a reset, so programs fail at once and can connect again. If the process
lives on but the host has revoked a socket, GOLP resets that connection.
UDP sockets and listeners are opened again.

During continuous two-way audio, automatic saves resume after 30 seconds
since the last cut. Stop or expiry allows a save on the next eligible poll.
Manual-only mode, writer backoff and minimum spacing still apply. An
explicit save or suspend bypasses audio deferral. This bounds deferral,
not time to publication. A busy CPU can still delay the barrier. The
background flush of guest RAM pauses during two-way audio.

For each completed attempt, CAPTURE_WAIT_MS measures the time from the
first explicit request or the automatic decision to the capture barrier.
It includes time queued behind a writer, filesystem sync, the preparation
described above and CPU rendezvous.
PAUSE_MS and DURATION both start at the barrier. Add CAPTURE_WAIT_MS to
DURATION for request-to-finish latency. Check LAST_ERROR before treating
the generation as durable.

A local `N.state` slot can hold a raw format 8 record or a format 9
envelope. Its three little-endian 64-bit words give the format, generation
and uncompressed byte count. The payload is the format 8 record without
its tag, encoded with Apple's `COMPRESSION_LZ4`. A single HMAC-SHA256 tag
covers the header and payload. The reader authenticates before decoding,
bounds the output to 64 MiB including the tag and checks the exact length
and generation. All kernel identity and layout checks still apply.

The writer keeps the raw format when compression would not shrink the file
or cannot allocate its buffers. Either slot can be raw or compressed.
Only the local state record changes. The mapped RAM files, journals and
disk clones retain their layouts. Exports still write a signed, flattened
format 8 `execution.state` so existing backup readers can use it with the
matching kernel and original key.

The record contains native kernel state. It is not portable across arbitrary
builds or safe to deserialize from untrusted sources. Local authentication
protects integrity only while the key and storage are trusted. Neither the
checkpoint nor the disk provides encryption.

Guest RAM holds many addresses of kernel functions and static objects, and the
OS loads the executable at a random address. The service therefore maps its
image a second time at a fixed address and runs the kernel there. It reads the
list of the image's own pointers from the executable and points them to that
mapping. A restored guest finds everything where it was. `dmesg` shows the
distance between both mappings as `Kotux image offset`.

The service tries a short list of addresses in the same order each time. If
none works, the offset is 0, `dmesg` lists every address with the failed step
and its error, and the kernel runs where the OS loaded it. The native visionOS
framework always does. A restore then adjusts every 8-byte value in kernel
memory that lies within the old image range. That includes numbers which only
look like such an address, for example a time of 4.3 seconds in nanoseconds.
Before 1.0.5 every restore worked like this, and a guest could crash soon after
one. The two numbers that caused these crashes now stay out of the range, but
others still fall into it, such as the size of an open file of 4.3 GB. The disk
driver itself keeps no such number on its stack while a task sleeps in it.

Code and data are the same memory in both mappings. Constant data is a copy,
because newer devices protect it in hardware and allow no second writable
mapping.

The write tracker uses the SIGBUS disposition and per-thread signal stacks.
A host embedding the service in-process must account for this. Darwin
outputs into guest RAM must be marked before a syscall writes to them.
Use a verification build when introducing new device or memory paths.
See [release compatibility](releases.md) for upgrades.

### Bursts of guest work

The guest polls ten times per second whether a save is due. If work starts after
a pause, the last cut already holds everything from before it, so the save waits
for the first poll that finds the guest quiet, or for one second. A short command
finishes without being stopped. A
flush of guest RAM that is running by then can delay the save a little more.
Under steady load the second counts from the last cut and the interval
between saves does not change. The work that a crash can lose is bounded as
under steady load.

Explicit requests, memory pressure and audio scheduling do not wait.

### Rest between automatic saves

A busy guest changes the same pages again and again, and each save writes them all.
Even a save with few changes writes several megabytes, mostly for the state of the
kernel. So while the guest works, automatic saves rest after each save for as long
as the bytes that it wrote take at 5 MB/s, but for 3 seconds at least and 10 at most.

The rest ends early once the guest has been quiet for two seconds. Finished work is
then saved within a few seconds. After a failed save the next attempt waits 15
seconds. Suspends, explicit saves, memory pressure and saves around a call do not
wait for the rest.

If a guest that works is ended without a suspend, the rest and the time of two saves
with their preparation can be lost, usually less than 15 seconds of work. Input
can add two seconds, a failed save adds its own time and 15 seconds, and a save that
gives up adds more, see above. A client must not take the age of the last generation
as a sign of a problem before that.

### Interaction-aware scheduling

The default is `KOTUX_LEGACY`. When `ATTACH` offers `KOTUX_FEATURE_INTERACTION`,
a client may set `control->interaction.policy` to `KOTUX_CLASSIFIED` or
`KOTUX_FEEDBACK` and classify user events before IPC.
See [Interaction.h](../include/kotux/Interaction.h) for fields and constants.
Use uptime nanoseconds and publish one timestamp per human action, even if
a paste is split or a display write retried. Classify terminal text as typing
(200 ms), desktop keys and active gestures as navigation (650 ms). A response
token also updates navigation. In feedback mode clear it with compare-exchange
only after matching visible feedback. The token expires after 1.8 seconds.
Unclassified traffic still counts toward ordinary save eligibility. Policy
zero keeps legacy desktop scheduling.

All three windows end three seconds after the capture start of the last
successful publication, or two seconds after a save was first due if that is
later. Cold starts, restarts and failed saves cannot defer the next eligible
attempt for typing. The service allows one post-sync veto before parking.
Requests, pressure, manual mode, duplex scheduling and retry backoff retain
priority. This bounds input deferral only. It cannot bound publication latency.

`KOTUX_PREFLUSH` records the start of the preparation, `KOTUX_SKIPPED` a veto or a
save that gave up. `control->interaction.preflush` has no effect any more.
`KOTUX_ROTATE` comes first in the pause. `KOTUX_RAM_CLONE` marks the start of the
copy or, after `KOTUX_RAM_SYNC`, of the clone.

The optional trace in the shared mapping records CLOCK_UPTIME_RAW,
generation or interaction token, phase and reason. Read only under the
nonblocking busy flag, index modulo KOTUX_TRACE_COUNT and count drops.
Use `KOTUX_TRACE_INPUT` (event 1) for an input timestamp. The
`KOTUX_INPUT` service mask belongs to the virtual device interface.
Do not reconstruct exact intervals from a trace with drops.

### Disk images

The disk image of a cut is a clone that shares its blocks with the live
disk. Both files also share one block map, and APFS copies it before the next
write to either of them. For a large or fragmented disk this takes tens to
hundreds of milliseconds. Meanwhile nobody can read or write the file that is
being written to. No vCPU waits for that. Guest tasks that have to
[sleep in Linux](architecture.md#disk-access).

- If the guest has not written to its disk since the last published cut, the
  new image is a clone of the previous one. The live disk stays as it is, so
  an idle guest causes none of this work. The save after a failed one always
  clones the live disk.
- Otherwise the writer of an ordinary save rewrites the first 512 bytes of the
  new image with their own contents, before it hashes the image. The image gets
  the copy, and the live disk keeps the old map for itself. The guest can read
  its disk all the time. Its writes wait until then, because one of them would
  start another copy for the live disk. A suspend request waits for the rest of
  the save in any case.
- When the guest goes on after a suspend, the image is published, and nothing
  may write to it any more. A restore starts with a clone too. There the first
  guest write starts the copy for the live disk on a host thread. Before the copy
  the thread lets a flush of guest RAM finish, for up to two seconds and only if
  the guest needn't stop soon. Writes wait all that time, reads only during the
  copy. The next save waits as well, before it stops the vCPUs. A guest that
  doesn't write causes no copy.

The background flush of guest RAM pauses during a copy. If the save has cloned
RAM, the flush can't finish before the copy does, and a vCPU that writes to one
of the pages being flushed waits for it. Right after a cut these are the pages
that every vCPU needs first. Once the guest has changed 1000 areas of 256 KiB
since the cut, the flush goes on anyway, to keep room in the list described
above. The list can still fill up if the save has only copied its pages and the
guest changed very much before and after it.

With `KOTUX_AUDIT` set, the fault test executable compares the live disk
with the recorded hashes before it reuses an image, and then prints
`audit unchanged disk`.

Every clone makes APFS move the blocks that the guest writes next. The image
breaks into more pieces with each save and stays that way across boots. The
block map grows with it, and APFS takes longer to copy it: about 0.1 s on a
phone with 30000 pieces and 0.4 s with 116000. Checking such an image after a
crash takes up to twice as long.

No start waits for a repair. An image with 20000 pieces or more is repaired
while the guest is idle, in short rounds. Each has two seconds from its beginning, but at least
one for writing. That is a target, because a single call to APFS can't be interrupted, and the
last flush and the clone for the next save come after it.

1. A round follows an automatic save if the guest has done nothing for about ten
   seconds and has not written to its disk since the save before. The thread
   that made the save goes on with it, at low priority. It needs 2 GiB of free
   space, and it doesn't begin during a call, under memory pressure, on a hot
   device or in low power mode.
2. It counts how many pieces of the image of that save begin in each block of 1 MiB, and
   clones the image to `repair.tmp`. It takes the worst blocks, up to 512 in a round,
   and leaves out blocks in fewer than four pieces. For each of them it frees the
   block in the clone, writes it in one go, reads it back and compares it with the
   digest in the saved state. Writing a block again without freeing it doesn't
   help, because APFS keeps the borders of its pieces. At the end it clones
   `repair.tmp` to `repair.new`. Each of the two has a block map of its own.
3. After each block and each longer step, and now and then while it counts the pieces, it
   looks whether the guest runs, writes or gets input, or whether a save, a suspend or a halt
   has been asked for. Then it ends at once, and what it has done is not used. If two seconds
   are not even enough to count the pieces, the next round may count for twice as long, up to
   16 seconds, until it is fast enough again. Counting only reads. The time for writing never
   grows.
4. The next cut exchanges `repair.tmp` with the live disk if the guest has not
   written to that since the save. Both hold the same data then. The exchange is one
   rename and one `dup2()`, so host threads and Linux go on with the same
   descriptor. `repair.new` becomes the image of that save. So nobody has to wait
   for a copy of a block map afterwards.
5. If the guest has written, or if a round was of little use because free space is in
   small pieces too, the next one waits for a minute, twice as long after each such
   round in a row, and for an hour at most. After an error it waits for an hour.
6. Rounds go on until the image is in fewer than 5000 pieces, or until few of its
   pieces are in blocks that are worth it.

The published images never change. The live disk only does in a cut, and only for a
complete file with the same data. If the exchange can neither be finished nor undone, this save
fails and so does every later one of this process. Before and after the exchange the service makes sure
that the names stand for the files that the round has made. If the process ends in
between, the next start uses the published save as always. Breaks at holes don't count as
pieces, because a copy would keep them. Each round that has written something also writes a line
to the console.

With automatic saves off there are no rounds. Such a guest wears its image out far more
slowly, because each suspend makes only one clone.

A round needs about 3 MB of memory. While it copies a block map or deletes the old live
disk, APFS can hold up other flushes. On a Mac with an image in 110000 pieces, a small
flushed write took 6 to 20 ms around an exchange and a suspend 70 to 175 ms, as without a
repair.

Deleting an image in many pieces can take a second, and nobody waits for that either.
A suspend sets the oldest image aside as `repair.old` and deletes it once the client has
been told. A save for memory pressure does the same, and deletes it when the guest goes on. A
restore renames the `previous.ext4` of the start before to `repair.tmp`, or to `repair.new`
if an earlier process has left a file of that name. The first save while the guest is quiet
deletes these two, also what a round or an exchange has left, or the next suspend does. After
a minute, or once less than 8 GiB of space are free, a thread does it in any case, because
such a file holds on to all blocks that the guest has overwritten since. An automatic save
that is due meanwhile begins after that, and the guest runs on. If a save fails, a
finished copy goes as well. A process that is killed during such a call keeps its locks until
the call returns. The next start waits for them, for up to three seconds.

### Restoring block I/O state

Linux bio vector counts and reference counts are individually zero-extended
in the pinned kernel. The previous packed word for 256 vectors and one
reference could be mistaken for an image address during restore. The
general pointer heuristic remains in use.

### Dynamic per-CPU state on process replacement

Linux allocates more per-CPU data as services and cgroups are created. The
allocation handles now retain addresses in fixed guest RAM. Static per-CPU
symbols continue to use the kernel image offset, which is adjusted when the
image moves in a new host process. This keeps saved allocation handles valid
across a save, suspend and resume, including when Docker has created several
cgroups.

A suspended checkpoint is tied to the exact kernel executable UUID. Restore a
checkpoint made by an older build with that build's executable, then halt the
guest before starting it with this change. Halted disks boot normally with the
new kernel. Clients without Docker or other dynamic per-CPU users require no
special handling.

### Page tables with more than 4 GiB of guest RAM

Without a fixed image address, the relocation scan omits Linux pages typed as
page tables. Their entries
encode guest physical frame numbers, never native image pointers. At more than
4 GiB of guest RAM, some valid entries have numeric values inside the Mach-O
image address range. Adjusting those entries would redirect mappings after
resume. Other kernel pages still retain pointer relocation, including
unaligned pointers into image data.
