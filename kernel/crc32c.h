// SPDX-License-Identifier: GPL-2.0-only
/*
 * CRC32C on the Apple silicon host. Installed as lib/crc/ish/crc32.h.
 *
 * ext4 checksums a 4 KiB directory block, two bitmaps and an inode for every
 * file it creates. With the generic byte-at-a-time table that dominates
 * metadata work. Every supported CPU has the CRC32 and PMULL instructions.
 */
#define crc32_le_arch crc32_le_base
#define crc32_be_arch crc32_be_base

/*
 * A CRC32CX takes a few cycles but the CPU can start one every cycle, so
 * checksum three lanes at once. A carry-less multiplication moves a lane's
 * result past the bytes that follow it.
 */
#define CRC32C_LANE 336 /* bytes, a multiple of 8 */
#define CRC32C_SKIP_1 0xa60ce07b /* x^(8 * 336 - 33) mod P, reflected */
#define CRC32C_SKIP_2 0xcec3662e /* x^(8 * 672 - 33) mod P, reflected */

static __always_inline __attribute__((target("crc"))) u32 crc32c_skip(u32 crc, u64 power)
{
	u64 product;

	asm(".arch_extension aes\n\t"
	    "fmov d0, %1\n\t"
	    "fmov d1, %2\n\t"
	    "pmull v0.1q, v0.1d, v1.1d\n\t"
	    "fmov %0, d0"
	    : "=r"(product) : "r"((u64)crc), "r"(power) : "v0", "v1");
	return __builtin_arm_crc32cd(0, product);
}

static __attribute__((target("crc"))) u32 crc32c_arch(u32 crc, const u8 *p, size_t len)
{
	while (len && ((unsigned long)p & 7)) {
		crc = __builtin_arm_crc32cb(crc, *p++);
		len--;
	}
	while (len >= 3 * CRC32C_LANE) {
		const u64 *a = (const u64 *)p;
		const u64 *b = a + CRC32C_LANE / 8, *c = b + CRC32C_LANE / 8;
		u32 second = 0, third = 0;
		unsigned int i;

		for (i = 0; i < CRC32C_LANE / 8; i++) {
			crc = __builtin_arm_crc32cd(crc, a[i]);
			second = __builtin_arm_crc32cd(second, b[i]);
			third = __builtin_arm_crc32cd(third, c[i]);
		}
		crc = crc32c_skip(crc, CRC32C_SKIP_2) ^
		      crc32c_skip(second, CRC32C_SKIP_1) ^ third;
		p += 3 * CRC32C_LANE;
		len -= 3 * CRC32C_LANE;
	}
	for (; len >= 8; p += 8, len -= 8)
		crc = __builtin_arm_crc32cd(crc, *(const u64 *)p);
	while (len--)
		crc = __builtin_arm_crc32cb(crc, *p++);
	return crc;
}

static inline u32 crc32_optimizations_arch(void)
{
	return CRC32C_OPTIMIZATION;
}
