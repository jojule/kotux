// SPDX-License-Identifier: GPL-2.0-only
// Exercise the codec separately from file authentication and marker publication.
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <compression.h>

#define RECORD_FORMAT 8
#define COMPRESSED_FORMAT 9
typedef unsigned char Digest[32];
struct record {
    uint64_t format, generation, base, extent, ram, bytes;
    unsigned char data[65536];
};
static struct { void *encoder; } store;
static void *saved;
static size_t count;
static bool io_error, low_memory;
static int fail(int error) { errno = error; return -1; }
static void *allocate(size_t n) { return low_memory ? NULL : malloc(n); }

static int write_file(const char *path, void *data, size_t n, bool sign) {
    assert(!strcmp(path, "slot") && sign && !saved);
    saved = malloc(n);
    memcpy(saved, data, n);
    count = n;
    return io_error ? fail(EIO) : 0;
}

#define malloc allocate
#include "state.inc"
#undef malloc

static void invalid(struct compressed_state *s, size_t n) {
    struct record *body = (void *)s;
    size_t size = n;
    assert(expand_state(&body, &size) == -1 && errno == EBADMSG);
    assert(body == (void *)s && size == n);
}

static struct record raw;

static void expect_raw(void) {
    assert(!write_state("slot", &raw));
    assert(count == sizeof raw && !memcmp(saved, &raw, count));
    free(saved);
    saved = NULL;
}

int main(void) {
    raw.format = RECORD_FORMAT;
    raw.generation = 17;
    raw.bytes = sizeof raw;
    low_memory = true;
    expect_raw();
    low_memory = false;
    assert(!write_state("slot", &raw));
    struct compressed_state *s = saved;
    assert(count < sizeof raw && s->format == COMPRESSED_FORMAT);
    assert(s->bytes == sizeof raw && s->generation == 17);
    invalid(s, count - 10);
    s->generation++;
    invalid(s, count);
    s->generation--;
    s->bytes = STATE_LIMIT + 1;
    invalid(s, count);
    s->bytes = count;
    invalid(s, count);
    s->bytes = sizeof raw + 1;
    invalid(s, count);
    s->bytes = sizeof raw;
    struct record *body = saved;
    assert(!expand_state(&body, &count));
    assert(count == sizeof raw && !memcmp(body, &raw, count));
    free(body);
    saved = NULL;

    // The decoder must not accept a prefix of a record with a longer tail.
    unsigned char longer[sizeof raw + 8] = {0};
    memcpy(longer, &raw, sizeof raw);
    s = malloc(sizeof raw);
    s->format = COMPRESSED_FORMAT;
    s->bytes = sizeof raw;
    s->generation = raw.generation;
    size_t n = compression_encode_buffer(s->payload, sizeof raw - sizeof *s,
        longer, sizeof longer, NULL, COMPRESSION_LZ4);
    assert(n);
    invalid(s, sizeof *s + n);
    free(s);

    // A nested envelope is invalid, even if its length and generation agree.
    raw.format = COMPRESSED_FORMAT;
    assert(!write_state("slot", &raw));
    invalid(saved, count);
    free(saved);
    saved = NULL;
    raw.format = RECORD_FORMAT;
    io_error = true;
    assert(write_state("slot", &raw) == -1 && errno == EIO);
    assert(count < sizeof raw);
    free(saved);
    saved = NULL;
    io_error = false;
    arc4random_buf(raw.data, sizeof raw.data);
    expect_raw();
    free(store.encoder);
    puts("PASS LZ4 state round trip, bounded decode, raw fallback and write failure");
}
