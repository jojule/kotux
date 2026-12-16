// SPDX-License-Identifier: GPL-2.0-only
// The guest serializes requests. Only this worker can block on the app or
// iCloud. Guest CPUs sleep in a Linux wait queue, including during a save.
#include "Protocol.h"
#include "checkpoint.h"
#include <dispatch/dispatch.h>
#include <stdatomic.h>

extern void kotux_service_notify(void);
static int stream = -1;
static struct ios_request request;
static struct ios_reply reply;
static char path[IOS_PATH_SIZE], payload[IOS_IO_SIZE];
enum { IDLE, BUSY, DONE };
static atomic_int status;
#if TARGET_OS_VISION
// The in-process kernel can be reused. Complete outstanding provider work
// before the next guest can attach or read a previous disk's response.
static dispatch_queue_t worker;
static void reset(void *unused)
{
    if (stream >= 0) close(stream);
    stream = -1;
    atomic_store(&status, IDLE);
}

void machine_reset_files(void)
{
    if (worker) dispatch_sync_f(worker, NULL, reset);
}
#endif

int kotux_files_attach(int fd)
{
    // Startup can fail before Linux runs. A retry may select another disk.
    if (kotux_running() != 0 || atomic_load(&status) != IDLE) return EBUSY;
#if TARGET_OS_VISION
    if (!worker) worker = dispatch_queue_create("Linux.Files", NULL);
#endif
    if (stream >= 0) close(stream);
    configure_socket(fd);
    stream = fd;
    return 0;
}

static void exchange(void *unused)
{
    if (!transfer_bytes(stream, &request, sizeof request, true) ||
        !transfer_bytes(stream, path, request.path_bytes, true) ||
        ((request.operation == IOS_WRITE || request.operation == IOS_RENAME) &&
         !transfer_bytes(stream, payload, request.count, true)) ||
        !transfer_bytes(stream, &reply, sizeof reply, false) ||
        reply.count > request.count ||
        ((request.operation == IOS_READ || request.operation == IOS_LIST) &&
         !transfer_bytes(stream, payload, reply.count, false))) {
        close(stream);
        stream = -1;
        reply = (struct ios_reply){.error = 5}; // Linux EIO
    }
    atomic_store(&status, DONE);
    kotux_service_notify();
}

int kotux_files_submit(struct ios_request *r, const char *name, const void *bytes)
{
    if (atomic_load(&status) != IDLE || stream < 0 ||
        r->path_bytes > sizeof path || r->count > sizeof payload) return 0;
    request = *r;
    memcpy(path, name, r->path_bytes);
    if (r->operation == IOS_WRITE || r->operation == IOS_RENAME) memcpy(payload, bytes, r->count);
    atomic_store(&status, BUSY);
#if TARGET_OS_VISION
    dispatch_async_f(worker, NULL, exchange);
#else
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), NULL, exchange);
#endif
    return 1;
}

int kotux_files_ready(void) { return atomic_load(&status) != BUSY; }

int kotux_files_collect(struct ios_reply *r, void *bytes)
{
    // Restore into a fresh process loses in-flight operations. Never replay a write.
    if (atomic_load(&status) != DONE) return 0;
    *r = reply;
    if (request.operation == IOS_READ || request.operation == IOS_LIST) memcpy(bytes, payload, reply.count);
    atomic_store(&status, IDLE);
    return 1;
}
