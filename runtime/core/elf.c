#include "guest.h"
#include "elf_format.h"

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
        image->regions[slot] = (GuestRegion){{segment.vaddr}, segment.memsz, permissions};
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

uint64_t *elf_function_addresses(const unsigned char *bytes, size_t size, uint64_t bias, size_t *count) {
    *count = 0;
    ElfHeader header;
    if (size < sizeof(header)) return NULL;
    memcpy(&header, bytes, sizeof(header));
    if (header.shentsize != sizeof(ElfSectionHeader) || header.shoff > size ||
        (uint64_t)header.shnum * sizeof(ElfSectionHeader) > size - header.shoff)
        return NULL;
    uint64_t *addresses = NULL;
    size_t capacity = 0;
    for (uint16_t i = 0; i < header.shnum; ++i) {
        ElfSectionHeader section;
        memcpy(&section, bytes + header.shoff + (uint64_t)i * sizeof(section), sizeof(section));
        if ((section.type != SHT_SYMTAB && section.type != SHT_DYNSYM) || section.entsize != sizeof(ElfSymbol) ||
            section.offset > size || section.size > size - section.offset)
            continue;
        for (uint64_t offset = 0; offset + sizeof(ElfSymbol) <= section.size; offset += sizeof(ElfSymbol)) {
            ElfSymbol symbol;
            memcpy(&symbol, bytes + section.offset + offset, sizeof(symbol));
            unsigned type = symbol.info & 0xfu;
            if ((type != STT_FUNC && type != STT_GNU_IFUNC) || !symbol.shndx || !symbol.value) continue;
            if (*count == capacity) {
                size_t grown = capacity ? capacity * 2 : 64;
                uint64_t *larger = realloc(addresses, grown * sizeof(*larger));
                if (!larger) return addresses; // what was found so far
                addresses = larger;
                capacity = grown;
            }
            addresses[(*count)++] = symbol.value + bias;
        }
    }
    return addresses;
}

int guest_code_image(const unsigned char *bytes, size_t size, const ElfImage *plan, uint64_t bias, size_t page_size,
                     GuestCodeImage *out) {
    *out = (GuestCodeImage){0};
    if (!plan->region_count) return -1;
    size_t count = 0;
    uint64_t *entries = elf_function_addresses(bytes, size, bias, &count);
    uint64_t *grown = realloc(entries, (count + 1) * sizeof(*entries));
    if (!grown) {
        free(entries);
        return -1;
    }
    grown[count] = plan->entry.value;
    GuestRegion last = plan->regions[plan->region_count - 1];
    uint64_t mask = page_size - 1;
    *out = (GuestCodeImage){
        .start = (plan->regions[0].start.value + bias) & ~mask,
        .end = (last.start.value + last.size + bias + mask) & ~mask,
        .entries = grown,
        .entry_count = count + 1,
    };
    return 0;
}

void guest_code_image_release(GuestCodeImage *image) {
    free((void *)image->entries);
    *image = (GuestCodeImage){0};
}
