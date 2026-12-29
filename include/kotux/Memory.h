// SPDX-License-Identifier: MIT
#pragma once
#include "Machine.h"
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>

// Map guest RAM into one contiguous range. "part" comes from ATTACH and is zero for
// a single file. Each file is as long as guest RAM and holds one window of it.
static inline int kotux_map_ram(void **memory, const int *files, unsigned count, uint64_t bytes, uint64_t part) {
    struct stat info;
    if (part ? count < 2 || count > KOTUX_RAM_PARTS_MAX || bytes % count || part != bytes / count || part % 16384
             : count != 1) return EPROTO;
    for (unsigned i = 0; i < count; ++i)
        if (fstat(files[i], &info) || info.st_size != (off_t)bytes) return EPROTO;
    void *base = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, files[0], 0);
    if (base == MAP_FAILED) return errno;
    for (unsigned i = 1; i < count; ++i)
        if (mmap((char *)base + i * part, part, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
                 files[i], (off_t)(i * part)) == MAP_FAILED) {
            int error = errno;
            munmap(base, bytes);
            return error;
        }
    *memory = base;
    return 0;
}
