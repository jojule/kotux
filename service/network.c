// SPDX-License-Identifier: GPL-2.0-only
// Native listeners and accepted descriptors are host-only. Only the relay
// thread closes an accepted fd. Revocation interrupts I/O immediately without
// letting a recycled fd be mistaken for a new connection.
#include "Operations.h"
#include "checkpoint.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern void kotux_irq_lock(void);
extern void kotux_irq_unlock(void);
extern void kotux_relay_accept(void);
extern int kotux_relay_listen(int fd);

static pthread_mutex_t network = PTHREAD_MUTEX_INITIALIZER;
static uint16_t ssh_port;
static atomic_uint_fast64_t session_end;
static atomic_uint_fast64_t revision;
static struct kotux_port guests[UINT16_MAX + 1];

// A browser opens up to six connections for each server of a page, and keeps them. While
// all places are taken, new ones wait in line. A client's SSH port has a few of its own.
enum { SSH, FIRST_PORT, SERVICES = 33, CLIENTS = 64, SSH_CLIENTS = 8 };
struct service {
    int listener; // descriptor + 1, zero when unused
    bool watched; // Linux hears about connections to it
    uint16_t target;
    uint32_t address, mask;
};
static struct service services[SERVICES];
static struct {
    int fd; // descriptor + 1
    struct service *owner;
} clients[CLIENTS];
static int next_service;

static int nonblocking(int fd) {
    int yes = 1;
    if (fcntl(fd, F_SETFL, O_NONBLOCK) ||
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof yes)) return -1;
    return 0;
}

static int make_listener(uint16_t port, uint32_t address, unsigned index) {
    struct sockaddr_in addr = {
        .sin_len = sizeof(addr), .sin_family = AF_INET,
        .sin_addr.s_addr = address, .sin_port = htons(port),
    };
    int yes = 1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (nonblocking(fd) ||
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes) ||
        (index && setsockopt(fd, IPPROTO_IP, IP_BOUND_IF, &index, sizeof index)) ||
        bind(fd, (struct sockaddr *)&addr, sizeof addr) || listen(fd, CLIENTS)) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

// Linux has to call kotux_accept() once for each new listener. After that the
// listener wakes it. It also calls it when it starts and after a restore.
// Never call this with the network locked.
void kotux_network_opened(void) {
    bool news = false;
    pthread_mutex_lock(&network);
    for (int i = 0; i < SERVICES; i++) news |= services[i].listener && !services[i].watched;
    pthread_mutex_unlock(&network);
    if (!news) return;
    kotux_irq_lock();
    int state = kotux_running();
    if (state == 1 || state == 3) kotux_relay_accept();
    kotux_irq_unlock();
}

int kotux_setup_network(uint16_t port) {
    ssh_port = port;
    // After abrupt client death the previous kernel can still hold the
    // listener briefly. This happens before the disk lock's bounded retry.
    for (int attempt = 0; kotux_open_network(); ++attempt) {
        if (errno != EADDRINUSE || attempt >= 75) return -1;
        usleep(10000);
    }
    return 0;
}
int kotux_open_network(void) {
    if (!ssh_port) return 0;
    pthread_mutex_lock(&network);
    int fd = make_listener(ssh_port, htonl(INADDR_LOOPBACK), 0);
    services[SSH] = (struct service){.listener = fd + 1, .target = 2222};
    pthread_mutex_unlock(&network);
    return fd < 0 ? -1 : 0;
}

static void close_service(struct service *s) {
    if (!s->listener) return;
    close(s->listener - 1);
    for (int i = 0; i < CLIENTS; ++i) {
        if (clients[i].owner == s) {
            clients[i].owner = NULL;
            // Darwin does nothing for both directions at once if one has already ended.
            shutdown(clients[i].fd - 1, SHUT_WR);
            shutdown(clients[i].fd - 1, SHUT_RD);
        }
    }
    *s = (struct service){0};
}
static void end_session_locked(void) {
    for (int i = FIRST_PORT; i < SERVICES; i++) close_service(&services[i]);
    session_end = 0;
}
void kotux_end_session(void) {
    pthread_mutex_lock(&network);
    end_session_locked();
    pthread_mutex_unlock(&network);
}
void kotux_pause_network(void) {
    pthread_mutex_lock(&network);
    close_service(&services[SSH]);
    end_session_locked();
    pthread_mutex_unlock(&network);
}
#if TARGET_OS_VISION
void machine_close_network(void) {
    kotux_pause_network();
    for (int i = 0; i < CLIENTS; ++i)
        if (clients[i].fd) close(clients[i].fd - 1);
    memset(clients, 0, sizeof clients);
    memset(guests, 0, sizeof guests);
    ++revision;
}
#endif
static bool kotux_session_expired(void) {
    uint64_t end = atomic_load(&session_end);
    return end && clock_gettime_nsec_np(CLOCK_MONOTONIC) >= end;
}

