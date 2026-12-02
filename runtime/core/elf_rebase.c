#include "elf_rebase.h"
#include "elf_format.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

enum { SECTION_SYMTAB = 2, SECTION_RELA = 4, SECTION_NOBITS = 8,
       SECTION_INIT_ARRAY = 14, SECTION_FINI_ARRAY = 15, SECTION_PREINIT_ARRAY = 16,
       SECTION_ALLOC = 2, ARM64_ABS64 = 257, MAX_REBASE_PATCHES = 1 << 20 };

typedef struct {
    uint32_t name, type;
    uint64_t flags, address, offset, size;
    uint32_t link, info;
    uint64_t alignment, entry_size;
} Section;

typedef struct {
    uint32_t name;
    unsigned char info, other;
    uint16_t section;
    uint64_t value, size;
} Symbol;

typedef struct { uint64_t address, info; int64_t addend; } Rela;

_Static_assert(sizeof(Section) == 64 && sizeof(Symbol) == 24 && sizeof(Rela) == 24, "ELF rebase records");

static bool fits(uint64_t start, uint64_t size, uint64_t address, uint64_t width) {
    return address >= start && address - start <= size && width <= size - (address - start);
}

static Section read_section(const unsigned char *table, size_t index) {
    Section result;
    memcpy(&result, table + index * sizeof(result), sizeof(result));
    return result;
}

static bool target_in_image(const ElfImage *image, uint64_t address, unsigned required) {
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion region = image->regions[i];
        if ((region.permissions & required) == required && fits(region.start.value, region.size, address, 1))
            return true;
    }
    return false;
}

static bool read_slot(const unsigned char *bytes, const ElfImage *image, uint64_t address, uint64_t *value) {
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion region = image->regions[i];
        struct ElfFileSegment file = image->file_segments[i];
        if (!(region.permissions & GUEST_EXEC) && fits(region.start.value, file.size, address, sizeof(*value))) {
            memcpy(value, bytes + file.offset + (address - region.start.value), sizeof(*value));
            return true;
        }
    }
    return false;
}

static bool add_patch(ElfRebasePlan *plan, size_t *capacity, uint64_t address, uint64_t target) {
    if (plan->count == *capacity) {
        if (*capacity == MAX_REBASE_PATCHES) return false;
        size_t next = *capacity ? *capacity * 2 : 32;
        ElfRebasePatch *patches = realloc(plan->patches, next * sizeof(*patches));
        if (!patches) return false;
        plan->patches = patches;
        *capacity = next;
    }
    plan->patches[plan->count++] = (ElfRebasePatch){address, target};
    return true;
}

static const char *scan_relocations(const unsigned char *bytes, size_t size, const ElfImage *image,
                                    const unsigned char *table, size_t sections, Section relocs,
                                    ElfRebasePlan *plan, size_t *capacity) {
    if (relocs.info >= sections || relocs.link >= sections) return "invalid static relocation section indexes";
    Section destination = read_section(table, relocs.info);
    if (!(destination.flags & SECTION_ALLOC)) return NULL;
    Section symbols = read_section(table, relocs.link);
    if (symbols.type != SECTION_SYMTAB || symbols.entry_size != sizeof(Symbol) ||
        symbols.size % sizeof(Symbol) || !fits(0, size, symbols.offset, symbols.size) ||
        relocs.entry_size != sizeof(Rela) || relocs.size % sizeof(Rela) || !fits(0, size, relocs.offset, relocs.size))
        return "invalid static relocation or symbol table";
    for (size_t offset = 0; offset < relocs.size; offset += sizeof(Rela)) {
        Rela r;
        memcpy(&r, bytes + relocs.offset + offset, sizeof(r));
        uint32_t kind = (uint32_t)r.info;
        if (kind == 258 || kind == 259 || (kind >= 263 && kind <= 272))
            return "narrow absolute relocation needs instruction or data rewriting";
        if (kind != ARM64_ABS64) continue;
        size_t index = r.info >> 32;
        if (index >= symbols.size / sizeof(Symbol) || destination.type == SECTION_NOBITS ||
            !fits(destination.address, destination.size, r.address, sizeof(uint64_t)))
            return "absolute relocation is outside its section";
        Symbol symbol;
        memcpy(&symbol, bytes + symbols.offset + index * sizeof(Symbol), sizeof(symbol));
        if (symbol.section == 0xfff1) continue; // SHN_ABS names a constant.
        if (!symbol.section || symbol.section >= sections ||
            !(read_section(table, symbol.section).flags & SECTION_ALLOC))
            return "absolute relocation does not name a loaded symbol";
        uint64_t target = symbol.value + (uint64_t)r.addend;
        uint64_t stored;
        if (!read_slot(bytes, image, r.address, &stored) || stored != target ||
            !target_in_image(image, target, 0))
            return "absolute relocation does not match the linked image";
        if (!add_patch(plan, capacity, r.address, target)) return "too many absolute pointer fixups";
    }
    return NULL;
}

