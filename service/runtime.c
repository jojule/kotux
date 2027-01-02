// SPDX-License-Identifier: GPL-2.0-only
#include "Operations.h"
#include "checkpoint.h"
#include <limits.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int run_kernel(void);
extern char boot_command_line[];
int kotux_input_fd, kotux_output_fd, kotux_disk_fd = -1;
void *kotux_ram;
atomic_int kotux_state;
_Atomic double machine_progress = -1;

int kotux_running(void) { return atomic_load(&kotux_state); }

void kotux_park_halted(void) {
#if TARGET_OS_VISION
    extern void finish_cpu(void);
    finish_cpu();
#endif
    for (;;) pause();
}

void kotux_halt(void) {
    kotux_pause_network();
    machine_halted();
    atomic_store(&kotux_state, 2);
    // Running on a guest task stack. Park rather than unwinding a foreign stack.
#if TARGET_OS_VISION
    extern void finish_cpu(void);
    finish_cpu();
#endif
    for (;;) pause();
}

int kotux_start_device(const char *disk, const char *key, uint16_t port, int input, int output,
                        struct kotux_device device) {
    if (!disk || !key || input < 0 || output < 0) return EINVAL;
    if (*key && (strlen(key) != 68 || strncmp(key, "AAAAC3NzaC1lZDI1NTE5AAAAI", 25) ||
        strspn(key, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/") != 68))
        return EINVAL;
    // That boot runs an init from the disk before it could mount protected files.
    if (kotux_safe_roots() && (port || *key)) return EPROTONOSUPPORT;
    int stopped = 0;
    if (!atomic_compare_exchange_strong(&kotux_state, &stopped, 1)) return EALREADY;
    machine_profile = machine_select(device);
    kotux_input_fd = input;
    kotux_output_fd = output;

    if (kotux_setup_network(*key ? port : 0)) goto failure;

    bool resume = false;
    long delta = 0;
    if (machine_prepare(disk, key, &resume, &delta)) goto failure;
    char hostname[KOTUX_HOSTNAME_BYTES];
    int error = attach_processors(disk, hostname);
    if (error) { errno = error; goto failure; }
    if (resume) {
        if (kotux_resume_kernel(delta)) { errno = EAGAIN; goto failure; }
        return 0;
    }
    // Init learns from us that files are protected, not from the disk. Linux passes on
    // what it doesn't know as a variable.
    if (!port && !*key)
        snprintf(boot_command_line, 512,
                 "maxcpus=%u root=/dev/ivd0 rw ivd.file0=Debian init=/bin/bash%s -- /dev/kotux-init %s",
                 machine_profile.max_cpus, kotux_safe_roots() ? " kotuxsafe=1" : "", hostname);
    else snprintf(boot_command_line, 512,
             "maxcpus=%u root=/dev/ivd0 rw init=/sbin/kotux-init ivd.file0=Debian kotuxkey=%s",
             machine_profile.max_cpus, key);
    if (run_kernel()) {
        errno = EAGAIN;
        goto failure;
    }
    machine_started();
    return 0;
failure: {
    int error = errno;
    kotux_pause_network();
    machine_release();
    atomic_store(&kotux_state, 0);
    return error;
}
}
