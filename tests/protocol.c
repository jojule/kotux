// SPDX-License-Identifier: MIT
#include <kotux/Protocol.h>
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>

#define TEST_MAX_RIGHTS 8

static void truncated_control(void) {
    // Darwin can report the sender's length after copying only two rights.
    union { struct cmsghdr align; char data[CMSG_SPACE(2 * sizeof(int))]; } control = {0};
    struct msghdr msg = {.msg_control = control.data,
                        .msg_controllen = CMSG_SPACE(2 * sizeof(int)), .msg_flags = MSG_CTRUNC};
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_len = CMSG_LEN(8 * sizeof(int));
    assert(received_rights(&msg, c, sizeof control.data) == 2);
}

static unsigned open_descriptors(void) {
    unsigned count = 0;
    for (int fd = 0; fd < 256; ++fd)
        if (fcntl(fd, F_GETFD) != -1) ++count;
    return count;
}

static void receive_rights(unsigned count, unsigned op, bool accepted) {
    assert(count <= TEST_MAX_RIGHTS);
    const unsigned before = open_descriptors();
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    int sent[TEST_MAX_RIGHTS];
    for (unsigned i = 0; i < count; ++i) {
        sent[i] = open("/dev/null", O_RDONLY);
        assert(sent[i] >= 0);
    }
    union { struct cmsghdr align; char data[CMSG_SPACE(TEST_MAX_RIGHTS * sizeof(int))]; } control = {0};
    struct message request = {.abi = MACHINE_ABI, .op = op};
    struct iovec iov = {&request, sizeof request};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1,
                        .msg_control = control.data, .msg_controllen = CMSG_SPACE(count * sizeof(int))};
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_len = CMSG_LEN(count * sizeof(int));
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(c), sent, count * sizeof(int));
    assert(sendmsg(pair[0], &msg, 0) == sizeof request);
    for (unsigned i = 0; i < count; ++i) close(sent[i]);

    struct message reply;
    int received[2] = {-1, -1};
    bool ok = header(pair[1], &reply, false, received);
    assert(ok == accepted);
    if (accepted) {
        unsigned n = op == FILE_CHANNEL ? 1 : 2;
        assert(n == count);
        for (unsigned i = 0; i < n; ++i) {
            assert(received[i] >= 0);
            close(received[i]);
        }
    }
    assert(fcntl(pair[0], F_GETFD) != -1 && fcntl(pair[1], F_GETFD) != -1);
    close(pair[0]);
    close(pair[1]);
    unsigned after = open_descriptors();
    if (after != before) fprintf(stderr, "rights count %u op %u: %u descriptors before, %u after\n",
                                 count, op, before, after);
    assert(after == before);
}

int main(void) {
    truncated_control();
    receive_rights(2, START, true);
    receive_rights(1, FILE_CHANNEL, true);
    receive_rights(2, STATUS, false);
    receive_rights(8, START, false);
    puts("PASS protocol descriptor validation and cleanup");
}
