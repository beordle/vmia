// The ELF loader's reading of a program (core/task/elf.c, core/task/image.c): what a guest runs
// is any file it has, made by anyone, and a restored or shared root holds programs too. The ELF
// header, the program headers, PT_INTERP's path, PT_DYNAMIC's entries (DT_NEEDED), PT_GNU_STACK,
// and the layout image.c makes of the PT_LOAD segments; and the "#!" line of a script
// (kernel_exec_shebang). An ELF file has no notes the loader reads: PT_NOTE is passed over.
//
// The input is the file. Each plan (a program, a fixed-address program, a library, for x86-64 and
// AArch64) that the loader accepts is laid out as a loader copies it (kernel_image_copy) into a
// guest memory of exactly its span, whose bytes lie in a buffer of that size: a write outside the
// span is a sanitizer's report. Checked besides: what the plan says lies inside the file.

#include "fuzz.h"
#include "core/guest.h"
#include "core/fd/sys_file.h"
#include "core/task/image.h"
#include "core/task/sys_exec.h"

#include <string.h>

enum { LAYOUT_MAX = 16u << 20 }; // the spans laid out; a larger one is only planned

static void check_plan(const uint8_t *data, size_t size, const ElfImage *image, uint64_t page) {
    for (size_t i = 0; i < image->region_count; ++i) {
        const struct ElfFileSegment *segment = &image->file_segments[i];
        FUZZ_ASSERT(segment->offset <= size && segment->size <= size - segment->offset);
        FUZZ_ASSERT(segment->size <= image->regions[i].size);
        KernelImageSegment laid;
        kernel_image_segment(image, i, page, &laid);
        FUZZ_ASSERT(laid.offset <= size && laid.bytes <= size - laid.offset);
    }
    if (image->interpreter) {
        size_t length = strlen(image->interpreter);
        FUZZ_ASSERT(length > 0 && length < 4096 && image->interpreter[0] == '/');
    }
    uint64_t low, high;
    if (kernel_image_span(image, page, &low, &high)) return;
    FUZZ_ASSERT(low <= high && !(low & (page - 1)) && !(high & (page - 1)));
    if (high - low > LAYOUT_MAX) return;
    // The image laid out at its own addresses, in a buffer of exactly its span.
    size_t span = (size_t)(high - low);
    unsigned char *backing = calloc(1, span ? span : 1);
    if (!backing) return;
    GuestMemory memory = {.page_size = page, .fixed_backing = backing, .fixed_start = low, .fixed_end = high};
    KernelFileBytes bytes = {.data = data, .size = size};
    KernelImageFile file = {.bytes = &bytes};
    kernel_image_copy(&memory, low, &file, image);
    free(backing);
}

static void plan(const uint8_t *data, size_t size, GuestMachine machine, int kind) {
    ElfImage image;
    const char *error = kind == 0   ? elf_plan(data, size, machine, &image)
                        : kind == 1 ? elf_plan_executable(data, size, machine, &image)
                                    : elf_plan_library(data, size, machine, &image);
    if (error) {
        FUZZ_ASSERT(!image.regions && !image.interpreter && !image.file_segments);
        return;
    }
    check_plan(data, size, &image, machine == GUEST_AARCH64 ? 16384 : 4096);
    if (machine == GUEST_AARCH64) check_plan(data, size, &image, 4096);
    elf_plan_destroy(&image);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    GuestMachine machine;
    if (!elf_machine(data, size, &machine))
        FUZZ_ASSERT(machine == GUEST_X86_64 || machine == GUEST_AARCH64 || machine == GUEST_I386 ||
                    machine == GUEST_AARCH32);
    for (int kind = 0; kind < 3; ++kind) {
        plan(data, size, GUEST_X86_64, kind);
        plan(data, size, GUEST_AARCH64, kind);
        plan(data, size, GUEST_I386, kind);
        plan(data, size, GUEST_AARCH32, kind);
    }
    char interpreter[256], argument[256];
    int has_argument = 0;
    if (kernel_exec_shebang((const char *)data, size, interpreter, argument, &has_argument)) {
        FUZZ_ASSERT(memchr(interpreter, 0, sizeof(interpreter)) && interpreter[0]);
        if (has_argument) FUZZ_ASSERT(memchr(argument, 0, sizeof(argument)));
    }
    return 0;
}
