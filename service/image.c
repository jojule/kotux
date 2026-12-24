// SPDX-License-Identifier: GPL-2.0-only
// Run the kernel at the same address in every process.
//
// Guest RAM is full of pointers into the kernel image: functions, return
// addresses on kernel stacks and static objects. The OS loads the image at a
// random address, so all of them are wrong in the next process. Nothing in RAM
// tells such a pointer from a number in the same range, for example a time in
// nanoseconds, and changing a number can crash the restored guest.
//
// Map the image a second time at a fixed address, make its own pointers refer
// to that mapping and enter the kernel there. A restored guest then finds
// everything where it was.
#include "image.h"

intptr_t kotux_image_offset;
char kotux_image_note[160];

#if TARGET_OS_VISION
// The framework lives in the host app, which keeps calling it by its first
// address. Restores correct the pointers there.
void *machine_image(void *function) { return function; }
#else
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <mach-o/fixup-chains.h>
#include <mach-o/ldsyms.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SEGMENTS 8

// Always tried in this order, so every process on a device gets the same one.
// The first is far above everything else, as on a Mac and in the Simulator. The
// second and third are for processes that end at 512 and at 63 GiB. The last one
// is near the end of any other address space and keeps the free part below it in
// one piece for guest RAM. An iPad Pro M4 uses that one. A process ends at 454
// GiB there, and guest RAM starts at 448 GiB.
static const uintptr_t places[] = {0x200000000000, 0x7400000000, 0xFB0000000, 0};
#define BELOW_END (256ull << 20)

static struct {
    const struct segment_command_64 *segment[SEGMENTS], *linkedit;
    const struct linkedit_data_command *fixups;
    unsigned count;
    uintptr_t base, link, size; // where it is, where it was linked, up to __LINKEDIT
    uintptr_t *pointers;        // offsets of everything that the loader has set
    size_t used, room;
} image;

static bool find_segments(void) {
    const struct mach_header_64 *header = &_mh_execute_header;
    const struct load_command *cmd = (const void *)(header + 1);
    image.base = (uintptr_t)header;
    for (uint32_t i = 0; i < header->ncmds; i++) {
        const struct segment_command_64 *seg = (const void *)cmd;
        if (cmd->cmd == LC_DYLD_CHAINED_FIXUPS) image.fixups = (const void *)cmd;
        if (cmd->cmd == LC_SEGMENT_64) {
            if (image.count == SEGMENTS) return false;
            image.segment[image.count++] = seg;
            if (!strcmp(seg->segname, SEG_TEXT)) image.link = seg->vmaddr;
            if (!strcmp(seg->segname, SEG_LINKEDIT)) image.linkedit = seg;
        }
        cmd = (const void *)((const char *)cmd + cmd->cmdsize);
    }
    if (!image.link || !image.linkedit || !image.fixups) return false;
    image.size = image.linkedit->vmaddr - image.link;
    return true;
}

static bool in_image(const struct segment_command_64 *seg) {
    return seg != image.linkedit && seg->vmaddr >= image.link && seg->vmsize;
}

// Swift and Objective-C find their own objects by address.
static bool for_runtime(const struct segment_command_64 *seg, uintptr_t address) {
    const struct section_64 *section = (const void *)(seg + 1);
    for (uint32_t i = 0; i < seg->nsects; i++, section++)
        if (address - section->addr < section->size)
            return !strncmp(section->sectname, "__objc", 6) || !strncmp(section->sectname, "__swift", 7);
    return false;
}

static bool add_pointer(uintptr_t offset) {
    if (image.used == image.room) {
        size_t room = image.room ? image.room * 2 : 32768;
        uintptr_t *more = realloc(image.pointers, room * sizeof *more);
        if (!more) return false;
        image.pointers = more;
        image.room = room;
    }
    image.pointers[image.used++] = offset;
    return true;
}

