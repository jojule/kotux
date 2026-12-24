// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <dlfcn.h>
// RTLD_NEXT starts at the image that contains the caller. The loader doesn't
// know the second mapping that the kernel runs in, so ask the system library.
static inline void *next_symbol(const char *name) {
    return dlsym(dlopen("/usr/lib/libSystem.B.dylib", RTLD_LAZY | RTLD_NOLOAD), name);
}
