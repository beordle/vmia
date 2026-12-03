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

// Reads exactly `size` bytes at `offset`; 0 when it could.
static int read_exactly(const ElfReader *file, void *buffer, size_t size, uint64_t offset) {
    for (size_t done = 0; done < size;) {
        int64_t got = file->read(file->context, (unsigned char *)buffer + done, size - done, offset + done);
        if (got <= 0) return -1;
        done += (size_t)got;
    }
    return 0;
}

// What a symbol table or unwind index may hold at most: 64 MiB, far more than any library's.
enum { TABLE_LIMIT = 64 << 20, PROGRAM_HEADER_LIMIT = 256 };

// A growing list of the addresses in [low, high).
typedef struct {
    uint64_t *items;
    size_t count, capacity;
    uint64_t low, high;
} AddressList;

// Adds `address` when it is in range; -1 when there is no memory for it.
static int add_address(AddressList *list, uint64_t address) {
    if (address < list->low || address >= list->high) return 0;
    if (list->count == list->capacity) {
        size_t grown = list->capacity ? list->capacity * 2 : 64;
        uint64_t *larger = realloc(list->items, grown * sizeof(*larger));
        if (!larger) return -1;
        list->items = larger;
        list->capacity = grown;
    }
    list->items[list->count++] = address;
    return 0;
}

// The functions the unwind index (PT_GNU_EH_FRAME, .eh_frame_hdr) lists: where each function with
// unwind information starts. A stripped image has it for nearly every function, also those that
// only its own code reaches through pointers. Only the index linkers write, with 4-byte entries
// relative to its start, is read.
static void unwind_starts(const ElfReader *file, const ElfHeader *header, uint64_t bias, AddressList *list) {
    enum { PE_UDATA4 = 0x03, PE_SDATA4 = 0x0b, PE_PCREL_SDATA4 = 0x1b, PE_DATAREL_SDATA4 = 0x3b };
    ElfProgramHeader segments[PROGRAM_HEADER_LIMIT];
    if (header->phentsize != sizeof(ElfProgramHeader) || header->phnum > PROGRAM_HEADER_LIMIT ||
        read_exactly(file, segments, header->phnum * sizeof(segments[0]), header->phoff))
        return;
    for (uint16_t i = 0; i < header->phnum; ++i) {
        const ElfProgramHeader *segment = &segments[i];
        // The version; the encodings of eh_frame_ptr, fde_count and the table; then the first two.
        unsigned char start[12];
        if (segment->type != PT_GNU_EH_FRAME || segment->filesz < sizeof(start) || segment->filesz > TABLE_LIMIT ||
            read_exactly(file, start, sizeof(start), segment->offset))
            continue;
        uint32_t fde_count;
        memcpy(&fde_count, start + 8, sizeof(fde_count));
        if (start[0] != 1 || (start[1] != PE_SDATA4 && start[1] != PE_PCREL_SDATA4 && start[1] != PE_UDATA4) ||
            (start[2] != PE_UDATA4 && start[2] != PE_SDATA4) || start[3] != PE_DATAREL_SDATA4 ||
            fde_count > (segment->filesz - sizeof(start)) / 8)
            continue;
        int32_t *table = malloc(fde_count ? (size_t)fde_count * 8 : 1);
        if (table && !read_exactly(file, table, (size_t)fde_count * 8, segment->offset + sizeof(start)))
            for (uint32_t f = 0; f < fde_count; ++f) // (initial location, FDE) pairs
                if (add_address(list, segment->vaddr + (uint64_t)(int64_t)table[2 * f] + bias)) break;
        free(table);
    }
}

