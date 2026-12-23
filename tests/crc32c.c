// SPDX-License-Identifier: GPL-2.0-only
// Compare the kernel's CRC32C with a bit-at-a-time version for every length
// and alignment around its three-lane loop, and in chained calls.
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
#define __always_inline inline __attribute__((always_inline))
#define CRC32C_OPTIMIZATION 1
#include "../kernel/crc32c.h"

static u32 reference(u32 crc, const u8 *p, size_t len) {
    while (len--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++) crc = crc >> 1 ^ (crc & 1 ? 0x82f63b78 : 0);
    }
    return crc;
}

int main(void) {
    static _Alignas(8) u8 data[9000];
    u32 seed = 1;
    for (size_t i = 0; i < sizeof data; i++) {
        seed = seed * 1664525 + 1013904223;
        data[i] = seed >> 24;
    }
    assert(crc32_optimizations_arch() == CRC32C_OPTIMIZATION);
    // The published check value of CRC-32C.
    assert(~crc32c_arch(~0u, (const u8 *)"123456789", 9) == 0xe3069283);
    for (unsigned align = 0; align < 8; align++) {
        u32 expected = seed;
        for (size_t len = 0; len <= 2 * 3 * CRC32C_LANE + 24; len++) {
            assert(crc32c_arch(seed, data + align, len) == expected);
            expected = reference(expected, data + align + len, 1);
        }
    }
    const size_t sizes[] = {1, 28, 256, 1007, 1008, 1009, 4096, 8191};
    u32 crc = 0, expected = 0;
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        crc = crc32c_arch(crc, data + i, sizes[i]);
        expected = reference(expected, data + i, sizes[i]);
        assert(crc == expected);
    }
    puts("PASS CRC32C lengths, alignments and chained calls");
}
