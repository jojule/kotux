/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ISH_ASM_ATOMIC_H
#define __ISH_ASM_ATOMIC_H

/*
 * Atomic operations as single instructions. Installed as asm/atomic.h.
 *
 * The generic versions build each 32-bit operation from a compare and
 * exchange loop. For a 64-bit one, even a read, they take a hashed spinlock
 * with interrupts off.
 *
 * A fully ordered operation also orders the accesses around it. LDADDAL,
 * SWPAL and CASAL do that. Without LSE the compiler emits an LDAXR/STLXR
 * loop, which does not order later loads and needs a barrier after it.
 *
 * An acquire does not order an earlier store with a later load. Linux asks for
 * that separately after taking a lock. See asm/spinlock.h.
 */
#include <linux/compiler.h>
#include <linux/types.h>
#include <asm/barrier.h>
#include <asm/cmpxchg.h>

#ifdef __ARM_FEATURE_ATOMICS
#define __ish_after_full() barrier()
#else
#define __ish_after_full() mb()
#endif

/* Define an operation once for each memory order. */
#define __ISH_ORDERS(define, ...)						\
	define(__VA_ARGS__, , __ATOMIC_SEQ_CST, __ish_after_full())		\
	define(__VA_ARGS__, _acquire, __ATOMIC_ACQUIRE, )			\
	define(__VA_ARGS__, _release, __ATOMIC_RELEASE, )			\
	define(__VA_ARGS__, _relaxed, __ATOMIC_RELAXED, )

#define __ISH_OP(atomic, type, op)						\
static __always_inline void arch_##atomic##_##op(type i, atomic##_t *v)		\
{										\
	__atomic_fetch_##op(&v->counter, i, __ATOMIC_RELAXED);			\
}

#define __ISH_FETCH(atomic, type, op, order, model, after)			\
static __always_inline type							\
arch_##atomic##_fetch_##op##order(type i, atomic##_t *v)			\
{										\
	type old = __atomic_fetch_##op(&v->counter, i, model);			\
										\
	after;									\
	return old;								\
}

#define __ISH_RETURN(atomic, type, op, order, model, after)			\
static __always_inline type							\
arch_##atomic##_##op##_return##order(type i, atomic##_t *v)			\
{										\
	type new = __atomic_##op##_fetch(&v->counter, i, model);		\
										\
	after;									\
	return new;								\
}

/* A failed compare and exchange orders nothing. */
#define __ISH_EXCHANGE(atomic, type, order, model, after)			\
static __always_inline type							\
arch_##atomic##_xchg##order(atomic##_t *v, type new)				\
{										\
	type old = __atomic_exchange_n(&v->counter, new, model);		\
										\
	after;									\
	return old;								\
}										\
static __always_inline bool							\
arch_##atomic##_try_cmpxchg##order(atomic##_t *v, type *old, type new)		\
{										\
	bool done = __atomic_compare_exchange_n(&v->counter, old, new, false,	\
						model, __ATOMIC_RELAXED);	\
										\
	after;									\
	return done;								\
}										\
static __always_inline type							\
arch_##atomic##_cmpxchg##order(atomic##_t *v, type old, type new)		\
{										\
	__atomic_compare_exchange_n(&v->counter, &old, new, false,		\
				    model, __ATOMIC_RELAXED);			\
	after;									\
	return old;								\
}

#define __ISH_ATOMIC(atomic, type)						\
	__ISH_OP(atomic, type, add)						\
	__ISH_OP(atomic, type, sub)						\
	__ISH_OP(atomic, type, and)						\
	__ISH_OP(atomic, type, or)						\
	__ISH_OP(atomic, type, xor)						\
	__ISH_ORDERS(__ISH_FETCH, atomic, type, add)				\
	__ISH_ORDERS(__ISH_FETCH, atomic, type, sub)				\
	__ISH_ORDERS(__ISH_FETCH, atomic, type, and)				\
	__ISH_ORDERS(__ISH_FETCH, atomic, type, or)				\
	__ISH_ORDERS(__ISH_FETCH, atomic, type, xor)				\
	__ISH_ORDERS(__ISH_RETURN, atomic, type, add)				\
	__ISH_ORDERS(__ISH_RETURN, atomic, type, sub)				\
	__ISH_ORDERS(__ISH_EXCHANGE, atomic, type)

