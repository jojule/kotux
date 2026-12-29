// SPDX-License-Identifier: GPL-2.0-only
#include "next.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <sys/event.h>
#include <signal.h>
// Simulate lost one-shot timer delivery. The timer thread still accepts
// reprogramming through its pipe, but won't wake just because time passed,
// neither by the timeout of long waits nor by the timer event of short ones.
static atomic_bool drop_timers;
int kevent(int fd, const struct kevent *changes, int nchanges,
           struct kevent *events, int nevents, const struct timespec *timeout) {
    typeof(&kevent) real_wait = next_symbol("kevent");
    if (drop_timers && nchanges == 1 && changes->filter == EVFILT_TIMER)
        return real_wait(fd, NULL, 0, events, nevents, NULL);
    return real_wait(fd, changes, nchanges, events, nevents, drop_timers ? NULL : timeout);
}


static void update_fault(int sig) {
    drop_timers = sig == SIGUSR1;
}
__attribute__((constructor)) static void install(void) {
    signal(SIGUSR1, update_fault);
    signal(SIGUSR2, update_fault);
}
