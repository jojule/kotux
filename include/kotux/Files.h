// SPDX-License-Identifier: MIT
#pragma once
// Local little-endian ARM64 frames. No host paths, pointers or file handles.
#define IOS_IO_SIZE 32768
#define IOS_PATH_SIZE 4096
enum {
    IOS_STAT = 1, IOS_LIST, IOS_READ, IOS_WRITE, IOS_TRUNCATE,
    IOS_CREATE, IOS_MKDIR, IOS_UNLINK, IOS_RMDIR, IOS_RENAME, IOS_SYNC
};
struct ios_request {
    unsigned int operation, path_bytes, count, flags;
    unsigned long long offset, inode;
};
struct ios_reply {
    unsigned int error, mode, count, reserved;
    unsigned long long size, inode, modified_ns;
};
