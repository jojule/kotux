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
