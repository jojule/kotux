// SPDX-License-Identifier: GPL-2.0-only
// The disk in the cut of a save. Included by checkpoint.c, and by tests/repair.c.

// If the guest has not written to its disk since the last cut, the image of
// that cut has the same contents. Clone it and leave the live disk alone,
// unless a save has failed since. That image could be the reason.
static int clone_disk(const char *file, bool *live) {
    bool same = store.last && !store.failed;
    for (unsigned i = 0; i < BLOCKS && same; ++i) same = !store.frozen[i];
    store.unwritten = same;
    // A round of the repair has prepared a new live disk and a new image. Each has a block
    // map of its own, so nobody waits for a copy of one after this. A flush of the old file
    // must not run now, or the exchange waits for it.
    bool repaired = false;
    if (!pthread_mutex_trylock(&flushes.file)) {
        repaired = use_copy(same);
        if (repaired) disk_state = 0;
        pthread_mutex_unlock(&flushes.file);
    }
    // The exchange could neither be finished nor undone. Now the name of the live disk stands for
    // another file than the one that Linux uses. So publish nothing from here on, not even this save.
    if (store.disk_error) return fail(store.disk_error);
#ifdef KOTUX_TESTING
    if (same && getenv("KOTUX_AUDIT")) {
        if (disk_hash(kotux_disk_fd, store.last, true)) return -1;
        fprintf(stderr, "audit unchanged disk%s\n", repaired ? " after a repair" : "");
    }
#endif
    *live = !same || (repaired ? use_image(file) : clone_slot(store.slot, "ext4", file, store.disk_bytes));
#ifdef KOTUX_TESTING
    if (repaired && getenv("KOTUX_AUDIT")) {
        int fd = open(file, O_RDONLY);
        if (*live || disk_hash(fd, store.last, true)) return -1;
        close(fd);
        fprintf(stderr, "audit repaired image\n");
    }
#endif
    return *live ? clone_fd(kotux_disk_fd, file) : 0;
}
