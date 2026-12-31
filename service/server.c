// SPDX-License-Identifier: GPL-2.0-only
#include "Protocol.h"
#include "Service.h"
#include "checkpoint.h"
#include "image.h"
#include <TargetConditionals.h>
#include <stdlib.h>
#include <pthread.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <stdio.h>
#include "services.inc"

extern struct machine *server_machine;
unsigned kotux_terminal_poll(void);
int kotux_display_configure(unsigned width, unsigned height);
uint64_t kotux_display_stage(uint64_t previous);
int kotux_display_close(uint64_t revision);
int kotux_display_input(uint64_t revision, unsigned type, unsigned a, unsigned b);
static int connection;
int attach_processors(const char *disk, char hostname[KOTUX_HOSTNAME_BYTES]) {
    char temp[PATH_MAX];
    if (snprintf(temp, sizeof temp, "%s.XXXXXX", disk) >= sizeof temp) return ENAMETOOLONG;
    int fd = mkstemp(temp);
    if (fd < 0) return errno;
    int rc = EIO;
    if (unlink(temp) || ftruncate(fd, MACHINE_BYTES)) goto done;
    struct machine *m = mmap(NULL, MACHINE_BYTES, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) goto done;
    m->abi = MACHINE_ABI;
    m->count = machine_profile.max_cpus;
    m->bytes = kotux_ram_bytes();
    struct message msg = {.op=ATTACH};
    msg.value[1] = KOTUX_OFFER;
    msg.value[2] = KOTUX_SERVICES;
    msg.value[3] = KOTUX_FEATURES;
    msg.value[4] = KOTUX_ABI_VERSION;
    int files[KOTUX_ATTACH_MAX] = {fd};
    unsigned count = machine_ram_files(files + 1, &msg.value[0]);
    if (!count++) {
        rc = errno;
        munmap(m, MACHINE_BYTES);
        goto done;
    }
    bool sent = attach_header(MACHINE_ABI, connection, &msg, true, files, &count);
    while (count > 1) close(files[--count]);
    if (!sent || !header(connection, &msg, false, NULL) || msg.op != ATTACH || msg.length) _exit(74);
    rc = msg.value[0];
    // The fresh control mapping is zero-filled for clients without a name.
    // Never read shared memory again after validating the private snapshot.
    if (!rc) {
        memcpy(hostname, m->initial_hostname, KOTUX_HOSTNAME_BYTES);
        machine_answer_nearby(m->nearby_wanted == 1);
        if (!kotux_valid_initial_hostname(hostname)) rc = EINVAL;
    }
    // A v7 client predating services echoes the original offer unchanged.
    if (!rc && msg.value[1] == KOTUX_ACCEPT) {
        rc = msg.value[2] > KOTUX_SERVICES ? EINVAL : enable_services(msg.value[2]);
    }
    if (rc) munmap(m, MACHINE_BYTES);
    else server_machine = m;
done:
    close(fd);
    return rc;
}

// EOF must also interrupt a blocked boot or a vCPU waiting on a dead peer.
static void *watch(void *unused) {
    int queue = kqueue();
    struct kevent change, event;
    EV_SET(&change, connection, EVFILT_READ, EV_ADD|EV_CLEAR, 0, 0, NULL);
    if (queue < 0 || kevent(queue, &change, 1, NULL, 0, NULL)) _exit(74);
    for (;;) {
        if (kevent(queue, NULL, 0, &event, 1, NULL) < 0) {
            if (errno == EINTR) continue;
            _exit(74);
        }
        if (event.flags & (EV_EOF|EV_ERROR)) _exit(0);
    }
}

