// SPDX-License-Identifier: GPL-2.0-only
#ifndef KOTUX_HOST_H
#define KOTUX_HOST_H
#include <stdint.h>
#include "Device.h"

// All values but fd are zero for ordinary files, see kotux/Safe.h.
int kotux_files_attach(int fd, uint64_t protocol, uint64_t roots, const uint64_t policy[2]);
unsigned kotux_safe_roots(void);
void kotux_safe_policy(uint64_t policy[2]);
int kotux_terminal_command(int slot, const void *arguments, int length);

// The native Linux instance owns its descriptors for the process lifetime.
// Input is a console pipe or a TTY. Output includes both printk and /dev/tty1.
// The kernel chooses the profile from hardware facts and a cold-boot preference.
int kotux_start_device(const char *disk, const char *publicBlob, uint16_t port,
                        int input, int output, struct kotux_device device);
void kotux_conditions(unsigned thermal, int constrained, uint64_t available);
int kotux_running(void);
// States: 0 offline, 1 running, 2 halted, 3 saving, 4 durably suspended,
// 5 paused in memory after a failed final checkpoint, 6 kernel disconnected.
// A zero port leaves the preview closed. Session grants never persist.
int kotux_begin_session(uint16_t port, uint32_t seconds);
// One entry per reachable guest TCP port. IDs change on listener replacement.
uint64_t kotux_ports_version(void);
int kotux_ports(struct kotux_port *ports, int capacity);
// Address is in network byte order. Zero index and address mean loopback.
uint32_t kotux_wifi_address(unsigned index);
// A positive duration starts a new grant atomically with the first bind.
// Zero requires an existing grant and never extends it.
int kotux_forward(uint16_t port, uint64_t id, unsigned index, uint32_t address, uint32_t seconds);
void kotux_close_port(uint16_t port, int wifi);
// Revoke only the timed forwards, leaving the machine running.
void kotux_end_session(void);
void kotux_pause_network(void);
void kotux_quiesce(void);
// Foreground recovery only. A checkpoint that already claimed the request
// must finish before the normal continue path is safe.
int kotux_cancel_quiesce(void);
// Service overdue guest timers. Returns the polling gap in ms if the
// running guest is overdue, otherwise zero.
uint64_t kotux_check_guest(void);
void kotux_request(int suspend);
int kotux_continue(void);
int kotux_export(const char *directory);
int kotux_archive(const char *disk, const char *destination, int operation);
void kotux_pressure(void);
// Fraction of installation or checkpoint work, negative during unmeasured waits.
double kotux_progress(void);
uint64_t kotux_generation(void);
// Capture time of the last successful checkpoint in Unix seconds, or zero.
uint64_t kotux_saved_at(void);
uint64_t kotux_changed(void);
uint64_t kotux_duration(void);
// Milliseconds spent frozen during the latest save, including cloning.
uint64_t kotux_pause_ms(void);
// From the first queued request (automatic decision for periodic saves)
// through filesystem sync and the last CPU parking, in milliseconds.
uint64_t kotux_capture_wait_ms(void);
uint64_t kotux_resident(void);
int kotux_last_error(void);
// Local terminals. A zero key and port opt into local boot. Slot numbers
// start at zero. Reads and writes return a byte count and never block.
unsigned kotux_terminals(void);
int kotux_terminal_open(int slot, int cols, int rows);
int kotux_terminal_open_root(int slot, int cols, int rows);
// Launch identity of a local session, including after checkpoint restore.
int kotux_terminal_is_root(int slot);
void kotux_terminal_close(int slot);
void kotux_terminal_resize(int slot, int cols, int rows);
int kotux_terminal_read(int slot, void *bytes, int count);
int kotux_terminal_write(int slot, const void *bytes, int count);
#endif
