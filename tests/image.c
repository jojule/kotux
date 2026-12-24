// SPDX-License-Identifier: GPL-2.0-only
// The kernel must run at the same address in every process.
#include "image.h"
#include <assert.h>
#include <mach-o/ldsyms.h>
#include <mach/mach.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static volatile uintptr_t loaded;   // where the OS put this program
static volatile uintptr_t expected; // where it should run, or 0 without a second mapping
#define INSIDE(p) ((uintptr_t)(p) - (loaded + kotux_image_offset) < 0x100000)
// Volatile, or the compiler would leave nothing for the loader to relocate.
static volatile int counter = 7;
static volatile int *const volatile constant = &counter;  // read-only data
static volatile int *volatile writable = &counter;        // writable data
static const char *volatile names[] = {"a", "kotux"};     // strings
static volatile uint32_t pair[2] = {0x40000, 1};          // like a pointer for some load addresses
static volatile uint64_t number = 0x102345678;            // the same
static _Thread_local int local = 3;
static volatile sig_atomic_t handled;

static __attribute__((noinline)) int add(int a) { return a + counter; }
__attribute__((weak, noinline)) int weak(int a) { return a + 2 * counter; }
static int (*const volatile overridable)(int) = weak;
static int (*const volatile operation)(int) = add;
static void on_signal(int sig) { handled = sig; }
static void *thread(void *arg) {
    assert(local == 3 && INSIDE(&counter));
    local = *(int *)arg;
    return (void *)&counter;
}

static void inside(const char *what) {
    const int fixed = expected != 0;
    assert(!!kotux_image_offset == fixed);
    assert(INSIDE(&_mh_execute_header) && INSIDE(add) && (uintptr_t)&_mh_execute_header == loaded + kotux_image_offset);
    assert(!fixed || loaded + kotux_image_offset == expected);
    // The kernel log gets one entry for each address that failed, or none.
    int entries = 0;
    for (const char *c = kotux_image_note; (c = strstr(c, "reserve")); c++) entries++;
    assert(fixed ? !*kotux_image_note : entries == 4);
    assert(constant == &counter && writable == &counter && operation == add);
    assert(INSIDE(constant) && INSIDE(names[1]) && INSIDE(operation) && INSIDE(overridable) && INSIDE(weak));
    assert(!strcmp(names[1], "kotux"));
    assert(pair[0] == 0x40000 && pair[1] == 1 && number == 0x102345678);
    assert(operation(1) == 8 && overridable(1) == 15 && weak(2) == 16);
    local = 5;
    signal(SIGUSR1, on_signal);
    raise(SIGUSR1);
    assert(handled == SIGUSR1);
    if (fixed) {
        pthread_t id;
        int value = 9;
        void *result;
        assert(!pthread_create(&id, NULL, thread, &value) && !pthread_join(id, &result));
        assert(result == &counter);
    }
    jmp_buf here;
    if (!setjmp(here)) longjmp(here, 1);
    assert(local == 5);
    printf("PASS kernel image %s\n", what);
    exit(0);
}

static void take(uintptr_t place) {
    mmap((void *)(place + 0x4000), 0x4000, PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
}

int main(int argc, char **argv, char **envp, char **apple) {
    (void)envp;
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    assert(!task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count));
    const uintptr_t last = info.max_address - (256ull << 20);
    const char *what = "at its fixed address", *mode = argc > 1 ? argv[1] : "";
    loaded = (uintptr_t)&_mh_execute_header;
    expected = 0x200000000000;
    if (!strcmp(mode, "protected")) {
        // The loader says so if the hardware protects constant data.
        what = "at its fixed address, but this Mac can't protect constant data";
        for (char **a = apple; *a; a++)
            if (!strncmp(*a, "dyld_hw_tpro_pagers", 19)) what = "at its fixed address with protected constant data";
    } else if (*mode) {
        // macOS doesn't allow the third one to anyone.
        take(0x200000000000);
        take(0x7400000000);
        expected = last;
        what = "near the end of the address space";
        if (!strcmp(mode, "occupied")) {
            take(last);
            expected = 0;
            what = "without a second mapping";
        }
    }
    ((void (*)(const char *))machine_image(inside))(what);
    return 1;
}