static union { struct paths paths; char io[IO_LIMIT]; struct kotux_port ports[PORT_LIMIT]; } body;
static bool dispatch(struct message *m, int fds[2]) {
    uint64_t *v = m->value;
    uint64_t result = 0;
    unsigned bytes = 0;
    if (m->op == START || m->op == ARCHIVE || m->op == EXPORT) {
        if (m->length != sizeof body.paths || !transfer_bytes(connection, &body.paths, m->length, false) ||
            body.paths.first[PATH_MAX-1] || body.paths.second[PATH_MAX-1]) return false;
    } else if (m->op == WRITE || m->op == SERVICE_REPLY || m->op == COMMAND) {
        if (m->length > IO_LIMIT || !transfer_bytes(connection, body.io, m->length, false)) return false;
    } else if (m->length) return false;
    switch (m->op) {
        case START:
            if (v[4] > 1) return false;
            machine_client_parts(m->reserved & KOTUX_START_PARTS);
            result = kotux_start_device(body.paths.first, body.paths.second, v[0], fds[0], fds[1],
                                         (struct kotux_device){v[1],v[2],v[3],v[4]});
            if (result) { close(fds[0]); close(fds[1]); }
            break;
        case SERVICE_TAKE:
            result = service_take(body.io, &bytes);
            break;
        case SERVICE_REPLY:
            if (v[2] > 1 || m->length > KOTUX_SERVICE_BYTES) return false;
            result = service_reply((struct kotux_service_token){v[0],v[1]},body.io,m->length,v[2]);
            break;
        case SERVICE_GPU_READ:
            if (!v[3] || v[3] > KOTUX_SERVICE_BYTES) return false;
            result = service_gpu_read((struct kotux_service_token){v[0],v[1]}, v[2], body.io, v[3]);
            if (!result) bytes = v[3];
            break;
        case SERVICE_RESET: result = service_reset(); break;
        case CONDITIONS: kotux_conditions(v[0],v[1],v[2]); break;
        case STATUS: result = kotux_running(); break;
        case SESSION: result = kotux_begin_session(v[0],v[1]); break;
        case PORTS_VERSION: result = kotux_ports_version(); break;
        case PORTS: {
            if (v[0] > PORT_LIMIT) return false;
            memset(body.ports, 0, v[0]*sizeof *body.ports);
            int n = kotux_ports(body.ports,v[0]);
            result = n;
            if (n > 0) bytes = (n > v[0] ? v[0] : n)*sizeof *body.ports;
            break;
        }
        case WIFI: result = kotux_wifi_address(v[0]); break;
        case FORWARD: result = kotux_forward(v[0],v[1],v[2],v[3],v[4]); break;
        case CLOSE_PORT: kotux_close_port(v[0],v[1]); break;
        case END_SESSION: kotux_end_session(); break;
        case PAUSE_NETWORK: kotux_pause_network(); break;
        case QUIESCE: kotux_quiesce(); break;
        case CANCEL: result = kotux_cancel_quiesce(); break;
        case CHECK: result = kotux_check_guest(); break;
        case REQUEST: kotux_request(v[0]); break;
        case CONTINUE: result = kotux_continue(); break;
        case EXPORT: result = kotux_export(body.paths.first); break;
        case ARCHIVE: result = kotux_archive(body.paths.first,body.paths.second,v[0]); break;
        case PRESSURE: kotux_pressure(); break;
        case PROGRESS: { double p = kotux_progress(); memcpy(&result,&p,sizeof p); break; }
        case GENERATION: result = kotux_generation(); break;
        case SAVED: result = kotux_saved_at(); break;
        case CHANGED: result = kotux_changed(); break;
        case DURATION: result = kotux_duration(); break;
        case CAPTURE_WAIT_MS: result = kotux_capture_wait_ms(); break;
        case PAUSE_MS: result = kotux_pause_ms(); break;
        case RESIDENT: result = kotux_resident(); break;
        case LAST_ERROR: result = kotux_last_error(); break;
        case DISPLAY_SIZE:
            if (v[0] > UINT_MAX || v[1] > UINT_MAX) return false;
            result = kotux_display_configure(v[0],v[1]);
            break;
        case DISPLAY: result = kotux_display_stage(v[0]); break;
        case DISPLAY_INPUT:
            if (v[1] > UINT_MAX || v[2] > UINT_MAX || v[3] > UINT_MAX) return false;
            result = kotux_display_input(v[0], v[1], v[2], v[3]);
            break;
        case DISPLAY_CLOSE: result = kotux_display_close(v[0]); break;
        case FILE_CHANNEL:
            result = kotux_files_attach(fds[0], v[0], v[1], v + 2);
            if (result) close(fds[0]);
            break;
        case COMMAND: result = kotux_terminal_command(v[0],body.io,m->length); break;
        case TERMINALS: result = v[0] == 1 ? kotux_terminal_poll() : kotux_terminals(); break;
        case OPEN: result = kotux_terminal_open(v[0],v[1],v[2]); break;
        case ROOT: result = kotux_terminal_open_root(v[0],v[1],v[2]); break;
        case IS_ROOT: result = kotux_terminal_is_root(v[0]); break;
        case CLOSE: kotux_terminal_close(v[0]); break;
        case RESIZE: kotux_terminal_resize(v[0],v[1],v[2]); break;
        case READ: {
            if (v[1] > IO_LIMIT) return false;
            int n = kotux_terminal_read(v[0],body.io,v[1]);
            if (n > 0) bytes = n;
            result = n;
            break;
        }
        case WRITE: result = kotux_terminal_write(v[0],body.io,m->length); break;
        default: return false;
    }
    struct message reply = {.op=0,.length=bytes,.value={result}};
    if (m->op == STATUS) reply.value[1] = kotux_generation();
    // A service that doesn't know protected files ignores the values. So confirm them.
    if (m->op == FILE_CHANNEL && !result) memcpy(reply.value + 1, v, 4 * sizeof *v);
    return header(connection, &reply, true, NULL) && transfer_bytes(connection, &body, bytes, true);
}

static void serve(int fd) {
    connection = fd;
    configure_socket(fd);
#if !TARGET_OS_VISION
    pthread_t monitor;
    if (pthread_create(&monitor, NULL, watch, NULL)) _exit(74);
#endif
    struct message m;
    int fds[2];
    while (header(fd,&m,false,fds) && dispatch(&m,fds)) {}
#if TARGET_OS_VISION
    extern void machine_retire(void);
    close(fd);
    machine_retire();
#else
    _exit(0);
#endif
}

// Every thread of the kernel starts from here, so all of them run at the
// fixed address.
void machine_serve(int fd) {
    ((void (*)(int))machine_image(serve))(fd);
}
