# Kotux Machine ABI 1.0

The Kotux Machine ABI is the documented interface for virtual CPUs,
guest memory and virtual devices. It uses local little-endian ARM64 IPC.
A Unix socket carries machine control messages. Shared memory carries
virtual CPU state and guest address translation requests. Guest programs
use the Linux ARM64 system call ABI.

## Interface reference

| Function | Identifier | Meaning |
| --- | --- | --- |
| Shared guest memory initialization | `ATTACH` | The service passes the control region and guest RAM descriptors to the client. |
| Virtual CPU execution | `RUN_USER` | Linux hands the current task's register state to a virtual CPU (vCPU). |
| Virtual CPU exit | `TRAP` | The vCPU returns registers and an exit reason to Linux. |
| Linux ARM64 system call delivery | `SYSCALL` | This exit reason on `TRAP` asks Linux to dispatch the guest task's system call. |
| Guest address translation | `TRANSLATE` | Linux checks the access and returns a guest RAM page offset or failure. |
| Executable mapping information | `IDENTIFY` | Linux can report the file backing an executable page. |

`ATTACH` travels over the socket. The four vCPU operations use a shared
slot. `SYSCALL` is a value of the slot's `reason` field.

[Protocol.h](../include/kotux/Protocol.h)
defines operation numbers and framing. [Machine.h](../include/kotux/Machine.h)
defines the shared memory layout. Keep the numeric values and field offsets
fixed. Set reserved and unused fields to zero, except for `KOTUX_START_PARTS` in
`START`.

## Connection and startup

Serialize a request, its body and the response on one Unix stream. The
56-byte header contains four 32-bit words (wire identifier, operation, body
length in bytes, reserved) and five 64-bit values. The identifier is
`0x54580105`. A normal reply has operation zero and its result in
`value[0]`. Arguments below occupy consecutive `value` slots starting
at index zero. Each operation defines its own result type. A status
reported as an errno uses zero for success and a positive Darwin errno
for failure. Check the body length before reading. On malformed frames
or EOF close the connection. Never resume a partially consumed frame.

`START`, `EXPORT` and `ARCHIVE` always send a 2,048-byte `struct paths`
body. Zero-fill both 1,024-byte buffers and terminate each string with NUL.
Send file descriptors with `SCM_RIGHTS` on the header, never as integers
in the message values.

1. Optionally send `FILE_CHANNEL` with one connected stream descriptor
   for file operations and check the errno reply. Send `START` with two
   descriptors, console input then output. Set `first` to the absolute
   disk path and `second` to the optional public key blob. Arguments are
   port, device family, host processor count, physical memory in bytes
   and a Boolean 4 GiB preference. The kernel chooses the guest memory
   and vCPU count. A zero port and empty key select local boot. See
   [networking](networking.md) for the optional loopback listener.
