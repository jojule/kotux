// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>
// The distance from the image that the OS loaded to the mapping that the
// kernel runs in. Zero if there is only the first.
extern intptr_t kotux_image_offset;
// Why not, as a list of the addresses tried, the failed step and its error.
extern char kotux_image_note[160];
// Returns the address at which to enter a function of this image.
void *machine_image(void *function);
