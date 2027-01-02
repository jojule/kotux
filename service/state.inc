// SPDX-License-Identifier: GPL-2.0-only
#include <compression.h>

// Keep the generation at the same offset for readers of the slot prefix.
// Only the local state file changes. The record in memory and in backups
// still has the original layout. One HMAC covers the header and payload.
struct compressed_state {
    uint64_t format, generation, bytes;
    unsigned char payload[];
};

// Match the app's limit on authenticated state files, including their tag.
#define STATE_LIMIT (64ULL * 1024 * 1024 - sizeof(Digest))

static int write_state(const char *file, struct record *r) {
#ifdef KOTUX_TESTING
    if (getenv("KOTUX_RAW_STATE")) return write_file(file, r, r->bytes, true);
#endif
    // Bound the output by the cost of writing the original. Memory pressure
    // or an incompressible record must not prevent a save.
    if (r->bytes <= STATE_LIMIT) {
        struct compressed_state *s = malloc(r->bytes);
        if (!store.encoder) store.encoder = malloc(compression_encode_scratch_buffer_size(COMPRESSION_LZ4));
        if (s && store.encoder) {
            size_t n = compression_encode_buffer(s->payload, r->bytes - sizeof *s - 1,
                (const unsigned char *)r, r->bytes, store.encoder, COMPRESSION_LZ4);
            if (n) {
                s->format = COMPRESSED_FORMAT;
                s->generation = r->generation;
                s->bytes = r->bytes;
                int rc = write_file(file, s, sizeof *s + n, true);
                free(s);
                return rc;
            }
        }
        free(s);
    }
    return write_file(file, r, r->bytes, true);
}

// Called only after read_file verified the tag. Never use dimensions from
// the payload until read_record has also checked the normal record invariants.
static int expand_state(struct record **record, size_t *size) {
    const struct compressed_state *s = (const void *)*record;
    if (s->bytes < sizeof(struct record) || s->bytes > STATE_LIMIT || s->bytes <= *size)
        return fail(EBADMSG);
    // The buffer API can return the destination capacity for truncated output.
    // One extra byte distinguishes that case from an exact fit.
    struct record *r = malloc(s->bytes + 1);
    if (!r) return -1;
    size_t n = compression_decode_buffer((unsigned char *)r, s->bytes + 1,
        s->payload, *size - sizeof *s, NULL, COMPRESSION_LZ4);
    if (n != s->bytes || r->format != RECORD_FORMAT || r->generation != s->generation) {
        free(r);
        return fail(EBADMSG);
    }
    free(*record);
    *record = r;
    *size = n;
    return 0;
}
