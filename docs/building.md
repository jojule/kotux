# Building Kotux

Use a Mac with Apple silicon, Xcode, its command line tools, the target SDKs,
Python 3, Git, LLVM 22 and GNU Make 4. The platform targets use ARM64 and
the mobile deployment target is 26.0. Choose a full Xcode installation with
DEVELOPER_DIR when multiple installations are present.

```sh
git clone https://github.com/jojule/kotux.git
cd kotux
git switch --detach v1.1.0
export LLVM_BIN=/opt/homebrew/opt/llvm/bin
export GMAKE=gmake
export JOBS=8
scripts/build.sh native
scripts/test.sh
```

| Argument | SDK | Output under .build/ |
| --- | --- | --- |
| native | macosx | native/kotux and native/boot plus archives |
| ios | iphonesimulator | ios/ |
| device | iphoneos for phones and tablets | device/ |
| xrsimulator | xrsimulator | xrsimulator/ (experimental) |
| xros | xros | xros/ (experimental) |

Each directory contains kernel.a, libKotuxService.a and libKotuxClient.a.
Append `-verify` to any target for a development service that compares
dirty-page tracking against an independent full RAM scan. A mismatch
prevents publication of that checkpoint. For example, run
`scripts/build.sh native-verify` on a Mac or `scripts/build.sh device-verify`
for an iPhone or iPad. Outputs go into separate directories such as
`.build/device-verify/`. The extra scan can slow saves.

`FAULT_TESTS=1 scripts/build.sh native` also produces separate
fault and disconnected-socket test executables, and tests the kernel's
stack walk and its compare and exchange operations. These variants are for
development. Build one variant of a given SDK at a time.

## macOS service

The `native` target builds the standalone kernel service from source.
On the main branch the deployment target defaults to macOS 27.0. Set
`MACOSX_DEPLOYMENT_TARGET` explicitly to target a different version. Use a
fresh build directory when changing targets. The 1.1.0 and 1.0.9 tags
derive the minimum from the build Mac. For those two releases the Mac
package includes the exact `macos.patch` for a 27.0 build.

To use an unsigned package, verify its checksum before extracting it.
Check the SHA-256 of `kotux` against `Kotux.json` and keep both files.
Follow `BUILD.md` to reproduce the binary from the complete source archive.
Sign a copy before running it on Apple silicon. For a local test, use
`codesign --force --sign - ./kotux` on the copy. A host can supply its own
identity and entitlements when embedding the service.

