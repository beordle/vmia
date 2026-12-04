#include "guest.h"
#include "elf_format.h"
#include "errno_map.h"

#include <stdlib.h>
#include <string.h>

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
    int found_entry = 0;
    size_t entry_size = header->machine == GUEST_AARCH64 ? 4 : 1;
    int has_dependencies = 0;
    for (size_t index = 0; index < header->phnum; ++index) {
        ElfProgramHeader segment;
        memcpy(&segment, bytes + header->phoff + index * sizeof(segment), sizeof(segment));
        if (segment.type == PT_INTERP) {
            if (library) return "unexpected interpreter in shared library";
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

        unsigned permissions = segment.flags & (GUEST_READ | GUEST_WRITE | GUEST_EXEC);
        if ((permissions & GUEST_EXEC) && permissions != (GUEST_READ | GUEST_EXEC))
            return "executable PT_LOAD must be readable and non-writable";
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
        if ((permissions & GUEST_EXEC) && header->entry >= segment.vaddr) {
            uint64_t displacement = header->entry - segment.vaddr;
            if (displacement <= segment.filesz && segment.filesz - displacement >= entry_size)
                found_entry = 1;
        }
    }
    if (!found_phdr) return "ELF program headers are outside readable PT_LOAD segments";
    if (!library && !found_entry) return "ELF entry is outside file-backed executable bytes";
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
    if (memcmp(header.ident, "\177ELF\2\1\1", 7) || header.version != 1 ||
        header.machine != machine || (header.type != ELF_DYN && !(fixed_allowed && header.type == ELF_EXEC)) ||
        header.ehsize != sizeof(header) || (machine == GUEST_AARCH64 && (header.entry & 3)))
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

const char *elf_plan(const unsigned char *bytes, size_t size, GuestMachine machine, ElfImage *image) {
    return plan_image(bytes, size, machine, image, 0, 0);
}

const char *elf_plan_executable(const unsigned char *bytes, size_t size, GuestMachine machine, ElfImage *image) {
    return plan_image(bytes, size, machine, image, 0, 1);
}

const char *elf_plan_library(const unsigned char *bytes, size_t size, GuestMachine machine, ElfImage *image) {
    return plan_image(bytes, size, machine, image, 1, 0);
}


int guest_exec_script(char line[GUEST_SCRIPT_HEADER], size_t size, char **interpreter, char **option) {
    if (size < 3 || size >= GUEST_SCRIPT_HEADER || memcmp(line, "#!", 2)) return -LINUX_ENOEXEC;
    char *end = memchr(line, '\n', size);
    if (!end && size == GUEST_SCRIPT_HEADER - 1) return -LINUX_ENOEXEC;
    if (!end) end = line + size;
    while (end > line + 2 && (end[-1] == ' ' || end[-1] == '\t')) --end;
    *end = 0;
    char *start = line + 2;
    while (*start == ' ' || *start == '\t') ++start;
    if (*start != '/') return -LINUX_ENOEXEC;
    *interpreter = start;
    start += strcspn(start, " \t");
    if (*start) {
        *start++ = 0;
        while (*start == ' ' || *start == '\t') ++start;
    }
    *option = *start ? start : NULL;
    return 0;
}
