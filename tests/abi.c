// SPDX-License-Identifier: MIT
#include <kotux/Client.h>
#include <stddef.h>

_Static_assert(KOTUX_INPUT == 2 && KOTUX_TRACE_INPUT == 1 && KOTUX_ACCEPTED == 2,
               "input service mask and input trace event have independent names");

// Lock the published 1.0 prefix independently of the producer and consumer.
_Static_assert(KOTUX_ABI_VERSION == 0x10000 && MACHINE_ABI == 0x54580105u, "ABI 1.0");
_Static_assert(sizeof(struct machine) == 3702784 && offsetof(struct machine, cpu) == 128 &&
               offsetof(struct machine, initial_hostname) == 8404 &&
               offsetof(struct machine, manual_snapshots) == 8468 &&
               offsetof(struct machine, tlb) == 8576 &&
               offsetof(struct machine, interaction) == 11648 &&
               offsetof(struct machine, nearby_wanted) == 14776 &&
               offsetof(struct machine, nearby) == 14848 &&
               offsetof(struct machine, display) == 16384, "shared mapping");
_Static_assert(sizeof(struct registers) == 800 && sizeof(struct processor) == 896 &&
               offsetof(struct processor, regs) == 40 && offsetof(struct processor, offset) == 848,
               "CPU slot");
_Static_assert(sizeof(struct paths) == 2048 && sizeof(struct kotux_device) == 24, "boot");
_Static_assert(sizeof(struct ios_request) == 32 && sizeof(struct ios_reply) == 40, "files");
_Static_assert(sizeof(struct display_commit) == 280 && sizeof(struct kotux_display_damage) == 2892 &&
               KOTUX_DESKTOP == 5 && KOTUX_NEXT_WINDOW == 12, "display and input");
_Static_assert(offsetof(struct display_commit, rect) == 24 &&
               sizeof(((struct display_commit *)0)->rect[0]) == 16 &&
               sizeof(struct kotux_display_size) == 8 && sizeof(struct kotux_display_event) == 12,
               "display wire lengths");
_Static_assert(KOTUX_TERMINALS == 9 && KOTUX_CHANNELS == 18 && KOTUX_DESKTOP_LOGIN == 17,
               "channel bands");
_Static_assert(KOTUX_AUDIO == 8 && KOTUX_MEDIA == 4 && KOTUX_AUDIO_RATE == 48000 &&
               KOTUX_AUDIO_MIN_BYTES == 1920 && KOTUX_AUDIO_MAX_BYTES == 15360, "PCM");
_Static_assert(SERVICE_TAKE == 40 && FILE_CHANNEL == 44 && COMMAND == 45 && END_SESSION == 46 && CAPTURE_WAIT_MS == 47,
               "append-only operation numbers");

_Static_assert(KOTUX_FEATURE_CAPTURE_WAIT == (1ULL << 4) &&
               !(KOTUX_FEATURES & (1ULL << 5)) &&
               KOTUX_FEATURE_TLB_RANGES == (1ULL << 6) &&
               KOTUX_FEATURE_INTERACTION == (1ULL << 7) &&
               KOTUX_FEATURE_NEARBY == (1ULL << 8) &&
               KOTUX_FEATURE_RAM_PARTS == (1ULL << 9) && KOTUX_START_PARTS == 1, "independent offers");
_Static_assert(sizeof(struct kotux_nearby) == 128 && MACHINE_MAX_RAM == 1ULL << 32, "page offsets have 32 bits");
_Static_assert(sizeof(struct kotux_tlb_log) == 512 &&
               sizeof(struct kotux_interaction) == 3128 &&
               offsetof(struct kotux_interaction, samples) == 56, "control extensions");
