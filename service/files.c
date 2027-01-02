// SPDX-License-Identifier: GPL-2.0-only
// The guest serializes requests. Only this worker can block on the app or
// iCloud. Guest CPUs sleep in a Linux wait queue, including during a save.
#define __STDC_WANT_LIB_EXT1__ 1
#include "Protocol.h"
#include "Safe.h"
#include "checkpoint.h"
#include <dispatch/dispatch.h>
#include <stdatomic.h>

extern void kotux_service_notify(void);
static int stream = -1;
// Protected files. Only an attachment before the start sets them.
static unsigned safe_roots;
static uint64_t safe_policy[2];
unsigned kotux_safe_roots(void) { return safe_roots; }
void kotux_safe_policy(uint64_t policy[2]) { memcpy(policy, safe_policy, sizeof safe_policy); }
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
    safe_roots = 0;
    atomic_store(&status, IDLE);
}

void machine_reset_files(void)
{
    if (worker) dispatch_sync_f(worker, NULL, reset);
}
#endif

int kotux_files_attach(int fd, uint64_t protocol, uint64_t roots, const uint64_t policy[2])
{
    if (protocol && protocol != KOTUX_SAFE_V3) return EPROTONOSUPPORT;
    if (protocol ? !roots || roots > KOTUX_SAFE_ROOTS || !(policy[0] | policy[1])
                 : roots || policy[0] || policy[1]) return EINVAL;
    // Startup can fail before Linux runs. A retry may select another disk.
    if (kotux_running() != 0 || atomic_load(&status) != IDLE) return EBUSY;
#if TARGET_OS_VISION
    if (!worker) worker = dispatch_queue_create("Linux.Files", NULL);
#endif
    if (stream >= 0) close(stream);
    configure_socket(fd);
    stream = fd;
    safe_roots = (unsigned)roots;
    memcpy(safe_policy, policy, sizeof safe_policy);
    return 0;
}

static bool sends_payload(unsigned op)
{
    return op == IOS_WRITE || op == IOS_RENAME || op == KOTUX_SAFE_LINK || op == KOTUX_SAFE_NODE;
}
static bool returns_payload(unsigned op)
{
    return op == IOS_READ || op == IOS_LIST || op == KOTUX_SAFE_HELLO;
}

static void exchange(void *unused)
{
    if (!transfer_bytes(stream, &request, sizeof request, true) ||
        !transfer_bytes(stream, path, request.path_bytes, true) ||
        (sends_payload(request.operation) &&
         !transfer_bytes(stream, payload, request.count, true)) ||
        !transfer_bytes(stream, &reply, sizeof reply, false) ||
        reply.count > request.count ||
        (returns_payload(request.operation) &&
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
    // An ordinary host must never see a request for a protected file.
    if ((r->flags & KOTUX_SAFE_REQUEST) && !safe_roots) return 0;
    request = *r;
    memcpy(path, name, r->path_bytes);
    if (sends_payload(r->operation)) memcpy(payload, bytes, r->count);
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
    if (returns_payload(request.operation)) memcpy(bytes, payload, reply.count);
    if (request.flags & KOTUX_SAFE_REQUEST) memset_s(payload, sizeof payload, 0, request.count);
    atomic_store(&status, IDLE);
    return 1;
}