// The linker's list of pointers is a chain through the pointers themselves.
// The loader has overwritten it in memory, so follow it in the file. Take the
// bound ones as well: a weak symbol can resolve to this image.
static bool find_pointers(void) {
    char path[PATH_MAX];
    uint32_t length = sizeof path;
    if (_NSGetExecutablePath(path, &length)) return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const char *linkedit = (const char *)image.base + (image.linkedit->vmaddr - image.link) - image.linkedit->fileoff;
    const struct dyld_chained_fixups_header *header = (const void *)(linkedit + image.fixups->dataoff);
    const struct dyld_chained_starts_in_image *starts = (const void *)((const char *)header + header->starts_offset);
    char *page = NULL;
    bool ok = false;
    if (header->fixups_version || starts->seg_count > image.count) goto done;
    for (uint32_t s = 0; s < starts->seg_count; s++) {
        if (!starts->seg_info_offset[s]) continue;
        const struct dyld_chained_starts_in_segment *in = (const void *)((const char *)starts + starts->seg_info_offset[s]);
        const struct segment_command_64 *seg = image.segment[s];
        if (in->pointer_format != DYLD_CHAINED_PTR_64 && in->pointer_format != DYLD_CHAINED_PTR_64_OFFSET) goto done;
        char *bigger = realloc(page, in->page_size);
        if (!bigger) goto done;
        page = bigger;
        for (uint32_t p = 0; p < in->page_count; p++) {
            size_t at = in->page_start[p], start = (size_t)p * in->page_size;
            if (at == DYLD_CHAINED_PTR_START_NONE) continue;
            size_t size = seg->filesize - start < in->page_size ? seg->filesize - start : in->page_size;
            if (start >= seg->filesize || pread(fd, page, size, seg->fileoff + start) != (ssize_t)size) goto done;
            for (;;) {
                struct dyld_chained_ptr_64_rebase link;
                if (at + sizeof link > size) goto done;
                memcpy(&link, page + at, sizeof link);
                const uintptr_t address = seg->vmaddr + start + at;
                if (!for_runtime(seg, address) && !add_pointer(address - image.link)) goto done;
                if (!link.next) break;
                at += link.next * 4;
            }
        }
    }
    ok = true;
done:
    free(page);
    close(fd);
    return ok;
}

static uintptr_t end_of_space(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) || count < TASK_VM_INFO_REV2_COUNT) return 0;
    return (uintptr_t)info.max_address;
}

// Keep the reason in the kernel log. Only a device shows some of them.
static bool failed(uintptr_t target, const char *step, const char *segment, int error) {
    const size_t used = strlen(kotux_image_note);
    snprintf(kotux_image_note + used, sizeof kotux_image_note - used, ", %#lx %s%s %d", target, step, segment, error);
    return false;
}

// The OS can accept a second mapping of code and still take away the right to
// run it. Only the mapping itself tells.
static bool allows(uintptr_t at, size_t size, vm_prot_t wanted) {
    const uintptr_t end = at + size;
    while (at < end) {
        vm_address_t start = at;
        vm_size_t length = 0;
        natural_t depth = 0;
        struct vm_region_submap_info_64 info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (vm_region_recurse_64(mach_task_self(), &start, &length, &depth, (vm_region_recurse_info_t)&info, &count) ||
            start > at || (info.protection & wanted) != wanted) return false;
        at = start + length;
    }
    return true;
}

static bool map_again(uintptr_t target) {
    const mach_port_t self = mach_task_self();
    vm_address_t all = target;
    int error = vm_allocate(self, &all, image.size, VM_FLAGS_FIXED);
    if (error) return failed(target, "reserve", "", error);
    for (unsigned i = 0; i < image.count; i++) {
        const struct segment_command_64 *seg = image.segment[i];
        if (!in_image(seg)) continue;
        const uintptr_t from = image.base + (seg->vmaddr - image.link);
        vm_address_t to = target + (seg->vmaddr - image.link);
        // Newer devices protect constant data in hardware. The OS then refuses
        // to make a second mapping of it writable. A copy does just as well.
        if (seg->flags & SG_READ_ONLY) {
            memcpy((void *)to, (const void *)from, seg->vmsize);
            continue;
        }
        vm_prot_t now, most;
        error = vm_remap(self, &to, seg->vmsize, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, self,
                         from, FALSE, &now, &most, VM_INHERIT_NONE);
        if (error || !allows(to, seg->vmsize, seg->initprot)) {
            vm_deallocate(self, target, image.size);
            return failed(target, error ? "map " : "use ", seg->segname, error);
        }
    }
    return true;
}

void *machine_image(void *function) {
    uintptr_t place = 0;
    if (!find_segments()) failed(0, "segments", "", 0);
    else if (!find_pointers()) failed(0, "pointers", "", errno);
    else for (unsigned i = 0; i < sizeof places / sizeof *places && !place; i++) {
        const uintptr_t end = places[i] ? 0 : end_of_space(), target = places[i] ? places[i] : end - BELOW_END;
        if ((places[i] || end > BELOW_END) && map_again(target)) place = target;
    }
    if (place) {
        *kotux_image_note = 0;
        const intptr_t offset = place - image.base;
        // Both mappings show the same memory, and both addresses stay valid.
        // Pointers to other libraries stay as they are.
        for (size_t i = 0; i < image.used; i++) {
            uintptr_t *pointer = (uintptr_t *)(place + image.pointers[i]);
            if (*pointer - image.base < image.size) *pointer += offset;
        }
        for (unsigned i = 0; i < image.count; i++) {
            const struct segment_command_64 *seg = image.segment[i];
            if (in_image(seg) && seg->flags & SG_READ_ONLY)
                vm_protect(mach_task_self(), place + (seg->vmaddr - image.link), seg->vmsize, FALSE, VM_PROT_READ);
        }
        kotux_image_offset = offset;
    }
    free(image.pointers);
    image.pointers = NULL;
    return (char *)function + kotux_image_offset;
}
#endif
