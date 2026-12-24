// SPDX-License-Identifier: GPL-2.0-only
// Test the kernel's own stack walk. FAULT_TESTS=1 scripts/build.sh native runs this.
// The frame pointers of a task that runs on another CPU can point anywhere, even
// in a circle. The walk has to end, and must not read beyond the stack.
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Leave out the kernel's headers.
#define _LINUX_SCHED_H
#define _LINUX_SCHED_TASK_STACK_H
#define __LINUX_STACKTRACE_H
#define THREAD_SIZE 32768
#define READ_ONCE(x) (*(const volatile __typeof__(x) *)&(x))
#define KSTK_EIP(task) 1
static inline void ignore(const char *format, ...) { (void)format; }
#define printk ignore
#define pr_cont ignore
struct task_struct { struct { struct { void *jb_fp; } kernel_regs[1]; } thread; void *stack; };
static struct task_struct me, *current = &me;
#define task_stack_page(task) ((task)->stack)
#include <stacktrace.c>

static void *stack[THREAD_SIZE / sizeof(void *) + 2] __attribute__((aligned(16)));
static int seen;

static void count(void *data, unsigned long addr, int reliable)
{
	(void)data; (void)addr; (void)reliable;
	if (++seen > 1 << 20) {
		puts("FAIL the walk goes in a circle");
		exit(1);
	}
}

static int walk(const char *what, int start, int expected)
{
	struct task_struct task = {.stack = stack};

	task.thread.kernel_regs->jb_fp = &stack[start];
	seen = 0;
	walk_stack(&task, count, NULL);
	if (seen == expected) return 0;
	printf("FAIL %s: %d addresses instead of %d\n", what, seen, expected);
	return 1;
}

static void frame(int at, void *next)
{
	stack[at] = next;
	stack[at + 1] = (void *)2;
}

int main(void)
{
	int failed = 0, last = THREAD_SIZE / sizeof(void *) - 2;

	frame(10, &stack[20]);
	frame(20, &stack[40]);
	frame(40, NULL);
	failed |= walk("ordinary stack", 10, 4);
	frame(last, NULL);
	failed |= walk("frame at the end", last, 2);
	stack[last + 2] = (void *)3;
	failed |= walk("frame across the end", last + 1, 1);
	frame(60, &stack[60]);
	failed |= walk("frame that points to itself", 60, 2);
	frame(80, &stack[90]);
	frame(90, &stack[80]);
	failed |= walk("circle", 80, 3);
	/* A leftover error code is not a frame, even though the next address wraps around. */
	for (long code = -32; code < 0; code++) {
		frame(100, (void *)code);
		failed |= walk("error code", 100, 2);
	}
	if (!failed) puts("PASS stack walk");
	return failed;
}
