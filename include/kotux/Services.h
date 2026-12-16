// SPDX-License-Identifier: MIT
// Native ARM64 little-endian wire layout, shared with arch/ish. No host
// types, pointers, descriptors or implicit payload references in this file.
#pragma once
#define KOTUX_OFFER 0x545853560001ULL
#define KOTUX_ACCEPT 0x545841430001ULL
#define KOTUX_SERVICE_VERSION 1
#define KOTUX_GPU 1U
#define KOTUX_INPUT 2U
#define KOTUX_MEDIA 4U
#define KOTUX_AUDIO 8U
#define KOTUX_SERVICES (KOTUX_GPU | KOTUX_INPUT | KOTUX_MEDIA | KOTUX_AUDIO)
// ALSA only. One interleaved signed 16-bit stereo period per request.
// Playback sends bytes, capture requests bytes. Stop carries no data.
#define KOTUX_AUDIO_PLAY 1U
#define KOTUX_AUDIO_RECORD 2U
#define KOTUX_AUDIO_STOP 3U
#define KOTUX_AUDIO_RATE 48000U
#define KOTUX_AUDIO_MIN_BYTES 1920U
#define KOTUX_AUDIO_MAX_BYTES 15360U
#define KOTUX_SERVICE_BYTES 16384
#define KOTUX_SERVICE_SLOTS 12

// IDs belong to a single backend incarnation. Requests are immutable
// until consumed. Replies return the same epoch and sequence exactly once.
struct kotux_service {
    unsigned long long epoch, id, resource;
    unsigned version, kind, op, size, capacity, reserved;
    unsigned char data[KOTUX_SERVICE_BYTES];
};
_Static_assert(sizeof(struct kotux_service) == 48 + KOTUX_SERVICE_BYTES, "service ABI");
struct kotux_service_token { unsigned long long epoch, id; };
struct kotux_guest_request {
    unsigned version, op, offset, length, capacity, reserved;
    unsigned long long resource;
};
_Static_assert(sizeof(struct kotux_guest_request) == 32, "guest ABI");
