// SPDX-License-Identifier: MIT
#include <kotux/Client.h>
#include <kotux/Channel.h>
#include <kotux/Memory.h>

int kotux_map(struct kotux_client *c, int control, int ram) {
    return kotux_map_parts(c, control, &ram, 1, 0);
}

int kotux_map_parts(struct kotux_client *c, int control, const int *ram, unsigned count, uint64_t part) {
    if (!c || c->control) return EINVAL;
    struct stat info;
    if (fstat(control, &info) || info.st_size != MACHINE_BYTES) return EPROTO;
    struct machine *m = mmap(NULL, MACHINE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, control, 0);
    if (m == MAP_FAILED) return errno;
    uint64_t n = m->bytes;
    int error = EPROTO;
    if (m->abi == MACHINE_ABI && m->count && m->count <= MACHINE_CPUS &&
        n && n <= MACHINE_MAX_RAM && !(n % MACHINE_PAGE)) {
        void *mem;
        error = kotux_map_ram(&mem, ram, count, n, part);
        if (!error) {
            *c = (struct kotux_client){.control = m, .ram = mem, .bytes = n};
            return 0;
        }
    }
    munmap(m, MACHINE_BYTES);
    return error;
}

void kotux_unmap(struct kotux_client *c) {
    if (c->control) munmap(c->control, MACHINE_BYTES);
    if (c->ram) munmap(c->ram, c->bytes);
    *c = (struct kotux_client){0};
}

int kotux_status(int fd, unsigned *state, uint64_t *generation) {
    struct message msg = {.op = STATUS};
    configure_socket(fd);
    if (!header(fd, &msg, true, NULL) || !header(fd, &msg, false, NULL)) return EPIPE;
    if (msg.op || msg.length || msg.reserved || msg.value[0] > 6) return EPROTO;
    if (state) *state = msg.value[0];
    if (generation) *generation = msg.value[1];
    return 0;
}

int kotux_start(struct kotux_client *c, int fd, const char *disk, int in, int out,
                struct kotux_device d, unsigned services, int (*ready)(struct kotux_client *)) {
    if (!c || c->control || !disk || !*disk || in < 0 || out < 0 || services & ~KOTUX_SERVICES)
        return EINVAL;
    struct paths paths = {0};
    if (strlcpy(paths.first, disk, sizeof paths.first) >= sizeof paths.first) return ENAMETOOLONG;
    struct message m = {.op = START, .length = sizeof paths, .reserved = KOTUX_START_PARTS,
                        .value = {0, d.family, d.processors, d.memory_bytes, d.prefer_4g}};
    int files[KOTUX_ATTACH_MAX];
    unsigned count;
    configure_socket(fd);
    if (!header(fd, &m, true, (int[]){in, out}) || !transfer_bytes(fd, &paths, sizeof paths, true) ||
        !attach_header(MACHINE_ABI, fd, &m, false, files, &count)) return EPIPE;
    if (m.op != ATTACH) {
        return !m.op && !m.length && !m.reserved && m.value[0] && m.value[0] <= INT_MAX ?
               (int)m.value[0] : EPROTO;
    }
    int rc = m.length || m.reserved || m.value[1] != KOTUX_OFFER ||
             (m.value[4] >> 16) != KOTUX_ABI_MAJOR ? EPROTO :
             kotux_map_parts(c, files[0], files + 1, count - 1, m.value[0]);
    while (count) close(files[--count]);
    if (!rc) {
        c->version = m.value[4];
        c->features = m.value[3];
        c->services = m.value[2] & services;
        if (ready) rc = ready(c);
    }
    m = (struct message){.op = ATTACH, .value = {rc, KOTUX_ACCEPT, c->services}};
    if (!header(fd, &m, true, NULL) || !header(fd, &m, false, NULL)) return EPIPE;
    if (m.op || m.length || m.reserved || m.value[0] > INT_MAX) return EPROTO;
    return rc ? rc : (int)m.value[0];
}

int kotux_translate_page(struct kotux_client *c, struct processor *p, uint64_t address,
                         unsigned permission, unsigned char **page) {
    if (!c || !c->control || !p || !page ||
        (permission != READ_PAGE && permission != WRITE_PAGE && permission != EXEC_PAGE)) return EINVAL;
    *page = NULL;
    p->address = address & ~(uint64_t)(MACHINE_PAGE - 1);
    p->permission = permission;
    p->command = TRANSLATE;
    handoff(p, 0);
    if (!acquire_turn(c->control, p, 0)) return EPIPE;
    if (p->offset == UINT64_MAX) return EFAULT;
    if (p->offset >= c->bytes || p->offset % MACHINE_PAGE) return EPROTO;
    *page = c->ram + p->offset;
    return 0;
}
