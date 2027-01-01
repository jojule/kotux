# Protected files

A host can keep selected files off the Linux disk. Programs find them under
their usual paths, but every request goes to the host, which stores them and
decides who may use them. All other files stay on the disk. Copies of the disk
then don't contain the protected files.

Kotux provides the file system and says truthfully which process asks. The host
owns the storage, the keys, the policy and the dialog with its owner. The
protocol is in [Safe.h](../include/kotux/Safe.h), an extension of
[Files.h](../include/kotux/Files.h).

Without a request from the host this feature is off. Linux then doesn't list the
file system, and saved machines are the same as before.

## Start

1. The host attaches the Files channel with `KOTUX_SAFE_V3`, the number of
   directories and a 128-bit fingerprint of its policy. The reply repeats all
   four values. A service that doesn't know them replies without, so stop then.
2. Kotux boots with its own init. It mounts the setup tree, number 0, and runs
   the script `init` in it as root. Nothing that the disk supplies has run
   before, apart from the tools that the scripts use.
3. The script prepares the directories and mounts each of them with
   `mount -i -n -t kotuxsafe NUMBER DIRECTORY`. It can use more trees without a
   path to move files to the host or back.
4. After the script the disk's own init or the default one goes on. If anything fails
   before that, Linux halts, and the host can start it again. A disk without `/dev` or
   a working `/bin/bash` panics, as in any start. A halt before the script has said that
   it is done means that the start has failed. The host should refuse
   further mounts and everything in the setup tree after that word.

The service tells init that files are protected. So a disk that is damaged or has no
`/proc` can't start without them. Mount from an empty directory, because `mount` takes
a number for the name of a file if there is one.

A start with an SSH key runs an init from the disk first, so it can't have
protected files.

## Directories

There is one mount for each directory, not for each file, and at most 32 with the setup
tree. The script makes them once per start, and they stay until Linux halts, also across
a suspend and resume. They have to be there all the time, because the mount is what
notices that a program opens a protected file, or saves a new one that would otherwise
end up on the disk. It does nothing while nobody uses the directory. Only access can be
limited in time: each request that needs a decision goes to the host, which can allow
it, ask its owner or refuse.

The reply to `KOTUX_SAFE_HELLO` describes one directory.

| Kind | On the host | On the disk |
| --- | --- | --- |
| `KOTUX_SAFE_NAMES` | Files whose names match the rules, directly in the directory | Everything else |
| `KOTUX_SAFE_TREE` | Everything in it | Nothing, it must be empty |

A mount fails if the directory is not on the root file system, belongs to another
user, can be changed by others, is a link, or holds a protected name already.
One protected directory can be inside another. Mount the outer one first.

Protected files support open handles, append, locks, hard links within the same
directory or tree, atomic replacement and deletion while open. A private mapping is a
copy of what the file had at that time, up to 64 MiB. Shared mappings, `O_DIRECT`,
`O_TMPFILE`, `fallocate()`, extended attributes, setuid, setgid and sticky bits, times
before 1970 and running a program from there don't work. So neither do databases that
share memory through a file. `ctime` is the time of the last change of the contents.

A tree can also have directories, symbolic links, sockets and pipes. A rule for
names covers ordinary files only. A program can't create anything else under such a
name, not even a directory that it uses as a lock. Renames and links that would move
a file from one side to the other are refused.

In a directory with names the other files are on the device of the disk, and the
protected ones on another. The other files, also in directories below, behave as on ext4
with these exceptions: POSIX ACLs apply, but can't be read or set through the mount,
`chattr`, `O_TMPFILE` and `open_by_handle_at()` don't work, and a rename or hard link
to or from the rest of the disk fails with `EXDEV`, so programs copy instead.

## Guard

While a directory is mounted, the ext4 directory underneath refuses to create,
link or rename anything to a protected name. That holds for every mount,
namespace, open directory and overlay. The directory and those above it can't be
renamed or removed, and an overlay can't use them as a layer. In the first mount
namespace nobody can unmount, move or cover it directly. A sandbox can change its own
namespace, where the disk still refuses.

A recursive bind of `/` copies the mounts too, and needs `umount -l` to go away. Do
that after `mount --make-rslave`. Otherwise a shared copy takes the original mounts
along, as does `umount -l /`. Programs then find no protected files until Linux starts
again. They still can't save any to the disk, because the guard stays.

