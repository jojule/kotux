// SPDX-License-Identifier: MIT
// One XRGB8888 surface. Geometry is in source pixels, independent of the
// native compositor. The last pixel of each dirty span is exclusive.
#pragma once
enum {
    KOTUX_DISPLAY_MAX_WIDTH = 1280,
    KOTUX_DISPLAY_MAX_HEIGHT = 720,
    KOTUX_DISPLAY_BYTES = KOTUX_DISPLAY_MAX_WIDTH * KOTUX_DISPLAY_MAX_HEIGHT * 4
};
struct kotux_display_size { unsigned width, height; };
// The original demo and calculator wrote 0 and 1 to this word. The kind
// travels with the pixels, including on restore and shell-initiated launches.
enum { KOTUX_DEMO, KOTUX_CALCULATOR, KOTUX_EDITOR, KOTUX_RESERVED_3, KOTUX_RESERVED_4,
       KOTUX_DESKTOP };
// Events travel back to the current interactive presenter only. Positions
// are normalized to 0...65535 so a pending resize cannot misaddress a click.
enum {
    KOTUX_FOCUS = 1, KOTUX_KEY, KOTUX_MOTION, KOTUX_DOWN, KOTUX_UP,
    KOTUX_LEAVE, KOTUX_SIZE, KOTUX_CLOSE, KOTUX_SCROLL,
    KOTUX_RIGHT_DOWN, KOTUX_RIGHT_UP, KOTUX_NEXT_WINDOW
};
// For desktop FOCUS, a is keyboard focus and b is 1 while the output
// is hidden. A visible split can lose focus. Older clients ignore b.
// Scroll follows pointer motion. a is the distance in surface pixels,
// b is 1 for up and 0 for down. Close requests may be declined by the client.
struct kotux_display_event { unsigned type, a, b; };
struct display_commit {
    unsigned fd, offset, width, height, kind, count;
    struct { unsigned x, y, w, h; } rect[16];
};
struct kotux_display_update {
    struct kotux_display_size size;
    unsigned copied_bytes, kind;
};
struct kotux_display_span { unsigned short left, right; };
struct kotux_display_damage {
    struct kotux_display_size size;
    unsigned kind;
    struct kotux_display_span row[KOTUX_DISPLAY_MAX_HEIGHT];
};

static inline int kotux_display_valid(unsigned w, unsigned h) {
    return w >= 128 && h >= 72 && w <= KOTUX_DISPLAY_MAX_WIDTH && h <= KOTUX_DISPLAY_MAX_HEIGHT;
}