#define arch_atomic_read(v) READ_ONCE((v)->counter)
#define arch_atomic_set(v, i) WRITE_ONCE((v)->counter, (i))
__ISH_ATOMIC(atomic, int)

#define ATOMIC64_INIT(i) { (i) }
#define arch_atomic64_read(v) READ_ONCE((v)->counter)
#define arch_atomic64_set(v, i) WRITE_ONCE((v)->counter, (i))
__ISH_ATOMIC(atomic64, s64)

/* Linux derives every operation that is not listed here from these. */
#define arch_atomic_fetch_add arch_atomic_fetch_add
#define arch_atomic_fetch_add_acquire arch_atomic_fetch_add_acquire
#define arch_atomic_fetch_add_release arch_atomic_fetch_add_release
#define arch_atomic_fetch_add_relaxed arch_atomic_fetch_add_relaxed
#define arch_atomic_add_return arch_atomic_add_return
#define arch_atomic_add_return_acquire arch_atomic_add_return_acquire
#define arch_atomic_add_return_release arch_atomic_add_return_release
#define arch_atomic_add_return_relaxed arch_atomic_add_return_relaxed
#define arch_atomic_fetch_sub arch_atomic_fetch_sub
#define arch_atomic_fetch_sub_acquire arch_atomic_fetch_sub_acquire
#define arch_atomic_fetch_sub_release arch_atomic_fetch_sub_release
#define arch_atomic_fetch_sub_relaxed arch_atomic_fetch_sub_relaxed
#define arch_atomic_sub_return arch_atomic_sub_return
#define arch_atomic_sub_return_acquire arch_atomic_sub_return_acquire
#define arch_atomic_sub_return_release arch_atomic_sub_return_release
#define arch_atomic_sub_return_relaxed arch_atomic_sub_return_relaxed
#define arch_atomic_fetch_and arch_atomic_fetch_and
#define arch_atomic_fetch_and_acquire arch_atomic_fetch_and_acquire
#define arch_atomic_fetch_and_release arch_atomic_fetch_and_release
#define arch_atomic_fetch_and_relaxed arch_atomic_fetch_and_relaxed
#define arch_atomic_fetch_or arch_atomic_fetch_or
#define arch_atomic_fetch_or_acquire arch_atomic_fetch_or_acquire
#define arch_atomic_fetch_or_release arch_atomic_fetch_or_release
#define arch_atomic_fetch_or_relaxed arch_atomic_fetch_or_relaxed
#define arch_atomic_fetch_xor arch_atomic_fetch_xor
#define arch_atomic_fetch_xor_acquire arch_atomic_fetch_xor_acquire
#define arch_atomic_fetch_xor_release arch_atomic_fetch_xor_release
#define arch_atomic_fetch_xor_relaxed arch_atomic_fetch_xor_relaxed
#define arch_atomic_xchg arch_atomic_xchg
#define arch_atomic_xchg_acquire arch_atomic_xchg_acquire
#define arch_atomic_xchg_release arch_atomic_xchg_release
#define arch_atomic_xchg_relaxed arch_atomic_xchg_relaxed
#define arch_atomic_cmpxchg arch_atomic_cmpxchg
#define arch_atomic_cmpxchg_acquire arch_atomic_cmpxchg_acquire
#define arch_atomic_cmpxchg_release arch_atomic_cmpxchg_release
#define arch_atomic_cmpxchg_relaxed arch_atomic_cmpxchg_relaxed
#define arch_atomic_try_cmpxchg arch_atomic_try_cmpxchg
#define arch_atomic_try_cmpxchg_acquire arch_atomic_try_cmpxchg_acquire
#define arch_atomic_try_cmpxchg_release arch_atomic_try_cmpxchg_release
#define arch_atomic_try_cmpxchg_relaxed arch_atomic_try_cmpxchg_relaxed