A program that has read a protected file has its contents in memory. Swap would write
that memory to the disk, and so into each copy of the disk. That's why `swapon` fails
with `EPERM` as long as something is protected, unless the host allows it with
`KOTUX_SAFE_SWAP`. Without protected files, swap works as usual. Nothing erases a swap
file from before. It can still contain what programs had read by then, until somebody
deletes it and the disk uses its blocks again.

This protects against programs that would save a login to the disk, not against those
that are determined to get it. Whoever may read a file can also copy it. As anywhere
in Linux, a program can read the memory of others that run as the same user, also of
one that the owner has approved. Names aren't secret either: `inotify` and
`/proc/PID/fd` show those that other programs of the same user use.

Sizes, dates and permissions come from `IOS_STAT`, which any program can cause. The
target of a symbolic link is a request of its own with the process that asks, so a host
can treat it as contents. It then has to answer it for every path through the link. A
host that gives the target to everybody should say that it isn't protected.

## Requests

Each request names the process: numbers for display, and `identity`, which stands
for one process with one set of credentials and is never reused. The kernel fills
it in at each use, also for a file that was inherited, passed on or opened
earlier. The session, the terminal and the parents are there for display and for
approvals that cover a command with its children. Each of them has a number that
changes when it runs another program. Work that the kernel does on its own for a
process, as with `io_uring` workers, has no identity and is refused.
`KOTUX_SAFE_EXIT` reports that a process has ended. That takes some seconds, and longer
while Linux has nothing to do, because it doesn't wake up for this.

`KOTUX_SAFE_OPEN` starts a handle, and `KOTUX_SAFE_RELEASE` ends it with the last
use. Requests with a handle name the object by its inode, and the path can be out
of date. A file without a name must live until its last handle. Without one the host can
forget it. So a bind mount or an `O_PATH` descriptor of a single file fails with `ESTALE`
once a program has replaced that file. Use the directory instead.

A host that has to ask its owner replies `EAGAIN` with `KOTUX_SAFE_WAIT` before it
has done anything. The kernel asks again every 100 ms. Operations that change or
list a directory, or change the mode, time or size of a file, give up their locks in
the meantime, by starting the system call again, and come back with a new
`request_id`. So the directory stays usable for others. Reads, writes and opens wait
in place, and `mmap()` starts again. With `MAP_FIXED` the old mapping is gone meanwhile.
The host decides for how long, and should refuse in the end. A signal ends
the wait or starts the call again, as for other files. Two processes that share one
open file also share its position, so the second one has to wait until the first one
has its answer, even if somebody kills it.

`IOS_SYNC` says that a program wants to know that its changes are stored. It names an
open file, a directory or, for `sync()` and `syncfs()`, the whole mount. Until then a
host can collect changes, as a disk does. With `KOTUX_SAFE_CLOSE` a program closes a
file that it has written. The result of that is the last chance to say that there is no
room for it.

A shell opens the file in `wc <file` and `wc` reads it. So a handle that one process
has opened is often used by another one. The host should ask for that one as well.

Ordinary shared files use the same channel. While protected files are attached, a
host can reply to those requests in the same way, for example while it fetches a
file. It should never block the channel.

Linux learns of a change by the host only when it asks. Programs that watch a file
with `inotify` don't notice it.

If the connection to the host ends, protected files fail with `EIO`. Everything
else goes on, but `syncfs()` and `fsync()` of a directory with protected names report
the error after they have stored the other files.

## Saved machines

The saved state records that it has protected files and the fingerprint of their
policy. A start without them, or with another policy, fails with `EACCES` before
the guest runs and leaves the state as it was. After a resume in a new process,
files that were open before fail with `ESTALE`, and programs open them again. Locks,
watches and bind mounts of these files stay. For that the host has to keep the inode
numbers. It starts without handles and identities.

There is no save before the setup script is done. A request to save or suspend waits
for that. A host that can't wait should end the machine and start again from the disk.

A save also waits up to a second for the request that the host is working on. If the
reply is lost anyway, the kernel asks the new host again, unless that could repeat a
change. A change of a name, or of the size, mode or time of a file by its path, fails
with `EIO`, because it may have happened, and another disk can have changed the file
since. An open file is stale in any case.

Guest RAM can hold what a program has read. Kotux doesn't encrypt it, see
[checkpoints](checkpoints.md). A host should ask its owner before it resumes such
a machine and keep its files out of backups and copies.

## Tests

`scripts/test.sh` covers the matching of names. The file system needs a host with
a virtual CPU and a disposable disk.