static int compare_patch(const void *a, const void *b) {
    uint64_t x = ((const ElfRebasePatch *)a)->address, y = ((const ElfRebasePatch *)b)->address;
    return (x > y) - (x < y);
}

static const char *sort_patches(ElfRebasePlan *plan) {
    if (!plan->count) return NULL;
    qsort(plan->patches, plan->count, sizeof(*plan->patches), compare_patch);
    size_t count = 0;
    for (size_t i = 0; i < plan->count; ++i) {
        ElfRebasePatch patch = plan->patches[i];
        if (count && patch.address - plan->patches[count - 1].address < sizeof(uint64_t)) {
            if (patch.address != plan->patches[count - 1].address ||
                patch.target != plan->patches[count - 1].target) return "overlapping absolute pointer fixups";
            continue;
        }
        plan->patches[count++] = patch;
    }
    plan->count = count;
    return NULL;
}

const char *elf_rebase_plan(const unsigned char *bytes, size_t size, const ElfImage *image, ElfRebasePlan *plan) {
    *plan = (ElfRebasePlan){0};
    if (!image->fixed || image->interpreter) return "native rebase requires a static fixed ELF";
    ElfHeader header;
    if (size < sizeof(header)) return "truncated ELF rebase header";
    memcpy(&header, bytes, sizeof(header));
    if (header.machine != GUEST_AARCH64) return "native rebase requires ARM64";
    if (header.phentsize != sizeof(ElfProgramHeader) ||
        !fits(0, size, header.phoff, (uint64_t)header.phnum * sizeof(ElfProgramHeader)))
        return "invalid ELF program headers for rebase";
    for (size_t i = 0; i < header.phnum; ++i) {
        ElfProgramHeader segment;
        memcpy(&segment, bytes + header.phoff + i * sizeof(segment), sizeof(segment));
        if (segment.type == PT_DYNAMIC) return "native rebase requires a static fixed ELF";
    }
    if (!header.shoff && !header.shnum) return NULL;
    if (!header.shnum || header.shentsize != sizeof(Section) ||
        !fits(0, size, header.shoff, (uint64_t)header.shnum * sizeof(Section)))
        return "invalid ELF section table for rebase";
    const unsigned char *table = bytes + header.shoff;
    size_t capacity = 0;
    const char *error = NULL;
    for (size_t i = 1; i < header.shnum && !error; ++i) {
        Section section = read_section(table, i);
        if (section.type == SECTION_RELA) {
            error = scan_relocations(bytes, size, image, table, header.shnum, section, plan, &capacity);
        } else if (section.type == SECTION_INIT_ARRAY || section.type == SECTION_FINI_ARRAY ||
                   section.type == SECTION_PREINIT_ARRAY) {
            if (!(section.flags & SECTION_ALLOC) || section.address > UINT64_MAX - section.size ||
                section.size % sizeof(uint64_t) || !fits(0, size, section.offset, section.size)) {
                error = "invalid ELF constructor or destructor table";
                break;
            }
            for (uint64_t at = 0; at < section.size; at += sizeof(uint64_t)) {
                uint64_t target, address = section.address + at;
                if (!read_slot(bytes, image, address, &target)) {
                    error = "unmapped constructor or destructor slot";
                    break;
                }
                if (!target || target == UINT64_MAX) continue;
                if ((target & 3) || !target_in_image(image, target, GUEST_EXEC) ||
                    !add_patch(plan, &capacity, address, target)) {
                    error = "invalid constructor or destructor target";
                    break;
                }
            }
        }
    }
    if (!error) error = sort_patches(plan);
    if (error) elf_rebase_destroy(plan);
    return error;
}

void elf_rebase_destroy(ElfRebasePlan *plan) {
    free(plan->patches);
    *plan = (ElfRebasePlan){0};
}
