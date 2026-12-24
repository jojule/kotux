// SPDX-License-Identifier: GPL-2.0-only
// Test the kernel's own header. FAULT_TESTS=1 scripts/build.sh native runs this.
// An exchange that reports a match must also have stored the new value.
#include <stdio.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

// Leave out the kernel's compiler headers.
#define _LINUX_BUILD_BUG_H
#define BUILD_BUG() __builtin_trap()
#define unreachable() __builtin_unreachable()
#include <asm/cmpxchg.h>

// Compute old from values that the compiler cannot see. The sum does not fit,
// so the register can still hold its upper bits.
#define FAILS(type, a, b)                                          \
	({                                                         \
		type left = (a), right = (b), old, value;          \
		__asm__("" : "+r"(left), "+r"(right));             \
		value = old = left + right;                        \
		arch_cmpxchg(&value, old, 7) != old || value != 7; \
	})

static int check(int fails, const char *what)
{
	if (fails) printf("FAIL %s compare and exchange\n", what);
	return fails;
}

int main(void)
{
	long negative = -1;
	int failed = check(FAILS(u8, 200, 100), "8-bit");

	failed |= check(FAILS(u16, 60000, 10000), "16-bit");
	failed |= check(FAILS(u32, ~0u, 45), "32-bit");
	failed |= check(FAILS(u64, ~0ull, 45), "64-bit");
	// The constant is an int.
	failed |= check(arch_cmpxchg(&negative, -1, 7) != -1 || negative != 7, "mixed");
	if (!failed) puts("PASS compare and exchange of every size");
	return failed;
}
