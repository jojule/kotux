// SPDX-License-Identifier: MIT
#pragma once
// Protected files, an optional extension of the Files channel. The host keeps
// selected files outside the Linux disk. See docs/protected-files.md.
//
// To opt in, send FILE_CHANNEL with value[0] = KOTUX_SAFE_V3, value[1] = the
// number of protected directories and value[2..3] = a nonzero 128-bit
// fingerprint of the policy. Require success and an echo of all four in
// reply value[1..4]. An ordinary connection leaves them zero, and Linux then
// has no trace of this file system.
#define KOTUX_SAFE_V3 0x53414633U
#define KOTUX_SAFE_ROOTS 32
// The kernel's init mounts this tree before it runs anything that the disk
// supplies, and executes the script "init" in it as root.
#define KOTUX_SAFE_SETUP 0

// These requests have KOTUX_SAFE_REQUEST in flags, and struct kotux_safe_origin
// in front of the path. path_bytes includes it. Every reply has
// reserved = KOTUX_SAFE_V3. An error is a Linux error number up to 133.
#define KOTUX_SAFE_REQUEST 0x80000000U
// The host needs time, for its owner or for a file that it has to fetch. Reply
// EAGAIN with this in reserved and no count, before any effect. The kernel asks
// again after 100 ms, for as long as the host likes. With protected directories, that
// also works for ordinary Files requests, so that a slow one doesn't hold up the
// channel. It isn't allowed for RELEASE, EXIT and a SYNC without a handle or with
// KOTUX_SAFE_CLOSE.
#define KOTUX_SAFE_WAIT 0x57414954U

// STAT, LIST, READ, WRITE, TRUNCATE, SYNC, UNLINK, RMDIR and RENAME are those of
// Files.h. A nonzero inode names the object. The path of an open file can be out
// of date. In UNLINK, RMDIR, RENAME and LINK both must match. Without an inode the
// path "/" is the directory itself, in STAT, LIST, SYNC, MODE and TIME.
//
// READ returns count bytes unless the file ends before that. For mmap() it comes first
// with count 0, to hear whether the program may read and how large the file is. After a
// WAIT to any of these, mmap() starts again from there.
//
// SYNC means that a program wants to know that its changes are stored: those of an
// open file, the names in a directory, or for "/" everything in this mount. fsync(),
// O_SYNC, sync() and syncfs() end up here.
#define KOTUX_SAFE_CLOSE 1U // in flags of SYNC: a program closes a file after writing.
                            // Few programs look at the result, so there is no need to
                            // store anything yet, unless that could fail later.
enum {
    KOTUX_SAFE_HELLO = 0x100, // struct kotux_safe_root, a path and rules in the reply
    KOTUX_SAFE_OPEN,          // flags: Linux O_ACCMODE, O_APPEND and O_TRUNC. The
                              // kernel chooses the handle.
    KOTUX_SAFE_RELEASE,       // the last use of a handle has ended, no reply data
    KOTUX_SAFE_MODE,          // flags: permission bits
    KOTUX_SAFE_TIME,          // offset: the modification time in ns
    KOTUX_SAFE_LINK,          // a second name, which follows as in RENAME
    KOTUX_SAFE_EXIT,          // the process with this identity has ended, perhaps some
                              // time ago. With hundreds of them the oldest also gets a
                              // new identity. Handles stay until their RELEASE.
    KOTUX_SAFE_NODE,          // in a tree, flags: type and permissions of a symbolic
                              // link, socket or pipe. The target of a link follows.
                              // READ without a handle returns it, for readlink() and
                              // whenever a path leads through the link.
};
// CREATE and MKDIR carry permission bits in flags. A reply describes the object
// after the operation, the source in RENAME and LINK. mode holds the type and the
// permissions, and the number of names in bits 16 to 31. That is 1 for a directory,
// and 0 for anything that has been removed and is still in use.
//
// The host never uses an inode number twice in a directory, and keeps the numbers
// across its own restarts. They start at 2.

struct kotux_safe_origin {
    unsigned int version, mount_id, tgid, tid;
    // identity stands for one process with one set of credentials. It is 0 in STAT and
    // in SYNC with KOTUX_SAFE_CLOSE for a process that has done nothing else, and in
    // READ of a link if such a process calls access() with other credentials.
    // request_id is the same when the kernel asks again after a WAIT, except for STAT,
    // LIST, MODE, TIME, TRUNCATE, READ for mmap() and everything that changes names. They
    // give up their locks and start over, as anything does after a signal. Recognize them by
    // identity, tid, operation and names. After a resume the kernel repeats a request
    // whose reply was lost, but never one that changes something.
    // identity, request_id and handle are never reused while the channel is
    // attached. A saved machine that is resumed twice repeats them, so forget
    // everything about them at the start.
    unsigned long long start_ns, exec_id, identity, request_id, handle;
    unsigned int fsuid, fsgid, exe_bytes;
    // For display and for approvals that cover more than a process. 0 if there is
    // none. terminal is the device number, as in st_rdev. A process is a number with
    // its start time, and exec changes when it runs another program. A new process
    // begins with the value of its parent. session_start_ns is 0 once the leader of
    // the session has ended, and then nothing tells this session from a later one with
    // the same number.
    unsigned int session, terminal, session_exec;
    unsigned long long session_start_ns;
    // The parent, its parent and so on, up to process 1, which adopts all orphans.
    struct { unsigned int tgid, exec; unsigned long long start_ns; } ancestors[8];
    // For display only. Each process chooses its own.
    char comm[16], parent_comm[16], exe[256];
};
_Static_assert(sizeof(struct kotux_safe_origin) == 504, "protected file origin");

enum {
    KOTUX_SAFE_NAMES = 1, // some names in a directory, all others stay on the disk
    KOTUX_SAFE_TREE = 2,  // a whole directory
};
struct kotux_safe_root {
    unsigned int version, kind, uid, gid;
    // The directory on the Linux disk, absolute and without links. While it is
    // mounted nothing can create the protected names on the disk. A tree without
    // a path protects no directory.
    unsigned int path_bytes, rule_bytes;
    unsigned int flags;    // only for KOTUX_SAFE_SETUP, otherwise 0
    unsigned int capacity; // of a tree in MiB, for statfs(). 0 means 64
};
// Swap space is on the Linux disk, and what a program has read can end up there. So
// Linux refuses it as long as something is protected, unless the host says this.
#define KOTUX_SAFE_SWAP 1U
#define KOTUX_SAFE_PATH_BYTES 1024
#define KOTUX_SAFE_RULE_BYTES 4096
// Rules for KOTUX_SAFE_NAMES, one after the other. An exact name has pattern = 0
// and its length in prefix. A pattern matches every name that begins with the
// first bytes, ends with the last ones and is long enough for both. Only files can
// have such a name. A program can't create a directory with it, such as a lock.
struct kotux_safe_rule {
    unsigned char pattern, prefix, suffix, reserved;
};
