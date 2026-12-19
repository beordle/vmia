#include "core/guest.h"
#include "core/task/elf_format.h"

#include <stdlib.h>
#include <string.h>

// ELFCLASS64, little-endian: the one layout of every guest ABI.
static int elf_header_is_ours(const ElfHeader *header) {
    return !memcmp(header->ident, "\177ELF\2\1", 6);
}

static const char *check_dynamic(const unsigned char *bytes, size_t size,
                                 const ElfProgramHeader *segment, int *has_dependencies) {
    enum { DT_NULL = 0, DT_NEEDED = 1, DYNAMIC_ENTRY_SIZE = 16 };
    if (segment->offset > size || segment->filesz > size - segment->offset ||
        segment->filesz % DYNAMIC_ENTRY_SIZE)
        return "invalid PT_DYNAMIC extent";
    for (uint64_t offset = 0; offset < segment->filesz; offset += DYNAMIC_ENTRY_SIZE) {
        uint64_t tag;
        memcpy(&tag, bytes + segment->offset + offset, sizeof(tag));
        if (tag == DT_NULL) return NULL;
        if (tag == DT_NEEDED) *has_dependencies = 1;
    }
    return "unterminated PT_DYNAMIC";
}

static const char *plan_segments(const unsigned char *bytes, size_t size,
                                 const ElfHeader *header, ElfImage *image, int library) {
    uint64_t table_size = (uint64_t)header->phnum * sizeof(ElfProgramHeader);
    int found_phdr = 0;
    int has_dependencies = 0;
    for (size_t index = 0; index < header->phnum; ++index) {
        ElfProgramHeader segment;
        memcpy(&segment, bytes + header->phoff + index * sizeof(segment), sizeof(segment));
        // A library's PT_INTERP says nothing about loading it, as on Linux: glibc's libc.so.6 has
        // one, to run as a program.
        if (segment.type == PT_INTERP && !library) {
            if (image->interpreter || segment.filesz < 2 || segment.filesz > 4096 ||
                segment.offset > size || segment.filesz > size - segment.offset)
                return "invalid PT_INTERP extent";
            const unsigned char *path = bytes + segment.offset;
            if (path[0] != '/' || path[segment.filesz - 1] || memchr(path, 0, segment.filesz - 1))
                return "invalid PT_INTERP path";
            image->interpreter = malloc((size_t)segment.filesz);
            if (!image->interpreter) return "cannot allocate PT_INTERP path";
            memcpy(image->interpreter, path, (size_t)segment.filesz);
        }
        if (segment.type == PT_DYNAMIC) {
            const char *error = check_dynamic(bytes, size, &segment, &has_dependencies);
            if (error) return error;
        }
        if (segment.type == PT_GNU_STACK && (segment.flags & GUEST_EXEC))
            return "an executable stack is not supported";
        if (segment.type != PT_LOAD) continue;
        if (segment.filesz > segment.memsz || segment.offset > size ||
            segment.filesz > size - segment.offset || segment.memsz > UINT64_MAX - segment.vaddr)
            return "invalid PT_LOAD extent";
        if (segment.align > 1 && ((segment.align & (segment.align - 1)) ||
            ((segment.vaddr ^ segment.offset) & (segment.align - 1))))
            return "invalid PT_LOAD alignment";
        if (!segment.memsz) continue;
        if (segment.align > image->load_alignment) image->load_alignment = segment.align;

        unsigned permissions = segment.flags & (GUEST_READ | GUEST_WRITE | GUEST_EXEC);
        if (permissions & GUEST_EXEC) {
            if (permissions & GUEST_WRITE) return "executable PT_LOAD must be non-writable";
            // As for mmap(PROT_EXEC), the execution engine needs readable backing.
            permissions |= GUEST_READ;
        }
        size_t slot = image->region_count++;
        image->regions[slot] = (GuestRegion){.start = {segment.vaddr}, .size = segment.memsz, .permissions = permissions};
        image->file_segments[slot] = (struct ElfFileSegment){segment.offset, segment.filesz};

        if ((permissions & GUEST_READ) && header->phoff >= segment.offset) {
            uint64_t displacement = header->phoff - segment.offset;
            if (displacement <= segment.filesz && table_size <= segment.filesz - displacement) {
                image->phdr.value = segment.vaddr + displacement;
                found_phdr = 1;
            }
        }
    }
    // A program whose program headers no PT_LOAD maps, or whose entry is not in its executable
    // bytes, runs as on Linux (load_elf_binary): AT_PHDR is then the load bias (image->phdr stays
    // 0), and a bad entry faults when it runs, not at execve. A library's headers are what the
    // loader reads them from.
    if (library && !found_phdr) return "ELF program headers are outside readable PT_LOAD segments";
    if (!library && has_dependencies && !image->interpreter)
        return "ELF dependencies without an interpreter are not supported";
    return NULL;
}