// Enforce the access deadline even if the UI is delayed. Only the app
// knows whether the machine needs a background checkpoint.
void kotux_expire_session(void) {
    if (!kotux_session_expired()) return;
    pthread_mutex_lock(&network);
    if (kotux_session_expired()) end_session_locked();
    pthread_mutex_unlock(&network);
}

// Linux calls this on changes to the listening sockets, never on connect().
// A replacement server must not inherit a previous server's Wi-Fi share.
void kotux_listener(uint16_t port, const char *name) {
    pthread_mutex_lock(&network);
    struct kotux_port *guest = &guests[port];
    if (guest->id) {
        for (int i = FIRST_PORT; i < SERVICES; i++)
            if (services[i].target == port) close_service(&services[i]);
    }
    *guest = (struct kotux_port){.number = port};
    if (name) {
        guest->id = revision + 1;
        for (size_t i = 0; i < sizeof guest->name - 1 && name[i]; i++)
            guest->name[i] = name[i] >= ' ' && name[i] <= '~' ? name[i] : '?';
    }
    ++revision;
    pthread_mutex_unlock(&network);
}
uint64_t kotux_ports_version(void) { return revision; }
int kotux_ports(struct kotux_port *ports, int capacity) {
    int total = 0;
    pthread_mutex_lock(&network);
    for (int i = 1; i <= UINT16_MAX; i++) {
        if (!guests[i].id) continue;
        if (total < capacity) ports[total] = guests[i];
        total++;
    }
    pthread_mutex_unlock(&network);
    return total;
}

