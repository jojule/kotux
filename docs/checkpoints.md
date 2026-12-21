# Checkpoint lifecycle

A disk is a writable ext4 file with a sibling .machine directory. Treat
the pair as a unit. Store both on a local filesystem that supports file
cloning, durable synchronization, locking and atomic replacement.

1. The service parks virtual CPUs (vCPUs), synchronizes RAM and disk and takes
   immutable clones. Ordinary saves can release the vCPUs after the cut.
   A final suspend waits for durable publication.
2. The first save scans RAM. Later cuts track writes from vCPU translations
   and native first-write faults. At the barrier Linux advances translation
   epochs. Workers must discard writable grants. A failed cut merges the
   frozen write map back into the live map.
3. The service hashes the cut, writes the journal and state and publishes
   the authenticated current marker last. Never infer publication from
   filenames. Restoration verifies the marker, records, RAM, disk and
   kernel executable identity before using saved state.
4. After a successful suspend, STATUS returns 4. A failed final checkpoint
   leaves state 5. Keep the instance alive for retry or continuation.
   The normal foreground path can cancel an unclaimed quiesce or continue
   an already parked guest. A clean halt retires the live marker.
5. On process loss recover only a published generation. Work performed
   since that cut can be lost. Never start a cold boot over an ambiguous
   or unverified checkpoint. Preserve the original and work on a copy.

During continuous two-way audio, automatic saves resume after 30 seconds
since the last cut. Stop or expiry allows a save on the next eligible poll.
Manual-only mode, writer backoff and minimum spacing still apply. An
explicit save or suspend bypasses audio deferral. This bounds deferral,
not time to publication. A busy CPU can still delay the barrier.

For each completed attempt, CAPTURE_WAIT_MS measures the time from the
first explicit request or the automatic decision to the capture barrier.
It includes time queued behind a writer, filesystem sync and CPU rendezvous.
PAUSE_MS and DURATION both start at the barrier. Add CAPTURE_WAIT_MS to
DURATION for request-to-finish latency. Check LAST_ERROR before treating
the generation as durable.

The record contains native kernel state. Its address relocation relies on
classification of pointers in the saved image. It is not portable across
arbitrary builds or safe to deserialize from untrusted sources. Local
authentication protects integrity only while the key and storage are
trusted. Neither the checkpoint nor the disk provides encryption.

The write tracker uses the SIGBUS disposition and per-thread signal stacks.
A host embedding the service in-process must account for this. Darwin
outputs into guest RAM must be marked before a syscall writes to them.
Use a verification build when introducing new device or memory paths.
See [release compatibility](releases.md) for upgrades.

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
successful publication. Cold starts, restarts and failed saves cannot defer
the next eligible attempt for typing. The service allows one post-sync veto
before parking. Requests, pressure, manual mode, duplex scheduling and retry
backoff retain priority. This bounds input deferral only. It cannot bound
publication latency.

For an ordinary automatic save, the service asks the OS to begin writing
back guest RAM before parking the vCPUs. This is the default under
`KOTUX_LEGACY`. With `KOTUX_CLASSIFIED` or `KOTUX_FEEDBACK`, set
`control->interaction.preflush` to a nonzero value to enable it. Explicit
requests, pressure saves and duplex cuts bypass this step.

`KOTUX_PREFLUSH` records an attempt. If the asynchronous hint fails, the
save continues. With the vCPUs stopped, the service still synchronizes
RAM and disk and takes both clones before it can publish the checkpoint.

The optional trace in the shared mapping records CLOCK_UPTIME_RAW,
generation or interaction token, phase and reason. Read only under the
nonblocking busy flag, index modulo KOTUX_TRACE_COUNT and count drops.
Use `KOTUX_TRACE_INPUT` (event 1) for an input timestamp. The
`KOTUX_INPUT` service mask belongs to the virtual device interface.
Do not reconstruct exact intervals from a trace with drops.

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

The relocation scan omits Linux pages typed as page tables. Their entries
encode guest physical frame numbers, never native image pointers. At more than
4 GiB of guest RAM, some valid entries have numeric values inside the Mach-O
image address range. Adjusting those entries would redirect mappings after
resume. Other kernel pages still retain pointer relocation, including
unaligned pointers into image data.
