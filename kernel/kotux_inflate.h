/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef KOTUX_INFLATE_H
#define KOTUX_INFLATE_H
#include <linux/ioctl.h>
#include <linux/types.h>

/*
 * Open /dev/kotux-inflate and decode one complete zlib stream with each call.
 *
 * src and dst must not overlap. length can reach beyond the end of the stream.
 * On success the call sets consumed, produced and adler. After any error dst
 * can hold partial output, so discard it and decode the stream in another way.
 */
struct kotux_inflate {
	__u64 src, dst;
	__u32 length, capacity;   /* bytes at src and dst, up to KOTUX_INFLATE_MAX */
	__u32 consumed, produced; /* bytes used of each */
	__u32 adler;              /* the verified Adler-32 of the output */
	__u32 flags;              /* must be zero */
};
#define KOTUX_INFLATE_MAX (32U << 20)
#define KOTUX_INFLATE _IOWR('K', 0xe1, struct kotux_inflate)
#endif
