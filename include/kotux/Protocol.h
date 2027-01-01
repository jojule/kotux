// SPDX-License-Identifier: MIT
#pragma once
#include "Machine.h"
#include "Device.h"
#include <limits.h>
#include <errno.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

enum operation {
    START = 1, ATTACH, CONDITIONS, STATUS, SESSION, PORTS_VERSION, PORTS, WIFI,
    FORWARD, CLOSE_PORT, PAUSE_NETWORK, QUIESCE, CANCEL, CHECK, REQUEST, CONTINUE,
    EXPORT, ARCHIVE, PRESSURE, PROGRESS, GENERATION, SAVED, CHANGED, DURATION, PAUSE_MS,
    RESIDENT, LAST_ERROR, TERMINALS, OPEN, ROOT, IS_ROOT, CLOSE, RESIZE, READ, WRITE, DISPLAY, DISPLAY_CLOSE, DISPLAY_SIZE,
    DISPLAY_INPUT, SERVICE_TAKE, SERVICE_REPLY, SERVICE_RESET, SERVICE_GPU_READ,
    FILE_CHANNEL, COMMAND, END_SESSION, CAPTURE_WAIT_MS,
};
struct paths { char first[PATH_MAX], second[PATH_MAX]; };
struct message {
    uint32_t abi, op, length, reserved;
    uint64_t value[5];
};
_Static_assert(sizeof(struct message) == 56 && sizeof(struct kotux_port) == 32, "wire format");
#define IO_LIMIT 65536
#define PORT_LIMIT 65536
// Darwin installs every passed descriptor before copying ancillary data to
// the receiver. Cover XNU's 512-descriptor internal mbuf ceiling so a rejected
// message can close all of them, including ones beyond the protocol's limit.
#define KOTUX_RECEIVE_FDS_MAX 512
static inline void configure_socket(int fd) {
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
}
static inline bool transfer_bytes(int fd, void *p, size_t left, bool send) {
    while (left) {
        ssize_t n = send ? write(fd, p, left) : read(fd, p, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        left -= n;
        p = (char *)p + n;
    }
    return true;
}
// A truncated SCM_RIGHTS message can retain the sender's cmsg_len on Darwin.
// Only descriptors that fit in the returned control bytes may be inspected or closed.
static inline size_t received_rights(const struct msghdr *h, const struct cmsghdr *c, size_t capacity) {
    size_t bytes = h->msg_controllen < capacity ? h->msg_controllen : capacity;
    if (c->cmsg_len < bytes) bytes = c->cmsg_len;
    return bytes < CMSG_LEN(0) ? 0 : (bytes - CMSG_LEN(0)) / sizeof(int);
}
// START and ATTACH transfer two descriptors, FILE_CHANNEL transfers one. On a
// malformed frame the session ends. Never attempt to resynchronize a stream.
static inline bool machine_header(unsigned abi, int fd, struct message *m, bool send, int rights[2]) {
    union { struct cmsghdr align; char data[CMSG_SPACE(KOTUX_RECEIVE_FDS_MAX*sizeof(int))]; } buf = {0};
    struct iovec iov = {m, sizeof *m};
    struct msghdr h = {.msg_iov=&iov, .msg_iovlen=1};
    if (!send || rights) {
        h.msg_control = buf.data;
        h.msg_controllen = sizeof buf;
    }
    if (send) {
        m->abi = abi;
        if (rights) {
            struct cmsghdr *c = CMSG_FIRSTHDR(&h);
            size_t length = (m->op == FILE_CHANNEL ? 1 : 2)*sizeof(int);
            h.msg_controllen = CMSG_SPACE(length);
            c->cmsg_len = CMSG_LEN(length);
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_level = SOL_SOCKET;
            memcpy(CMSG_DATA(c), rights, length);
        }
    }
    ssize_t n;
    do n = send ? sendmsg(fd, &h, 0) : recvmsg(fd, &h, 0); while (n < 0 && errno == EINTR);
    if (n <= 0) return false;
    bool ok = transfer_bytes(fd, (char *)m+n, sizeof *m-n, send) && m->abi == abi;
    if (send) return ok;
    struct cmsghdr *c = CMSG_FIRSTHDR(&h);
    size_t length = (m->op == FILE_CHANNEL ? 1 : 2)*sizeof(int);
    bool want = rights && (m->op == START || m->op == ATTACH || m->op == FILE_CHANNEL);
    if (!c) return ok && !want && !(h.msg_flags & MSG_CTRUNC);
    if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) return false;
    size_t count = received_rights(&h, c, sizeof buf.data);
    if (!ok || !want || (h.msg_flags & MSG_CTRUNC) || c->cmsg_len != CMSG_LEN(length) ||
        count != length / sizeof(int)) {
        for (size_t i = 0; i < count; i++)
            close(((int *)CMSG_DATA(c))[i]);
        return false;
    }
    memcpy(rights, CMSG_DATA(c), length);
    return true;
}

// ATTACH can carry the control mapping and up to KOTUX_RAM_PARTS_MAX files of guest
// RAM. "files" always has room for all of them. "count" is the number to send, or
// becomes the number received. Other replies carry none. Close them after use. A
// failed receive leaves none open.
#define KOTUX_ATTACH_MAX (1 + KOTUX_RAM_PARTS_MAX)
static inline bool attach_header(unsigned abi, int fd, struct message *m, bool send, int *files, unsigned *count) {
    union { struct cmsghdr align; char data[CMSG_SPACE(KOTUX_RECEIVE_FDS_MAX*sizeof(int))]; } buf = {0};
    struct iovec iov = {m, sizeof *m};
    struct msghdr h = {.msg_iov=&iov, .msg_iovlen=1, .msg_control=buf.data, .msg_controllen=sizeof buf};
    struct cmsghdr *c = CMSG_FIRSTHDR(&h);
    if (send) {
        m->abi = abi;
        h.msg_controllen = CMSG_SPACE(*count*sizeof(int));
        c->cmsg_len = CMSG_LEN(*count*sizeof(int));
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_level = SOL_SOCKET;
        memcpy(CMSG_DATA(c), files, *count*sizeof(int));
    } else *count = 0;
    ssize_t n;
    do n = send ? sendmsg(fd, &h, 0) : recvmsg(fd, &h, 0); while (n < 0 && errno == EINTR);
    if (n <= 0) return false;
    bool ok = transfer_bytes(fd, (char *)m+n, sizeof *m-n, send) && m->abi == abi;
    if (send) return ok;
    c = CMSG_FIRSTHDR(&h);
    if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
        // Darwin cuts off what does not fit, but leaves the sender's length.
        size_t received = received_rights(&h, c, sizeof buf.data);
        if (received > KOTUX_ATTACH_MAX) {
            for (size_t i = 0; i < received; ++i) close(((int *)CMSG_DATA(c))[i]);
            return false;
        }
        *count = received;
        memcpy(files, CMSG_DATA(c), received*sizeof(int));
    } else if (c) ok = false;
    if (ok && !(h.msg_flags & MSG_CTRUNC) && (m->op == ATTACH ? *count >= 2 : !*count)) return true;
    while (*count) close(files[--*count]);
    return false;
}

static inline bool header(int fd, struct message *m, bool send, int rights[2]) {
    return machine_header(MACHINE_ABI, fd, m, send, rights);
}
