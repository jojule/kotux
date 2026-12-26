// SPDX-License-Identifier: GPL-2.0-only
// The service worker serializes teardown with the next attach. All guest CPUs
// must be at the checkpoint barrier or in machine_halt before we get here.
#include "../../service/checkpoint.h"
#include "Machine.h"
#include <sys/mman.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

extern void stop_timer(void), stop_irq(void), join_cpus(void);
extern void machine_close_network(void), machine_reset_terminals(void);
extern void machine_reset_files(void);
extern void machine_finish_checkpoint(void), machine_reset_checkpoint(void);
extern int kotux_input_fd;
extern struct machine *server_machine;

// Only descriptors owned by the Linux socket and pipe adapters belong here.
// Never sweep process descriptors in an app with live renderers.
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct descriptor {
    int fd;
    struct descriptor *next;
} *descriptors;

void machine_track_fd(int fd, int add) {
    pthread_mutex_lock(&lock);
    if (add) {
        struct descriptor *entry = malloc(sizeof *entry);
        if (entry) {
            *entry = (struct descriptor){fd, descriptors};
            descriptors = entry;
        }
    } else {
        for (struct descriptor **link = &descriptors; *link; link = &(*link)->next) {
            if ((*link)->fd != fd) continue;
            struct descriptor *old = *link;
            *link = old->next;
            free(old);
            break;
        }
    }
    pthread_mutex_unlock(&lock);
}

void machine_retire(void) {
    if (kotux_state == 0) machine_reset_files();
    if (kotux_state != 2 && kotux_state != 4) return;
    machine_finish_checkpoint();
    join_cpus();
    machine_reset_files();
    machine_finish_disk();
    stop_timer();
    stop_irq();
    machine_reset_terminals();
    machine_close_network();
    while (descriptors) {
        int fd = descriptors->fd;
        machine_track_fd(fd, 0);
        close(fd);
    }
    close(kotux_input_fd);
    close(kotux_output_fd);
    munmap(server_machine, MACHINE_BYTES);
    server_machine = NULL;
    machine_release();
    machine_reset_checkpoint();
}