void elf_plan_destroy(ElfImage *image) {
    free(image->regions);
    free(image->file_segments);
    free(image->interpreter);
    *image = (ElfImage){0};
}

static const char *plan_image(const unsigned char *bytes, size_t size, GuestMachine machine,
                              ElfImage *image, int library, int fixed_allowed) {
    *image = (ElfImage){0};
    ElfHeader header;
    if (size < sizeof(header)) return "truncated ELF header";
    memcpy(&header, bytes, sizeof(header));
    // What Linux's load_elf_binary checks of the header: the magic, the class and byte order this
    // ABI has, the type and the machine. e_version, EI_VERSION and e_ehsize are not read by Linux,
    // and a program that leaves them 0 runs. One more: an AArch64 entry that is not a whole
    // instruction, which Linux lets fault at the first fetch, is refused here, before the
    // translator would have to decode it.
    if (!elf_header_is_ours(&header) || header.machine != machine ||
        (header.type != ELF_DYN && !(fixed_allowed && header.type == ELF_EXEC)) ||
        (machine == GUEST_AARCH64 && (header.entry & 3)))
        return machine == GUEST_AARCH64 ? "expected a little-endian AArch64 PIE"
                                        : "expected a little-endian x86-64 PIE";
    if (header.phentsize != sizeof(ElfProgramHeader) || !header.phnum ||
        header.phnum == UINT16_MAX || header.phoff > size ||
        header.phnum > (size - header.phoff) / sizeof(ElfProgramHeader))
        return "invalid ELF program header table";

    image->fixed = header.type == ELF_EXEC;
    image->entry.value = header.entry;
    image->phnum = header.phnum;
    image->phentsize = header.phentsize;
    image->regions = calloc(header.phnum, sizeof(*image->regions));
    image->file_segments = calloc(header.phnum, sizeof(*image->file_segments));
    const char *error = "cannot allocate ELF load plan";
    if (image->regions && image->file_segments)
        error = plan_segments(bytes, size, &header, image, library);
    if (error) elf_plan_destroy(image);
    return error;
}

int elf_machine(const unsigned char *bytes, size_t size, GuestMachine *machine) {
    ElfHeader header;
    if (size < sizeof(header)) return -1;
    memcpy(&header, bytes, sizeof(header));
    if (!elf_header_is_ours(&header)) return -1;
    if (header.machine != GUEST_X86_64 && header.machine != GUEST_AARCH64) return -1;
    *machine = (GuestMachine)header.machine;
    return 0;
}

const char *elf_plan(const unsigned char *bytes, size_t size, GuestMachine machine, ElfImage *image) {
    return plan_image(bytes, size, machine, image, 0, 0);
}

const char *elf_plan_executable(const unsigned char *bytes, size_t size, GuestMachine machine, ElfImage *image) {
    return plan_image(bytes, size, machine, image, 0, 1);
}

const char *elf_plan_library(const unsigned char *bytes, size_t size, GuestMachine machine, ElfImage *image) {
    return plan_image(bytes, size, machine, image, 1, 0);
}
