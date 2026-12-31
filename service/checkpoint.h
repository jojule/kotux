// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "resources.h"
#include "Machine.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include "Disk.h"

extern void *kotux_ram;
extern int kotux_disk_fd, kotux_output_fd;
extern atomic_int kotux_state;
extern _Atomic double machine_progress;
extern int kotux_resume_kernel(long delta);

// Can the client of the next start map guest RAM from several files?
void machine_client_parts(bool supported);
unsigned machine_ram_files(int fds[KOTUX_RAM_PARTS_MAX], uint64_t *part);
int attach_processors(const char *disk, char hostname[KOTUX_HOSTNAME_BYTES]);
int machine_prepare(const char *disk, const char *key, bool *resume, long *delta);
void machine_release(void);
int machine_halted(void);
void machine_started(void);
void machine_input(void);
void machine_desktop_input(void);
bool machine_audio_duplex(uint64_t now);
bool machine_manual_snapshots(void);
uint64_t machine_instructions(void);
void machine_ram_output(void *data, size_t length);
void machine_ram_translation(uint64_t offset);
bool machine_ram_marked(uint64_t offset);
void machine_expire_translations(void);
void machine_answer_nearby(bool wanted);
void machine_reset_vectors(void);
void machine_disk_write(uint64_t offset, size_t size);
void machine_disk_failed(void);
void machine_finish_disk(void);
uint64_t kotux_monotonic(void);
// Guest monotonic time minus CLOCK_UPTIME_RAW.
uint64_t kotux_clock_bias(void);
int kotux_open_network(void);
void kotux_network_opened(void);
int kotux_setup_network(uint16_t port);
void kotux_expire_session(void);
