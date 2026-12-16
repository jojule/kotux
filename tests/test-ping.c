// SPDX-License-Identifier: GPL-2.0-only
// Linked only into the Mac regression test. Keep the first ICMP and UDP
// descriptors readable while recvmsg reports ENOTCONN, as after sleep.
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

static atomic_int ping_fd = -1;
static atomic_int udp_fd = -1;
static int peer = -1, opens, udp_opens;

int socket(int domain, int type, int protocol) {
    if (domain != AF_INET || type != SOCK_DGRAM || protocol != IPPROTO_ICMP) {
        int (*real_socket)(int, int, int) = dlsym(RTLD_NEXT, "socket");
        int fd = real_socket(domain, type, protocol);
        if (domain == AF_INET && type == SOCK_DGRAM && protocol == IPPROTO_UDP) {
            udp_opens++;
            udp_fd = fd;
        }
        return fd;
    }
    int pair[2];
    if (peer >= 0) close(peer);
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
    peer = pair[1];
    opens++;
    ping_fd = pair[0];
    return pair[0];
}

ssize_t sendmsg(int fd, const struct msghdr *msg, int flags) {
    if (fd == udp_fd) {
        if (udp_opens == 1) {
            struct sockaddr_in local;
            socklen_t len = sizeof local;
            assert(!getsockname(fd, (struct sockaddr *)&local, &len));
            local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            assert(sendto(fd, "!", 1, 0, (struct sockaddr *)&local, len) == 1);
        } else {
            fprintf(stderr, "[test] fresh UDP send\n");
        }
        return msg->msg_iov[0].iov_len;
    }
    if (fd != ping_fd) {
        ssize_t (*real_send)(int, const struct msghdr *, int) = dlsym(RTLD_NEXT, "sendmsg");
        return real_send(fd, msg, flags);
    }
    if (opens == 1) {
        assert(write(peer, "!", 1) == 1);
    } else {
        fprintf(stderr, "[test] fresh ping socket\n");
    }
    return msg->msg_iov[0].iov_len;
}

ssize_t recvmsg(int fd, struct msghdr *msg, int flags) {
    if (fd == udp_fd) {
        errno = ENOTCONN;
        return -1;
    }
    if (fd != ping_fd) {
        ssize_t (*real_recv)(int, struct msghdr *, int) = dlsym(RTLD_NEXT, "recvmsg");
        return real_recv(fd, msg, flags);
    }
    errno = opens == 1 ? ENOTCONN : EAGAIN;
    return -1;
}