2. `START` can fail immediately with an errno. Otherwise the service sends
   `ATTACH` and two descriptors, or up to 65 if the request had
   `KOTUX_START_PARTS`. Map control and RAM as described in the
   [virtual CPU protocol](protocol.md). The service sends `KOTUX_OFFER`
   in `value[1]`, the service mask in `value[2]`, feature bits in
   `value[3]` and `(major << 16) | minor` in `value[4]`. Check the major
   version and ignore unknown feature bits.
   Desktop channels and duplex activity tracking are independent of the
   services selected by the client.
   When the service offers `KOTUX_FEATURE_INITIAL_HOSTNAME`, the client
   can write one NUL-terminated ASCII DNS label to
   `control->initial_hostname` before acknowledging (in the C client's
   `ready` callback, for example). Use 1–63 letters, digits or hyphens
   with no leading or trailing hyphen. The service copies the field once
   and rejects invalid names with `EINVAL`. Leave it empty for the default.
   The field occupies previously unused padding. Older clients leave it
   zeroed and clients must skip it on services without the feature.
   With `KOTUX_FEATURE_MANUAL_SNAPSHOTS`, the client may atomically store
   1 in `control->manual_snapshots` before acknowledging or while running.
   This disables periodic checkpoints until the client stores 0 (the
   default). A checkpoint already in progress can finish. Explicit saves,
   suspension and memory pressure requests still run. The setting belongs
   to the live connection and must be reapplied on each attachment.
   With `KOTUX_FEATURE_TLB_RANGES`, a vCPU can use the optional
   [invalidation log](protocol.md#guest-address-translation) instead of
   dropping every mapping on each translation epoch change. The existing
   full-flush protocol remains valid. The log does not require a provider.
   With `KOTUX_FEATURE_NEARBY`, a client may ask Linux to
   [answer for 32 pages at once](protocol.md#guest-address-translation).
   With `KOTUX_FEATURE_INTERACTION`, a client may opt into
   [interaction-aware autosaves](checkpoints.md#interaction-aware-scheduling).
   Without the offer, leave the interaction area untouched. These offers are
   independent. Bit 5 is reserved and must be ignored.

3. Initialize vCPU workers before acknowledging. Send `ATTACH` without
   descriptors or a body, with an errno or zero in `value[0]`,
   `KOTUX_ACCEPT` in `value[1]` and the selected subset of services in
   `value[2]`. Check the final errno reply to `START`. On failure, close
   the connection, stop workers and release mappings.
4. `STATUS` returns the state in `value[0]` and latest generation in
   `value[1]`. Poll asynchronously. Stop vCPU workers before unmapping
   and close every local descriptor when its owner finishes.

The older terminal layout identifier 0x54580101 in the headers is reserved
for clients dispatching a previous executable. This service accepts only
0x54580105. An earlier peer using that identifier may omit the version and
feature words. Only enable features that it actually offers.

## Control operations

| Request | Arguments in value order or body | Result |
| --- | --- | --- |
| STATUS | none | 0 offline, 1 running, 2 halted, 3 saving, 4 durably suspended, 5 paused after failure. Clients can use 6 for disconnect |
| CONDITIONS | thermal level, constrained flag, available bytes | Zero after updating resource policy |
| PRESSURE | none | Zero after signaling memory pressure |
| CHECK | none | Overdue guest polling gap in milliseconds or zero |
| REQUEST | 0 for a save, 1 for suspension | Zero. Poll for completion. |
| QUIESCE | none | Zero. Pause networking and request background suspension. As with a suspension by REQUEST, programs wait until it is done, for at most 30 seconds. |
| CANCEL / CONTINUE | none | Errno from canceling an unclaimed quiesce or continuing a parked machine |
| GENERATION / SAVED / CHANGED | none | Generation, Unix capture time in seconds, or number of changed 4 KiB RAM pages |
| CAPTURE_WAIT_MS | Requires the KOTUX_FEATURE_CAPTURE_WAIT offer | Last save’s wait in ms from request to all CPUs parked, including scheduling and sync |
| DURATION / PAUSE_MS / RESIDENT | none | Save time in ms, frozen time in ms, or resident guest RAM in bytes |
| PROGRESS / LAST_ERROR | none | IEEE 754 double bits (fraction, negative when unmeasured) or last errno |
| EXPORT | `struct paths` | Errno from exporting a suspended checkpoint |
| ARCHIVE | operation in `value[0]` and `struct paths` | Errno from an offline operation |

See [virtual devices](virtual-devices.md) and [networking](networking.md)
for the remaining operations.

## Disks and checkpoints

For `EXPORT`, wait for state 4 and send a new destination directory
name in `first`. Leave `second` empty. For `ARCHIVE`, use an idle service
(state 0) and put the absolute disk path in `first`. The operation from
[Device.h](../include/kotux/Device.h) determines the meaning of `second`.

| Operation | Second string | Effect |
| --- | --- | --- |
| `KOTUX_BACKUP` | New destination directory | Copy the current published checkpoint into the directory. |
| `KOTUX_RESTORE` | Existing backup directory | Verify and install a checkpoint for the original machine. |
| `KOTUX_DISK` | New disk file path | Copy only the ext4 disk, using the published disk image if present. |
| `KOTUX_CLONE` | New disk file path | Clone the disk and, if present, its verified checkpoint with a fresh local authentication key. |
| `KOTUX_GROW` | Decimal target size in GiB, for example `"24"` | Enlarge a halted disk with no current checkpoint, up to 32 GiB. The filesystem grows at mount. |

`EXPORT` and `KOTUX_BACKUP` create `disk.ext4`, `memory.ram` and
`execution.state`. The authentication key stays in the original `.machine`
directory. `memory.ram` always is a single file. Preserve that directory and
the matching executable for [checkpoint recovery](checkpoints.md).