A Mac application can launch `.build/native/kotux` as a separate process
and use `.build/native/libKotuxClient.a` to communicate with it.
See [embedding on macOS](embedding.md#macos) for the socket setup.

`scripts/test.sh` runs the interface and service tests. To start the
service with the example client, [supply a test disk](#check-an-actual-boot).
The client at `.build/native/boot` stops before executing guest code.

## iPhone and iPad extensions

Run `scripts/build.sh device` for a phone or tablet, or `scripts/build.sh ios`
for the simulator. These commands also compile the Swift entry point and
link the complete ARM64 ExtensionFoundation executable. No parent application,
developer account or signing key is needed. Use a clean Git checkout or an
extracted source release carrying the original `.revision`.

The two files in `.build/device/extension/` (or `.build/ios/extension/`)
travel together. `LinuxKernel` is unsigned. `Kotux.json` records its SHA-256,
Mach-O UUID, platform, version, commit, Linux release, wire ABI and
the boolean `verify_dirty`. It is `false` for normal builds and `true` for
verification builds. The installer checks the binary’s mode marker against
the manifest. Rebuild older artifacts with the matching tools instead of
editing a manifest. Local edits to a Git checkout mark the commit dirty. Keep the matching
`LinuxKernel.appex.dSYM` in the parent directory with the private build
records. See [embedding](embedding.md) for signing and installation.

The kernel runs at a [fixed address](checkpoints.md), in a second mapping of its
image. A crash report therefore shows its frames without a name. Pass the start
of that mapping to `atos`. It is the first of `0x200000000000`, `0x7400000000`
and `0xfb0000000` that works, or else 256 MiB below the end of the address
space, which is `0x7170000000` on an iPad Pro M4. Any address of it in the report
tells which one.

```sh
atos -o .build/device/LinuxKernel.appex.dSYM/Contents/Resources/DWARF/LinuxKernel \
  -l START ADDRESS
```

To test the installer, build both variants for the same SDK from a clean
checkout. Run `python3 -B tests/extension.py device` after building
`device` and `device-verify`, or use `ios` for the simulator pair.

## Source inputs

The first build fetches the release in [kernel/release](../kernel/release)
from cdn.kernel.org and the commit in [ish-revision](../kernel/ish-revision)
from ish-app/linux. It checks SHA-256 for both archives on every build.
The iSH tar is produced with Git archive, tar.umask 0002, and paths
arch/ish, COPYING and LICENSES. Supply these two files in .build/downloads/
for an offline build. See [releases](releases.md).

[scripts/prepare.sh](../scripts/prepare.sh) extracts a fresh kernel,
applies the architecture patches in [series](../kernel/series), copies the
drivers, host-specific headers and guest supervisor, then applies lts.patch
and after it the patches in [layers](../kernel/layers).
[mark-changes.py](../scripts/mark-changes.py) adds the patch dates to
the affected files while preserving upstream notices. [AUTHORS](../AUTHORS)
identifies the additional iSH sources carried in the patches. The cache
key covers these preparation inputs. Kbuild uses the shared configuration
and separate SDK object directories. The build checks the kernel version,
CPU limit and required features. [sections.py](../scripts/sections.py)
renames writable sections of Linux objects before linking. Host objects
keep ordinary Darwin sections. Rebuild in a fresh directory when changing
toolchains. Build paths must be usable by Kbuild, including no spaces.

## Check an actual boot

Use a halted, disposable, sparse ext4 file on APFS with /bin/bash, its ARM64
loader and the directories /proc and /dev. Use a whole filesystem without a
partition table, 2–32 GiB, a multiple of 1 MiB. Keep the directory writable and allow room for clones.
The tests clone the file before opening it.

```sh
scripts/test.sh /absolute/path/to/test.ext4
```

The probe starts a service, checks status, accepts the mappings and audio
offer, then requests execute access to the initial PC. It can return a page
fault to Linux and retry. It prints the first instruction and closes the
connection. Running guest commands, suspending and resuming require a
virtual CPU. Do not use the probe on valuable data.

Then [small-copies.c](../tests/small-copies.c) checks for a few seconds that
another thread never sees half of a 2, 4 or 8-byte value that `pwrite()`,
`pread()`, `/proc/self/mem` or `/dev/zero` writes, alone or at the end of a
longer copy. It makes the system calls itself, so it does not need a virtual CPU
either. Up to Kotux 1.0.9 it finds half-written values of 2 and 4 bytes. It
leaves out `sendfile()`, `splice()`, `copy_file_range()` and the registered
buffers of io_uring, where another thread can still see one: they copy with
Linux's generic code, which calls macOS's `memcpy()`. A value can also be split
if the copy doesn't start at a multiple of its size.

## Check address space changes

Build `tests/unmap.c` on ARM64 Linux with `gcc -O2 -pthread -static -o unmap
tests/unmap.c`, copy it to a guest with at least four CPUs and run it. It
unmaps, protects, moves and replaces memory for 10 seconds while other threads
read it, directly and through system calls. Repeat it several times. A kernel
that sends the TLB flush but does not wait for the other CPUs failed 9 of 13
runs.

## Check large mappings

Build [large-mappings.c](../tests/large-mappings.c) on ARM64 Linux with `gcc -O2 -Wall
-Wextra -Werror -o large-mappings tests/large-mappings.c`, copy it to a guest and run it.
It reserves 256 GiB in one piece, like the .NET runtime, and checks with several stack
limits that the heap, the stack and other mappings keep their places. Require the PASS
line. Up to Kotux 1.0.9 the reservation fails. Linux on ARM64 passes too.

## Check atomic operations

Linux can test its own atomic operations while it boots. Add
`CONFIG_ATOMIC64_SELFTEST=y` to [kernel/config](../kernel/config), rebuild
and boot a disposable disk. Require `atomic64_test: passed` in the kernel
log, then remove the line. The test compares the results of 32-bit and
64-bit operations on one CPU. It does not test memory ordering.

## Check seccomp addresses

Build `tests/seccomp.c` on ARM64 Linux with `gcc -static -o seccomp
tests/seccomp.c` and run it in a guest. It installs a filter for itself and
requires that the filter, the signal and the saved context of a trapped call
all report the address after the program's `svc` instruction.

## Check decompression

Copy [inflate.py](../tests/inflate.py) to a disposable guest with Python 3 and
at least two vCPUs. No other program may use `/dev/kotux-inflate`. Run it as an
ordinary user.

```sh
python3 inflate.py
```

It compares the device with Python's own zlib: valid streams of many kinds with
exact, spare and missing room, and streams with random damage for 20 seconds.
Then it checks requests that make no sense, memory without access, the limit of
open files and concurrent callers. Pass a number of seconds to try more
damaged streams. Require the PASS line.

## Check guest CPU time

Use the same ARM64 guest, client and CPU settings with each kernel.
Cold boot a disposable disk for each run. A suspended machine still
requires its original executable. The boot probe alone cannot run this test.

Use the test files from the checkout containing the fix for both runs.
Build the static probe on ARM64 Linux with GCC, or cross-compile it with
`aarch64-linux-gnu-gcc`. No guest C library is required for the probe.

```sh
gcc -nostdlib -static -no-pie -o cputime tests/cputime.S
```

Copy `cputime` and `tests/cputime.sh` into the same guest directory.
Run this in an otherwise idle guest with Bash, awk and /bin/sleep.

```sh
chmod +x cputime
bash cputime.sh ./cputime
```

The script prints elapsed, user and system seconds for each workload.
On 1.0.0 the spin check should fail. With the fix, at least 80% of the
spin loop’s CPU time should be user time, repeated `getpid` calls should
consume measurable system time, and a one-second sleep should use less
than 100 ms of CPU. Repeat for each execution engine. Compare the split
over several runs because individual ticks can vary.

## Check page faults on several CPUs

When a fault makes a missing page present, only the translation of the CPU that took
it is invalidated. Another CPU must still see every page that replaces one it has
read. Compile [fault-flush.c](../tests/fault-flush.c) in an ARM64 guest with at least
three vCPUs and run it as an ordinary user.

```sh
cc -O2 -Wall -Wextra -Werror -pthread fault-flush.c -o fault-flush
./fault-flush 40
```

For 40 seconds, three threads read pages that another thread then replaces: pages
shared with a child, the same after two calls of `mprotect()`, and the zero page after
`madvise(MADV_DONTNEED)`. The child checks that it kept the old pages. In the second
case it also protects its pages and checks that it can't write to them any more.
Require the PASS line with no stale reads.

## Check interrupt delivery

This port polls for interrupts, so a long loop in the kernel can delay
other tasks. Copy `tests/latency.py` to a directory on the root disk of an
otherwise idle guest with Python and 400 MB of free memory. Run it as root.

```sh
python3 latency.py
```

A real-time task sleeps for one millisecond at a time while another task on
the same CPU overwrites 160 MB of cached file data with each write. The test
fails if more than 1% of the wakeups are over 5 ms late. A busy Mac delays
wakeups too, so repeat a failure when it is idle.

## Check waits for storage

A task that waits for the disk must not hold up others on its CPU. Copy
[disk-wait.py](../tests/disk-wait.py) to a directory on the root disk of an
otherwise idle guest with Python and 100 MB of free space. Run it as an ordinary
user.

```sh
python3 disk-wait.py
```

One program overwrites and flushes a file for 10 seconds. Another one on the same
CPU never uses the disk. Require the PASS line: it may stand still for at most a
quarter of the time that the flushes take. Up to Kotux 1.0.9 it stands still for
almost all of that time.

To see the effect of saves as well, use a [fragmented disk
image](checkpoints.md#disk-images) with fewer than 20000 pieces and automatic
saves on.

## Check direct disk access

A program can read and write files directly, past the page cache, with memory at
any address. Linux then passes the request to the disk driver in parts that begin
and end within a sector. Run [direct-io.py](../tests/direct-io.py) in a directory
on the root disk of a guest and require the PASS line.

```sh
python3 direct-io.py
```

## Check copies from and to untouched memory

Linux copies file data with page faults disabled while it holds a page lock.
If the program's memory is not mapped yet, the copy has to stop, so that Linux
can release the lock and fault the page in first. Copy
[untouched-pages.py](../tests/untouched-pages.py) to a directory on the root
disk of a disposable guest with Python. Run it as an ordinary user.

```sh
python3 untouched-pages.py
```

Require the PASS line. Up to Kotux 1.0.6 the writes of a file from its own
mapping hang. On `/dev/shm` such a process cannot be killed, so discard the
guest after a failure.

For the last 20 seconds three threads copy to and from memory while another
thread forks or drops the pages. Every copy has to be complete. Use at least
four vCPUs. An overloaded Mac makes the race more likely.

## Check writes to clean pages

A client does not set the dirty bit of a page table entry, so the kernel must
notice the first write to a clean page. Copy
[clean-pages.py](../tests/clean-pages.py) to a directory on the root disk of a
disposable guest with Python. Run it as an ordinary user, then as root in a
directory on ext4 with 64 MB of free space, where it adds a swap file for a few
seconds.

```sh
python3 clean-pages.py
```

Require the PASS line. Up to Kotux 1.0.7 all checks but the first fail.

## Check the signal frame

Compile [signal-frame.c](../tests/signal-frame.c) in an ARM64 guest and run it
as an ordinary user.

```sh
cc -O2 -Wall -Wextra -Werror signal-frame.c -o signal-frame
./signal-frame
```

It takes a signal on a stack with a known pattern and checks which bytes the
kernel changed. Require the PASS line. Linux on ARM64 passes too.

## Check registers, rights and fresh memory

Three programs check shortcuts of the kernel that no other test looks at. Compile them in
an ARM64 guest with at least four vCPUs and run them as an ordinary user.

```sh
cc -O2 -Wall -Wextra -Werror -pthread vectors.c -o vectors
cc -nostdlib -static first-registers.S -o first-registers
cc -O2 -Wall -Wextra -Werror access-rights.c -o access-rights
cc -O2 -Wall -Wextra -Werror -pthread fresh-memory.c -o fresh-memory
./vectors 20 ./first-registers
./access-rights
./fresh-memory 20
```

- [vectors.c](../tests/vectors.c) keeps values in all vector registers over system calls,
  page faults, signals, forks and moves to another CPU. With
  [first-registers.S](../tests/first-registers.S) it also starts 200 programs, which must
  not see the registers of the last one.
- [access-rights.c](../tests/access-rights.c) changes the rights of a page and tries to
  read, write and run it, also through system calls.
- [fresh-memory.c](../tests/fresh-memory.c) checks that new memory is zero and that no
  page that another thread has written is replaced.

Require a PASS line from each.

## Check forwarded connections that are half closed

Copy [half-closed.py](../tests/half-closed.py) to a disposable guest with Python and
start the server there. Forward the port on loopback, then run the visitors on the host.

```sh
python3 half-closed.py serve 8123
python3 -B tests/half-closed.py visit 8123
```

It takes about two minutes. 64 visitors at once close their sending side and wait for an
answer, then the server closes its side first and has to read the rest. After that 64
connections to a server that never answers must end after about 60 seconds and leave
room for new ones. If the service has an SSH port, 8 places are kept for that. Then add
`56` as the number of visitors. Require the PASS line.

## Check concurrent receive integrity

Use Node.js on the Mac and in a disposable guest with at least two vCPUs.
On a trusted network, start the responder on the Mac's own IPv4 address.
It accepts connections only from that address and serves synthetic data.

```sh
node tests/receive.cjs serve "$(ipconfig getifaddr en0)"
```

Copy the same file to the guest. Use the printed address and port to
exercise the GOLP driver. A connection to guest loopback bypasses it.

```sh
node receive.cjs check ADDRESS PORT
taskset -c 1 node receive.cjs check ADDRESS PORT
```

The second command pins the client to guest CPU 1 to increase overlap
between TCP acknowledgement processing and network interrupts on CPU 0.
Each run checks 64 TCP streams in eight batches, mixing paced and fast
senders. Require all 256 MiB to match and check the kernel console for
warnings. Repeat on fresh boots because the race depends on timing.
Stop the responder with Control-C.

## Check receiving with fragmented memory

A TCP segment can need 128 KiB of contiguous guest memory. This test fills
the guest's memory, frees every other page and then receives checked data.
Run it only in a disposable guest without other work. It needs Perl on both
sides and root in the guest. Start the responder on the Mac's own IPv4 address.

```sh
perl tests/receive-memory.pl serve "$(ipconfig getifaddr en0)"
```

Copy the file to the guest and use the printed address and port.

```sh
perl receive-memory.pl check ADDRESS PORT
```

Require `0 large blocks` before the first round and `PASS` at the end.
Kotux 1.0.4 stops in the first round.

## Check concurrent socket activity

Run this test on a disposable two-CPU ARM64 guest on the same Mac as the
host endpoint, with Node.js available on both. Use the test file from
this checkout for both kernels. Use an otherwise idle host on a trusted
local network. Start the local responder with the Mac's own IPv4 address
on the active interface. It chooses a temporary port and only returns
a fixed acknowledgement to connections from that same address.

```sh
node tests/socket-activity.cjs serve "$(ipconfig getifaddr en0)"
```

Copy `tests/socket-activity.cjs` to the guest. Pass the address and port
printed by the responder to the guest command below. Use the Mac's
address so the traffic crosses the virtual network device. Guest
loopback would bypass it.

```sh
node socket-activity.cjs check ADDRESS PORT
```

The guest checks 5,000 TCP replies while a second process opens and
closes 15,000 UDP listeners. Require the PASS line, a responsive shell
and a clean shutdown. Check the kernel console for warnings, especially
`refcount_t` messages, even if all TCP replies arrived. Discard a run
with missing logs and treat any kernel warning as a failure.
Repeat on fresh boots because interrupt delivery
depends on timing. Stop the responder with Control-C. A freeze can block
the guest's own timeout, so monitor completion from the host.

The shared socket table is used from process, softirq and IRQ context.
An interrupt delivered inside UDP teardown can run TCP processing that
needs the same lock. Masking only softirqs leaves a second lock ordering
problem between the table and a TCP socket. Both protocols now save
the local interrupt state before taking the table lock and restore it
after releasing the lock.

## Check UDP listeners

The Mac holds a port of its own for each UDP port that a guest program
binds. Run this test with Python 3 on the Mac and in a disposable guest.
On a trusted network, start the responder on the Mac's own IPv4 address.
It answers only datagrams from that same address.

```sh
python3 -B tests/udp-listeners.py serve "$(ipconfig getifaddr en0)"
```

Copy [udp-listeners.py](../tests/udp-listeners.py) to the guest. Pass the
address and port printed by the responder. Run it as an ordinary user, then
as root. Root also takes the network interface down and up.

```sh
python3 udp-listeners.py check ADDRESS PORT
```

Require the PASS line and check the kernel console for warnings. The test
closes every socket, so `lsof -nP -iUDP:3123` on the Mac must print nothing
while the guest still runs. Stop the responder with Control-C.

Linux looks for conflicts in another way when a port hash slot holds more
than ten UDP sockets. The check for the host port was inverted there. The
twelfth socket had no port on the Mac, and closing it stopped the older
kernel with `BUG: failure at arch/ish/net/golp_udp.c`. The same happened
when two sockets shared a port, one of them connected and the other closed.
The driver had moved the shared listener to the address of the connected
socket. It now finds each listener by the address it was bound to.

## Check dynamic per-CPU state after resume

Use a disposable ARM64 disk with Docker and a locally available BusyBox image.
Give Linux 4 GiB and six CPUs. Copy [percpu-resume.sh](../tests/percpu-resume.sh)
into the guest, then run it as root:

```sh
sh percpu-resume.sh start BUSYBOX_IMAGE
```

The script starts four independent containers, checks their HTTP responses,
and records their Linux process IDs. Save and suspend the machine, quit the
host client, and resume the checkpoint in a fresh host process with the same
kernel executable. In the resumed guest run:

```sh
sh percpu-resume.sh check
```

This checks the original process IDs and HTTP responses, then removes the
containers. Halt the guest cleanly after the check. The older kernel crashed
during fresh-process resume with three or more containers, even without a
large memory workload. Run this test alongside the regular interface tests
when changing the fixed image address, checkpoint relocation or per-CPU
allocation.

## Check page tables with more than 4 GiB of guest memory

The released service caps Linux at 4 GiB. This test requires a disposable
experimental service build and test client configured for an 8 GiB guest.
The 8 GiB trial raised the matching limits in `service/resources.h` and
`include/kotux/Machine.h`, allowed the 8 GiB profile in `service/resources.c`,
and used 64-bit byte offsets when scanning guest RAM in `service/checkpoint.c`.
Keep those trial changes out of the released resource profile.

Copy [high-ram-resume.py](../tests/high-ram-resume.py) into that guest. With
Python 3 installed, start one process that touches every page of a 5 GiB
private anonymous mapping:

```sh
python3 high-ram-resume.py start
```

Wait for its `PASS` line, then save and suspend the guest. Quit the host client
and resume the checkpoint in a fresh host process with the same experimental
kernel. In the resumed guest, run:

```sh
python3 high-ram-resume.py check
```

The original process verifies a distinct value on every page and reports its
resident memory before and after resume. The test keeps its log under
`/tmp/kotux-high-ram-resume`. Halt the guest cleanly after the check.
