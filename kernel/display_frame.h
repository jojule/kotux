/* SPDX-License-Identifier: GPL-2.0-only */
// Private to the service. All rows live in guest kernel RAM. The service
// never sends row pointers to the app, only bounded spans and pixel data.
struct display_frame {
    struct kotux_display_damage damage;
    unsigned char *line[KOTUX_DISPLAY_MAX_HEIGHT];
};
