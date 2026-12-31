# Virtual devices

## Boot and consoles

Local boot runs `/bin/bash` with the built-in [supervisor](../kernel/local-init)
on `/dev/kotux-init`. After mounting proc, sysfs, devpts and temporary
filesystems it runs `/etc/kotux/init` if executable. That file replaces the
supervisor and owns guest startup and shutdown. The default expects a
Debian-style image with bash, util-linux, iproute2, a `dev` account and a
root home. [Nonlocal boot](networking.md) uses `/sbin/kotux-init` from
the disk instead.

**First boot can modify the guest disk.** When `/etc/cloud` exists as a
directory and both the `dev` account and `/etc/kotux-initialized` are
absent, the default supervisor creates `dev`, writes the
[client's initial hostname](machine-interface.md#connection-and-startup)
(default `kotux`) to `/etc/hostname` and the loopback entry in `/etc/hosts`,
replaces `/etc/resolv.conf` with a
single DNS server (`1.1.1.1`), configures APT to prefer gzip indexes and
creates the marker. To preserve existing settings, provision `dev` or
install your own executable `/etc/kotux/init` before starting the image.
Later cold boots read the disk's `/etc/hostname` and use the initial name
only if that fails. Resuming a checkpoint skips initialization entirely.

The default supervisor reports readiness via `/dev/kotux-launch` and
prints `Kotux console ready` on tty1. The supplied console descriptors
grant root access. Restrict them to trusted callers. After syncing, a
supervisor with `CAP_SYS_BOOT` can write the single byte `H` to
`/dev/kotux-launch` for a clean halt. The resource channel reports the
CPU set and memory limit used by the terminal cgroup.

### Terminal messages

Arguments occupy consecutive `value` slots starting at zero. Slots
0–8 support interactive logins. Slots 9–16 are additional unprivileged
PTYs and slot 17 is for a graphical login. The latter nine require
`COMMAND` and close when their program exits.

| Operation | Arguments and body | Result in `value[0]` |
| --- | --- | --- |
| `OPEN` / `ROOT` | Slot, columns, rows. Start a dev or root login. | 1 if accepted, 0 otherwise |
| `COMMAND` | Slot and an argument vector in the body. Start as dev at 80 × 24. | 1 if accepted, 0 otherwise |
| `IS_ROOT` | Slot | 1 for a root session, 0 otherwise |
| `RESIZE` / `CLOSE` | Slot, columns and rows for resize. Slot alone for hangup. | 0 |
| `READ` | Slot and byte capacity | Number of bytes in the reply body |
| `WRITE` | Slot and raw bytes in the body | Number of bytes accepted |

Reads and writes are nonblocking. Limit each transfer to 65,536 bytes
and handle short counts. For `COMMAND`, send nonempty NUL-terminated
arguments followed by one extra NUL, at most 8,192 bytes total.
For example, `/bin/echo\0hello\0\0` supplies two arguments. The supervisor
passes arguments directly. On slots 0–8 it opens an interactive shell
when the command finishes.

The built-in supervisor opens the terminal read/write for stdout and
duplicates it to stderr. This lets programs such as Neovim read keys
from stderr when stdin comes from a pipe. The change takes effect on a
fresh boot, with no changes to terminal messages or disk contents.
Suspended machines still require their matching kernel to resume.

`TERMINALS` with `value[0] = 0` returns a mask of active slots 0–8.
Use 1 for an extended poll. Bits 0–17 represent active slots. Bits
24, 25 and 26 indicate desktop channel support, completed profile
selection and graphical boot. Check bit 25 before selecting login policy.
A file at `/etc/kotux/desktop` opts the image into graphical boot when
the display device is present.

## Display and input

[Display.h](../include/kotux/Display.h) specifies the shared XRGB8888
surface. A guest presents through /dev/kotux-display. Commits contain a
buffer descriptor, offset, geometry, kind and up to 16 rectangles. Sizes
range from 128 × 72 through 1280 × 720 logical pixels. The client may
compose a larger native output independently. Never place a host pointer
in the surface. Treat unknown kinds as unsupported. Kinds 3 and 4 are
reserved. Kind 5 is the desktop.

Only one guest presenter can open the device at a time. Write the
`struct display_commit` prefix followed by exactly `count` rectangles.
The required byte count is `24 + 16 * count`. A full 280-byte structure
is valid only for 16 rectangles. The guest file descriptor must refer
to a readable regular file holding tightly packed pixels at the byte
offset. Rectangles must have positive area and fit within the surface.
Read 8 bytes for the preferred size or 12 bytes for the next
`kotux_display_event`. An empty event queue returns `EAGAIN`.

| Host operation | Arguments | Result |
| --- | --- | --- |
| `DISPLAY_SIZE` | Width, height | 1 for a valid request, 0 otherwise |
| `DISPLAY` | Last copied revision, or 0 for a full refresh | Current revision, or 0 if no surface |
| `DISPLAY_CLOSE` | Revision | 1 if current, 0 if stale or unavailable |
| `DISPLAY_INPUT` | Revision, type, a, b | 1 accepted, 0 queue full, −1 (all bits set) rejected |

A stale revision cannot deliver input to a replacement presenter.
For an unchanged revision keep the previous pixels. For a new revision
read `machine.damage` and copy each dirty span from `machine.display`
before the next request. The stride is four times the current width in
bytes. Copy from `left` inclusive to `right` exclusive. Pointer positions
are normalized to 0–65535.
Desktop events include secondary button down/up and next-window.
Focus and visibility are independent. Keyboard input and clicks can
delay an ordinary periodic save until 650 ms after input. This ends three
seconds after the last cut, or two seconds after the save was first due if that
is later. Explicit suspension and pressure take priority.

## Optional services

During shared guest memory initialization (`ATTACH`), accept a subset of
GPU, input, media and audio services. Zero is valid.
[Services.h](../include/kotux/Services.h) fixes version 1, twelve slots
and a 16 KiB body limit. SERVICE_TAKE returns EAGAIN when empty. On
success validate the 48-byte prefix, version, kind, reserved fields and
actual length before handling the data. SERVICE_REPLY takes epoch, id
and cancellation flag. A cancelled reply has no body. Never exceed the
advertised capacity. SERVICE_RESET invalidates pending tokens and GPU
bindings. Discard stale work on replacement, reset and restore.

- GPU and input use virtio split queues. Each device has two queues with
  up to 64 entries. During a live transfer, SERVICE_GPU_READ takes epoch,
  id, resource-relative offset and byte count. Backing extents are bounded
  by guest RAM. The response is valid only for the outstanding transfer.
- The optional /dev/kotux-services mailbox accepts a kotux_guest_request
  and bounded payload. One outstanding request per open handle. Operation
  IDs and resource meanings belong to the provider. The default supervisor
  grants dev access only with /etc/kotux/media. A provider must handle
  backpressure, unsupported operations and cancellation.
- ALSA provides one capture and one playback stream. Each period uses
  48 kHz interleaved signed 16-bit stereo PCM, 1,920–15,360 bytes.
  PLAY carries samples. RECORD requests a period. STOP identifies the
  stream being released. Clock replies at the actual sample rate,
  including silence. The provider controls microphone consent. Never
  persist permission or samples as an outstanding host request.
  Simultaneous playback and capture defer routine periodic cuts. Each
  direction expires after three seconds without activity. A stale STOP
  cannot end a newer stream. Explicit saves and memory pressure override
  this deferral.

## Decompression

Guest programs can pass complete zlib streams to `/dev/kotux-inflate`. Linux's
own inflater decodes them at native speed and verifies their checksums. The
client has no part in this. [kotux_inflate.h](../kernel/kotux_inflate.h)
defines the only operation.

Each call decodes one stream from memory to memory, at most 32 MiB each way,
and leaves nothing behind. A save can happen at any time. A call that a restore
interrupts may return `EAGAIN`. After any error, discard the output and use a
library instead. Do the same if the device is missing or `EBUSY`. Any user can
open it, 32 files at most in total. Each file decodes one stream at a time, so
threads need one each. Presets, gzip and raw streams are not supported.

## Files

Before `START`, use `FILE_CHANNEL` to pass one dedicated stream descriptor.
The default supervisor mounts `iosfiles` at `/mnt/ios` with `nosuid,nodev,noexec`.
[Files.h](../include/kotux/Files.h) defines the little-endian frames. The same
channel can carry [protected files](protected-files.md), which a host keeps off the disk.
The guest serializes requests. Each exchange on this stream proceeds
in the following order.

1. Read the 32-byte `ios_request`, then exactly `path_bytes` bytes of
   path, starting at the mount root with a leading slash and no NUL.
   The path buffer is 4,096 bytes including space for a terminating NUL
   in the guest. The guest supplies the known inode for existing
   non-root entries.
2. For `IOS_WRITE` and `IOS_RENAME` read exactly `count` additional
   bytes. Transfers are bounded to 32,768 bytes.
3. Send a 40-byte `ios_reply`. Set `reserved` to zero and `error` to
   zero or a positive **Linux** errno. On error use count zero. Return
   file metadata in `mode` (including type), `size`, `inode` and
   `modified_ns`. The reply count cannot exceed the request count.
4. Only `IOS_READ` and `IOS_LIST` have reply bodies. Send exactly
   `reply.count` bytes. A zero count ends a read or listing.

| Operation | Convention |
| --- | --- |
| `IOS_STAT`, `IOS_CREATE`, `IOS_MKDIR` | Return the entry's metadata, including a stable inode number. |
| `IOS_LIST` | `offset` counts entries already returned, excluding dot entries. Send complete NUL-terminated basenames without slashes. The count measures bytes. |
| `IOS_READ`, `IOS_WRITE` | `offset` is a byte position. On write, `flags = 1` requests append. Return the transferred count and updated metadata. |
| `IOS_TRUNCATE` | `offset` is the new byte size. Return updated metadata. |
| `IOS_RENAME` | The payload is the destination path without a NUL. `flags = 1` means `RENAME_NOREPLACE`. |
| `IOS_UNLINK`, `IOS_RMDIR`, `IOS_SYNC` | Report success or failure with no reply payload. |

Resolve paths against current grants on each request, including both
rename paths. Never accept an arbitrary host path or reuse a grant from
a saved machine.