#define arch_atomic64_fetch_add arch_atomic64_fetch_add
#define arch_atomic64_fetch_add_acquire arch_atomic64_fetch_add_acquire
#define arch_atomic64_fetch_add_release arch_atomic64_fetch_add_release
#define arch_atomic64_fetch_add_relaxed arch_atomic64_fetch_add_relaxed
#define arch_atomic64_add_return arch_atomic64_add_return
#define arch_atomic64_add_return_acquire arch_atomic64_add_return_acquire
#define arch_atomic64_add_return_release arch_atomic64_add_return_release
#define arch_atomic64_add_return_relaxed arch_atomic64_add_return_relaxed
#define arch_atomic64_fetch_sub arch_atomic64_fetch_sub
#define arch_atomic64_fetch_sub_acquire arch_atomic64_fetch_sub_acquire
#define arch_atomic64_fetch_sub_release arch_atomic64_fetch_sub_release
#define arch_atomic64_fetch_sub_relaxed arch_atomic64_fetch_sub_relaxed
#define arch_atomic64_sub_return arch_atomic64_sub_return
#define arch_atomic64_sub_return_acquire arch_atomic64_sub_return_acquire
#define arch_atomic64_sub_return_release arch_atomic64_sub_return_release
#define arch_atomic64_sub_return_relaxed arch_atomic64_sub_return_relaxed
#define arch_atomic64_fetch_and arch_atomic64_fetch_and
#define arch_atomic64_fetch_and_acquire arch_atomic64_fetch_and_acquire
#define arch_atomic64_fetch_and_release arch_atomic64_fetch_and_release
#define arch_atomic64_fetch_and_relaxed arch_atomic64_fetch_and_relaxed
#define arch_atomic64_fetch_or arch_atomic64_fetch_or
#define arch_atomic64_fetch_or_acquire arch_atomic64_fetch_or_acquire
#define arch_atomic64_fetch_or_release arch_atomic64_fetch_or_release
#define arch_atomic64_fetch_or_relaxed arch_atomic64_fetch_or_relaxed
#define arch_atomic64_fetch_xor arch_atomic64_fetch_xor
#define arch_atomic64_fetch_xor_acquire arch_atomic64_fetch_xor_acquire
#define arch_atomic64_fetch_xor_release arch_atomic64_fetch_xor_release
#define arch_atomic64_fetch_xor_relaxed arch_atomic64_fetch_xor_relaxed
#define arch_atomic64_xchg arch_atomic64_xchg
#define arch_atomic64_xchg_acquire arch_atomic64_xchg_acquire
#define arch_atomic64_xchg_release arch_atomic64_xchg_release
#define arch_atomic64_xchg_relaxed arch_atomic64_xchg_relaxed
#define arch_atomic64_cmpxchg arch_atomic64_cmpxchg
#define arch_atomic64_cmpxchg_acquire arch_atomic64_cmpxchg_acquire
#define arch_atomic64_cmpxchg_release arch_atomic64_cmpxchg_release
#define arch_atomic64_cmpxchg_relaxed arch_atomic64_cmpxchg_relaxed
#define arch_atomic64_try_cmpxchg arch_atomic64_try_cmpxchg
#define arch_atomic64_try_cmpxchg_acquire arch_atomic64_try_cmpxchg_acquire
#define arch_atomic64_try_cmpxchg_release arch_atomic64_try_cmpxchg_release
#define arch_atomic64_try_cmpxchg_relaxed arch_atomic64_try_cmpxchg_relaxed

#endif