// Resolve only the specific Wi-Fi interface selected by Network.framework.
// Never substitute a wildcard, cellular, VPN or loopback address.
static uint32_t interface_address(unsigned index, uint32_t *mask) {
    struct ifaddrs *list;
    if (!index || getifaddrs(&list)) return 0;
    uint32_t address = 0;
    for (struct ifaddrs *p = list; p; p = p->ifa_next) {
        if (!p->ifa_addr || !p->ifa_netmask || p->ifa_addr->sa_family != AF_INET ||
            !(p->ifa_flags & IFF_UP) || !(p->ifa_flags & IFF_RUNNING) ||
            (p->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) ||
            if_nametoindex(p->ifa_name) != index) continue;
        address = ((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr;
        *mask = ((struct sockaddr_in *)p->ifa_netmask)->sin_addr.s_addr;
        if (address && *mask && (ntohl(address) >> 24) != 127) break;
        address = 0;
    }
    freeifaddrs(list);
    return address;
}
uint32_t kotux_wifi_address(unsigned index) {
    uint32_t mask;
    return interface_address(index, &mask);
}

static int bind_port(uint16_t port, unsigned index, uint32_t address, uint32_t mask) {
    struct service *slot = NULL;
    for (int i = FIRST_PORT; i < SERVICES; i++) {
        struct service *s = &services[i];
        if (!s->listener && !slot) slot = s;
        if (s->target == port && !!s->address == !!address)
            return s->address == address ? 0 : EADDRINUSE;
    }
    if (!slot) return ENOSPC;
    int fd = make_listener(port, address ? address : htonl(INADDR_LOOPBACK), index);
    if (fd < 0) return errno;
    *slot = (struct service){.listener = fd + 1, .target = port, .address = address, .mask = mask};
    return 0;
}
static int forward(uint16_t port, uint64_t id, unsigned index, uint32_t address, uint32_t seconds) {
    if (seconds > 7200 || (port && (port < 1024 || port == 2222 || port == 2223 || port == ssh_port)))
        return EINVAL;
    uint32_t mask = 0;
    if (index || address) {
        if (!id || !index || !address || interface_address(index, &mask) != address)
            return EADDRNOTAVAIL;
    }
    pthread_mutex_lock(&network);
    int error = 0;
    int state = kotux_running();
    if ((state != 1 && state != 3) || (seconds ? session_end != 0 : !session_end || kotux_session_expired()))
        error = EBUSY;
    else if (id && guests[port].id != id) error = ESTALE;
    else if (port) error = bind_port(port, index, address, mask);
    if (!error && seconds)
        session_end = clock_gettime_nsec_np(CLOCK_MONOTONIC) + seconds * 1000000000ULL;
    pthread_mutex_unlock(&network);
    if (!error && port) kotux_network_opened();
    return error;
}
int kotux_begin_session(uint16_t port, uint32_t seconds) {
    // The simulator SSH harness can reserve a loopback port before server startup.
    if (!seconds) return EINVAL;
    return forward(port, 0, 0, 0, seconds);
}
int kotux_forward(uint16_t port, uint64_t id, unsigned index, uint32_t address, uint32_t seconds) {
    if (!port || !id) return EINVAL;
    return forward(port, id, index, address, seconds);
}
void kotux_close_port(uint16_t port, int wifi) {
    pthread_mutex_lock(&network);
    for (int i = FIRST_PORT; i < SERVICES; ++i)
        if (services[i].target == port && !!services[i].address == !!wifi) close_service(&services[i]);
    pthread_mutex_unlock(&network);
}

void kotux_disconnect(int fd) {
    pthread_mutex_lock(&network);
    for (int i = 0; i < CLIENTS; i++)
        if (clients[i].fd == fd + 1) clients[i] = (typeof(clients[i])){0};
    close(fd);
    pthread_mutex_unlock(&network);
}
uint16_t kotux_destination(int fd) {
    uint16_t port = 0;
    pthread_mutex_lock(&network);
    for (int i = 0; i < CLIENTS; i++)
        if (clients[i].fd == fd + 1 && clients[i].owner) port = clients[i].owner->target;
    pthread_mutex_unlock(&network);
    return port;
}
// Returns a descriptor, -11 (Linux EAGAIN) if nobody waits, or -1 if somebody
// may still wait although this call accepted nobody. A listener that is full or
// has none waiting is asked again after its next connection, or after a
// kotux_disconnect(). The ports of a session that is over are about to be closed.
int kotux_accept(void) {
    const bool expired = kotux_session_expired();
    pthread_mutex_lock(&network);
    int fd = -1, nobody = -11;
    // Rotate across ports and preserve the separate SSH quota in test builds.
    for (int tried = 0; tried < SERVICES; tried++) {
        int i = next_service;
        next_service = (next_service + 1) % SERVICES;
        struct service *s = &services[i];
        if (!s->listener || (expired && i != SSH)) continue;
        // Watch first, then look. So a connection can't come between the two.
        if (!s->watched) {
            s->watched = !kotux_relay_listen(s->listener - 1);
            if (!s->watched) nobody = -1;
        }
        int j = ssh_port && i != SSH ? SSH_CLIENTS : 0;
        int limit = i == SSH ? SSH_CLIENTS : CLIENTS;
        while (j < limit && clients[j].fd) j++;
        if (j == limit) continue;
        struct sockaddr_in peer;
        socklen_t size = sizeof peer;
        machine_ram_output(&peer, sizeof peer);
        fd = accept(s->listener - 1, (struct sockaddr *)&peer, &size);
        if (fd < 0) {
            if (errno != EAGAIN) nobody = -1;
            continue;
        }
        if (nonblocking(fd) || ((peer.sin_addr.s_addr ^ s->address) & s->mask)) {
            close(fd);
            fd = nobody = -1;
            continue;
        }
        // The sender has decided what goes out now. Never wait for more.
        int yes = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
        clients[j].fd = fd + 1;
        clients[j].owner = s;
        break;
    }
    pthread_mutex_unlock(&network);
    return fd < 0 ? nobody : fd;
}
static int relay_result(ssize_t n) {
    // Linux EAGAIN is 11. Other negative results close the relay.
    if (n >= 0) return (int)n;
    return errno == EAGAIN || errno == EINTR ? -11 : -1;
}
// Between the deadline and the next check of it, only stop what belongs to the
// session. A client's own SSH connections go on, and it can open new ones.
static bool access_ended(int fd) {
    if (!kotux_session_expired()) return false;
    bool ended = true;
    pthread_mutex_lock(&network);
    for (int i = 0; i < CLIENTS; i++)
        if (clients[i].fd == fd + 1) ended = clients[i].owner != &services[SSH];
    pthread_mutex_unlock(&network);
    return ended;
}
// 0 if the visitor has sent everything. It may still wait for the answer. After the end of
// its port nothing counts any more. Darwin still hands out what had arrived before, if the
// visitor had also ended its side.
int kotux_receive(int fd, void *data, size_t n) {
    machine_ram_output(data, n);
    int count = access_ended(fd) ? -1 : relay_result(recv(fd, data, n, 0));
    if (!kotux_destination(fd)) return -1;
    if (count > 0) machine_input();
    return count;
}
int kotux_send(int fd, const void *data, size_t n) {
    return access_ended(fd) ? -1 : relay_result(send(fd, data, n, 0));
}
// The guest has sent everything. It still reads what the visitor sends.
int kotux_finish(int fd) {
    return access_ended(fd) ? -1 : relay_result(shutdown(fd, SHUT_WR));
}
