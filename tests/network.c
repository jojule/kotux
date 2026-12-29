// SPDX-License-Identifier: GPL-2.0-only
// The end of a session closes its own connections and leaves the client's SSH
// connections alone, also between the deadline and the next check of it.
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include "../service/network.c"

void machine_ram_output(void *data, size_t size) { (void)data; (void)size; }
void machine_input(void) {}
int kotux_running(void) { return 1; }
void kotux_irq_lock(void) {}
void kotux_irq_unlock(void) {}
static int opened, watched; // What Linux hears about
void kotux_relay_accept(void) { opened++; }
int kotux_relay_listen(int fd) { assert(fd >= 0); watched++; return 0; }

static int connection(int slot, struct service *owner) {
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair) && !nonblocking(pair[0]));
    clients[slot] = (typeof(clients[0])){pair[0] + 1, owner};
    return pair[1];
}
static int received(int fd, char *c) {
    int n = -11; // Linux EAGAIN: over TCP it can take a moment
    for (int i = 0; i < 100 && n == -11; i++) if ((n = kotux_receive(fd, c, 1)) == -11) usleep(1000);
    return n;
}
static bool works(int slot, int peer) {
    char c = 0;
    const int fd = clients[slot].fd - 1;
    if (kotux_send(fd, "a", 1) != 1 || read(peer, &c, 1) != 1 || c != 'a') return false;
    return write(peer, "b", 1) == 1 && received(fd, &c) == 1 && c == 'b';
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
    assert(kotux_accept() == -11); // Linux may sleep now, nobody waits
    puts("PASS end of a session with other connections open");

    // A page with several servers: every place can be used, more connections wait in line,
    // and SSH keeps its own places.
    kotux_pause_network();
    for (int i = 0; i < CLIENTS; i++) if (clients[i].fd) kotux_disconnect(clients[i].fd - 1);
    listen_as(&services[SSH], 2222);
    listen_as(&services[FIRST_PORT], 8080);
    int visitors[CLIENTS];
    for (int i = 0; i < CLIENTS; i++) visitors[i] = visit(&services[FIRST_PORT]);
    watched = 0;
    for (int i = SSH_CLIENTS; i < CLIENTS; i++) assert(accepted() == 8080);
    // Once for each listener. Those that wait in line are found after the next disconnect.
    assert(kotux_accept() == -11 && watched == 2);
    visit(&services[SSH]);
    assert(accepted() == 2222);
    kotux_disconnect(clients[SSH_CLIENTS].fd - 1);
    assert(accepted() == 8080 && !accepted());
    for (int i = SSH_CLIENTS + 1; i < CLIENTS; i++) assert(works(i, visitors[i - SSH_CLIENTS]));
    assert(works(SSH_CLIENTS, visitors[CLIENTS - SSH_CLIENTS]));
    puts("PASS many connections at once");

    // A visitor from outside the network of a port is refused. Others may still wait then.
    kotux_pause_network();
    for (int i = 0; i < CLIENTS; i++) if (clients[i].fd) kotux_disconnect(clients[i].fd - 1);
    listen_as(&services[FIRST_PORT], 8080);
    services[FIRST_PORT].address = htonl(0x0a000001);
    services[FIRST_PORT].mask = ~0u;
    visit(&services[FIRST_PORT]);
    int none = -11;
    for (int i = 0; i < 100 && none == -11; i++) if ((none = kotux_accept()) == -11) usleep(1000);
    assert(none == -1 && kotux_accept() == -11);
    puts("PASS visitors from elsewhere");

    // Without a free descriptor Darwin drops the visitor whose turn it is. Linux must come
    // back soon then, because the listener doesn't tell it again about those behind it.
    services[FIRST_PORT].address = services[FIRST_PORT].mask = 0;
    struct rlimit files;
    assert(!getrlimit(RLIMIT_NOFILE, &files));
    const int unlucky = visit(&services[FIRST_PORT]), next = visit(&services[FIRST_PORT]);
    assert(!setrlimit(RLIMIT_NOFILE, &(struct rlimit){0, files.rlim_max}));
    none = -11;
    for (int i = 0; i < 100 && none == -11; i++) if ((none = kotux_accept()) == -11) usleep(1000);
    char end;
    assert(none == -1 && read(unlucky, &end, 1) <= 0);
    assert(!setrlimit(RLIMIT_NOFILE, &files) && accepted() == 8080 && works(SSH_CLIENTS, next));
    kotux_disconnect(clients[SSH_CLIENTS].fd - 1);
    puts("PASS visitors while no descriptor is free");

    // Linux hears about a port that is opened while it runs.
    kotux_pause_network();
    assert(!opened && !session_end && kotux_begin_session(0, 10) == 0 && !opened);
    struct sockaddr_in address = {0};
    socklen_t size = sizeof address;
    const int probe = make_listener(0, htonl(INADDR_LOOPBACK), 0);
    assert(probe >= 0 && !getsockname(probe, (struct sockaddr *)&address, &size));
    close(probe);
    const uint16_t port = ntohs(address.sin_port);
    kotux_listener(port, "test");
    assert(!kotux_forward(port, guests[port].id, 0, 0, 0) && opened == 1);
    assert(kotux_accept() == -11);
    kotux_network_opened(); // nothing new
    assert(opened == 1);
    puts("PASS news about ports");

    // A visitor that has sent everything still gets the answer, and the other way round.
    kotux_pause_network();
    listen_as(&services[FIRST_PORT], 8080);
    char c = 0;
    for (int guest_first = 0; guest_first < 2; guest_first++) {
        const int visitor = visit(&services[FIRST_PORT]);
        assert(accepted() == 8080 && works(SSH_CLIENTS, visitor));
        const int fd = clients[SSH_CLIENTS].fd - 1;
        if (guest_first) {
            assert(!kotux_finish(fd) && read(visitor, &c, 1) == 0);
            assert(write(visitor, "c", 1) == 1 && received(fd, &c) == 1 && c == 'c');
        }
        assert(!shutdown(visitor, SHUT_WR) && received(fd, &c) == 0 && kotux_receive(fd, &c, 1) == 0);
        if (!guest_first) assert(kotux_send(fd, "d", 1) == 1 && read(visitor, &c, 1) == 1 && c == 'd');
        kotux_disconnect(fd);
        close(visitor);
    }
    // The end of the port ends both directions, whichever had ended before. The guest gets
    // nothing more of what had arrived, and the visitor nothing new.
    for (int ended = 0; ended < 4; ended++) {
        const int visitor = visit(&services[FIRST_PORT]);
        assert(accepted() == 8080 && works(SSH_CLIENTS, visitor));
        const int fd = clients[SSH_CLIENTS].fd - 1;
        if (ended & 1) assert(!kotux_finish(fd));
        assert(write(visitor, "late", 4) == 4);
        if (ended & 2) assert(!shutdown(visitor, SHUT_WR));
        assert(received(fd, &c) == 1 && c == 'l'); // so the rest has arrived as well
        if (ended & 2) usleep(10000);              // and the end
        close_service(&services[FIRST_PORT]);
        assert(kotux_receive(fd, &c, 1) == -1 && kotux_send(fd, "e", 1) == -1 && !kotux_destination(fd));
        assert(read(visitor, &c, 1) == 0);
        kotux_disconnect(fd);
        close(visitor);
        listen_as(&services[FIRST_PORT], 8080);
    }
    // Whoever still waits in line when the port ends never gets in.
    const int late = visit(&services[FIRST_PORT]);
    assert(write(late, "late", 4) == 4);
    usleep(10000);
    close_service(&services[FIRST_PORT]);
    listen_as(&services[FIRST_PORT], 8080);
    assert(!accepted() && read(late, &c, 1) <= 0);
    puts("PASS connections that are half closed");
}
