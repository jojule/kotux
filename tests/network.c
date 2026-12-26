// SPDX-License-Identifier: GPL-2.0-only
// The end of a session closes its own connections and leaves the client's SSH
// connections alone, also between the deadline and the next check of it.
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include "../service/network.c"

void machine_ram_output(void *data, size_t size) { (void)data; (void)size; }
void machine_input(void) {}
int kotux_running(void) { return 1; }

static int connection(int slot, struct service *owner) {
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair) && !nonblocking(pair[0]));
    clients[slot] = (typeof(clients[0])){pair[0] + 1, owner};
    return pair[1];
}
static bool works(int slot, int peer) {
    char c = 0;
    const int fd = clients[slot].fd - 1;
    if (kotux_send(fd, "a", 1) != 1 || read(peer, &c, 1) != 1 || c != 'a') return false;
    if (write(peer, "b", 1) != 1) return false;
    int n = -11; // Linux EAGAIN: over TCP it can take a moment
    for (int i = 0; i < 100 && n == -11; i++) if ((n = kotux_receive(fd, &c, 1)) == -11) usleep(1000);
    return n == 1 && c == 'b';
}

static bool refused(int slot, int peer) {
    char c = 0;
    const int fd = clients[slot].fd - 1;
    assert(write(peer, "b", 1) == 1);
    return kotux_receive(fd, &c, 1) == -1 && kotux_send(fd, "a", 1) == -1;
}
// Any free port, so that the test never collides with another program.
static void listen_as(struct service *s, uint16_t target) {
    const int fd = make_listener(0, htonl(INADDR_LOOPBACK), 0);
    assert(fd >= 0);
    *s = (struct service){.listener = fd + 1, .target = target};
}
static int visit(struct service *s) {
    struct sockaddr_in address;
    socklen_t size = sizeof address;
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0 && !getsockname(s->listener - 1, (struct sockaddr *)&address, &size));
    assert(!connect(fd, (struct sockaddr *)&address, size));
    return fd;
}
static uint16_t accepted(void) {
    int fd = -1;
    for (int i = 0; i < 100 && (fd = kotux_accept()) < 0; i++) usleep(1000);
    return fd < 0 ? 0 : kotux_destination(fd);
}

int main(void) {
    alarm(20);
    signal(SIGPIPE, SIG_IGN);
    ssh_port = 1;
    listen_as(&services[SSH], 2222);
    listen_as(&services[FIRST_PORT], 8080);
    const int ssh = connection(0, &services[SSH]), page = connection(SSH_CLIENTS, &services[FIRST_PORT]);
    session_end = clock_gettime_nsec_np(CLOCK_MONOTONIC) + 10000000000ULL;
    assert(works(0, ssh) && works(SSH_CLIENTS, page));
    visit(&services[FIRST_PORT]);
    assert(accepted() == 8080);

    session_end = 1; // over, but not noticed yet
    visit(&services[FIRST_PORT]);
    assert(refused(SSH_CLIENTS, page) && works(0, ssh) && !accepted());
    visit(&services[SSH]);
    assert(accepted() == 2222 && !accepted());

    kotux_expire_session();
    assert(!session_end && !services[FIRST_PORT].listener && !works(SSH_CLIENTS, page));
    visit(&services[SSH]);
    assert(works(0, ssh) && accepted() == 2222 && !accepted());
    puts("PASS end of a session with other connections open");

    // A page with several servers: every place can be used, more connections wait in line,
    // and SSH keeps its own places.
    kotux_pause_network();
    for (int i = 0; i < CLIENTS; i++) if (clients[i].fd) kotux_disconnect(clients[i].fd - 1);
    listen_as(&services[SSH], 2222);
    listen_as(&services[FIRST_PORT], 8080);
    int visitors[CLIENTS];
    for (int i = 0; i < CLIENTS; i++) visitors[i] = visit(&services[FIRST_PORT]);
    for (int i = SSH_CLIENTS; i < CLIENTS; i++) assert(accepted() == 8080);
    assert(!accepted());
    visit(&services[SSH]);
    assert(accepted() == 2222);
    kotux_disconnect(clients[SSH_CLIENTS].fd - 1);
    assert(accepted() == 8080 && !accepted());
    for (int i = SSH_CLIENTS + 1; i < CLIENTS; i++) assert(works(i, visitors[i - SSH_CLIENTS]));
    assert(works(SSH_CLIENTS, visitors[CLIENTS - SSH_CLIENTS]));
    puts("PASS many connections at once");
}
