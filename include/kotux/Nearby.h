// SPDX-License-Identifier: MIT
// An answer to TRANSLATE or IDENTIFY can also tell about the pages around the
// one that was asked for: the KOTUX_NEARBY pages of the aligned group that it
// belongs to, one 32-bit word for each. Zero means nothing, so ask. Otherwise
// the upper 20 bits are the offset of the page in guest RAM, the lowest three
// its permissions (READ_PAGE, WRITE_PAGE, EXEC_PAGE), and the two bits from
// KOTUX_NEARBY_KIND on what IDENTIFY would answer now, or zero.
#pragma once
#define KOTUX_NEARBY 32
#define KOTUX_NEARBY_KIND 8