// elf_function_addresses on a file read in pieces: the addresses of the function symbols and of
// the functions the unwind index lists, plus `bias`, those in [low, high) only.
static uint64_t *function_addresses(const ElfReader *file, const ElfHeader *header, uint64_t bias, uint64_t low,
                                    uint64_t high, size_t *count) {
    AddressList list = {.low = low, .high = high};
    unwind_starts(file, header, bias, &list);
    ElfSectionHeader *sections = NULL;
    if (header->shentsize == sizeof(ElfSectionHeader) && header->shnum &&
        (sections = malloc((size_t)header->shnum * sizeof(*sections))) &&
        read_exactly(file, sections, (size_t)header->shnum * sizeof(*sections), header->shoff)) {
        free(sections);
        sections = NULL;
    }
    for (uint16_t i = 0; sections && i < header->shnum; ++i) {
        const ElfSectionHeader *section = &sections[i];
        if ((section->type != SHT_SYMTAB && section->type != SHT_DYNSYM) || section->entsize != sizeof(ElfSymbol) ||
            section->size > TABLE_LIMIT)
            continue;
        size_t symbol_count = (size_t)(section->size / sizeof(ElfSymbol));
        ElfSymbol *symbols = malloc(symbol_count ? symbol_count * sizeof(*symbols) : 1);
        if (!symbols || read_exactly(file, symbols, symbol_count * sizeof(*symbols), section->offset)) {
            free(symbols);
            continue;
        }
        for (size_t s = 0; s < symbol_count; ++s) {
            const ElfSymbol *symbol = &symbols[s];
            unsigned type = symbol->info & 0xfu;
            if ((type == STT_FUNC || type == STT_GNU_IFUNC) && symbol->shndx && symbol->value &&
                add_address(&list, symbol->value + bias))
                break; // what was found so far
        }
        free(symbols);
    }
    free(sections);
    *count = list.count;
    return list.items;
}

typedef struct {
    const unsigned char *bytes;
    size_t size;
} MemoryFile;

static int64_t read_memory(void *context, void *buffer, size_t size, uint64_t offset) {
    const MemoryFile *file = context;
    if (offset >= file->size) return 0;
    if (size > file->size - offset) size = (size_t)(file->size - offset);
    memcpy(buffer, file->bytes + offset, size);
    return (int64_t)size;
}

uint64_t *elf_function_addresses(const unsigned char *bytes, size_t size, uint64_t bias, size_t *count) {
    *count = 0;
    ElfHeader header;
    if (size < sizeof(header)) return NULL;
    memcpy(&header, bytes, sizeof(header));
    MemoryFile memory = {bytes, size};
    const ElfReader file = {read_memory, &memory};
    return function_addresses(&file, &header, bias, 0, UINT64_MAX, count);
}

int elf_mapped_code(const ElfReader *file, GuestMachine machine, uint64_t start, uint64_t size, uint64_t offset,
                    uint64_t page_size, GuestCodeImage *image) {
    enum { PF_X = 1 };
    ElfHeader header;
    if (read_exactly(file, &header, sizeof(header), 0) || memcmp(header.ident, "\177ELF\2\1\1", 7) ||
        header.machine != machine || (header.type != ELF_DYN && header.type != ELF_EXEC) ||
        header.phentsize != sizeof(ElfProgramHeader) || !header.phnum || header.phnum > PROGRAM_HEADER_LIMIT)
        return 0;
    ElfProgramHeader segments[PROGRAM_HEADER_LIMIT];
    if (read_exactly(file, segments, header.phnum * sizeof(segments[0]), header.phoff)) return 0;
    uint64_t mask = page_size - 1;
    for (uint16_t i = 0; i < header.phnum; ++i) {
        const ElfProgramHeader *segment = &segments[i];
        if (segment->type != PT_LOAD || !(segment->flags & PF_X) || !segment->filesz ||
            (segment->offset & ~mask) != offset || ((segment->vaddr ^ segment->offset) & mask) ||
            segment->vaddr + segment->filesz < segment->vaddr)
            continue;
        uint64_t bias = start - (segment->vaddr & ~mask);
        uint64_t end = ((segment->vaddr + segment->filesz + mask) & ~mask) + bias;
        if (end > start + size) end = start + size;
        size_t count;
        uint64_t *entries = function_addresses(file, &header, bias, start, end, &count);
        uint64_t entry = header.entry + bias;
        if (header.entry && entry >= start && entry < end) {
            uint64_t *grown = realloc(entries, (count + 1) * sizeof(*grown));
            if (grown) {
                entries = grown;
                entries[count++] = entry;
            }
        }
        if (!count) { // nothing to start from
            free(entries);
            return 0;
        }
        *image = (GuestCodeImage){.start = start, .end = end, .entries = entries, .entry_count = count};
        return 1;
    }
    return 0;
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
