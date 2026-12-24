#include "core/guest.h"
#include "core/task/elf_format.h"

#include <stdlib.h>
#include <string.h>

// An ELFCLASS32 file's header and program headers, as ELF32 lays them out (IA-32's and AArch32's).
typedef struct {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version, entry, phoff, shoff, flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Elf32Header;

typedef struct {
    uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
} Elf32ProgramHeader;

_Static_assert(sizeof(Elf32Header) == 52, "ELF32 header layout");
_Static_assert(sizeof(Elf32ProgramHeader) == 32, "ELF32 program header layout");

enum { ELFCLASS32 = 1, ELFCLASS64 = 2 };
// An ARM file's EABI version (e_flags): arm64 runs an AArch32 file that has one, of any version
// (compat_elf_check_arch); OABI files (0) it refuses.
#define EF_ARM_EABI_MASK 0xff000000u

// The class of the file at `bytes` (ELFCLASS32 or ELFCLASS64) and its header in the ELF64 form the
// planner reads, or 0 for no little-endian ELF header. EI_VERSION is not read, as Linux does not.
static int read_header(const unsigned char *bytes, size_t size, ElfHeader *header) {
    if (size < 16 || memcmp(bytes, "\177ELF", 4) || bytes[5] != 1) return 0;
    if (bytes[4] == ELFCLASS64) {
        if (size < sizeof(*header)) return 0;
        memcpy(header, bytes, sizeof(*header));
        return ELFCLASS64;
    }
    if (bytes[4] != ELFCLASS32 || size < sizeof(Elf32Header)) return 0;
    Elf32Header h;
    memcpy(&h, bytes, sizeof(h));
    *header = (ElfHeader){.type = h.type, .machine = h.machine, .version = h.version, .entry = h.entry,
                          .phoff = h.phoff, .shoff = h.shoff, .flags = h.flags, .ehsize = h.ehsize,
                          .phentsize = h.phentsize, .phnum = h.phnum, .shentsize = h.shentsize,
                          .shnum = h.shnum, .shstrndx = h.shstrndx};
    memcpy(header->ident, h.ident, sizeof(h.ident));
    return ELFCLASS32;
}

// Program header `index` of a file whose table the caller checked, in the ELF64 form.
static ElfProgramHeader read_segment(const unsigned char *bytes, const ElfHeader *header, int class, size_t index) {
    ElfProgramHeader segment;
    if (class == ELFCLASS64) {
        memcpy(&segment, bytes + header->phoff + index * sizeof(segment), sizeof(segment));
        return segment;
    }
    Elf32ProgramHeader s;
    memcpy(&s, bytes + header->phoff + index * sizeof(s), sizeof(s));
    return (ElfProgramHeader){.type = s.type, .flags = s.flags, .offset = s.offset, .vaddr = s.vaddr,
                              .paddr = s.paddr, .filesz = s.filesz, .memsz = s.memsz, .align = s.align};
}

static const char *check_dynamic(const unsigned char *bytes, size_t size, int class,
                                 const ElfProgramHeader *segment, int *has_dependencies) {
    enum { DT_NULL = 0, DT_NEEDED = 1 };
    size_t entry_size = class == ELFCLASS64 ? 16 : 8; // d_tag and d_val, each a word of the class
    if (segment->offset > size || segment->filesz > size - segment->offset || segment->filesz % entry_size)
        return "invalid PT_DYNAMIC extent";
    for (uint64_t offset = 0; offset < segment->filesz; offset += entry_size) {
        uint64_t tag = 0;
        memcpy(&tag, bytes + segment->offset + offset, entry_size / 2);
        if (tag == DT_NULL) return NULL;
        if (tag == DT_NEEDED) *has_dependencies = 1;
    }
    return "unterminated PT_DYNAMIC";
}

static const char *plan_segments(const unsigned char *bytes, size_t size, int class,
                                 const ElfHeader *header, ElfImage *image, int library) {
    uint64_t table_size = (uint64_t)header->phnum * header->phentsize;
    int found_phdr = 0;
    int has_dependencies = 0;
    for (size_t index = 0; index < header->phnum; ++index) {
        ElfProgramHeader segment = read_segment(bytes, header, class, index);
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
            const char *error = check_dynamic(bytes, size, class, &segment, &has_dependencies);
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
    int class = read_header(bytes, size, &header);
    // IA-32's and AArch32's files are ELFCLASS32, the others' ELFCLASS64.
    int expected = guest_machine_is_32bit(machine) ? ELFCLASS32 : ELFCLASS64;
    size_t segment_size = class == ELFCLASS32 ? sizeof(Elf32ProgramHeader) : sizeof(ElfProgramHeader);
    // What Linux's load_elf_binary checks of the header: the magic, the class and byte order this
    // ABI has, the type and the machine. e_version, EI_VERSION and e_ehsize are not read by Linux,
    // and a program that leaves them 0 runs. One more: an AArch64 entry that is not a whole
    // instruction, which Linux lets fault at the first fetch, is refused here, before the
    // translator would have to decode it.
    if (class != expected || header.machine != machine ||
        (header.type != ELF_DYN && !(fixed_allowed && header.type == ELF_EXEC)) ||
        (machine == GUEST_AARCH64 && (header.entry & 3)) ||
        (machine == GUEST_AARCH32 && !(header.flags & EF_ARM_EABI_MASK)))
        return machine == GUEST_AARCH64 ? "expected a little-endian AArch64 PIE"
               : machine == GUEST_I386  ? "expected a little-endian IA-32 executable"
               : machine == GUEST_AARCH32   ? "expected a little-endian ARM EABI executable"
                                        : "expected a little-endian x86-64 PIE";
    if (header.phentsize != segment_size || !header.phnum ||
        header.phnum == UINT16_MAX || header.phoff > size ||
        header.phnum > (size - header.phoff) / segment_size)
        return "invalid ELF program header table";

    image->machine = machine;
    image->fixed = header.type == ELF_EXEC;
    image->entry.value = header.entry;
    image->phnum = header.phnum;
    image->phentsize = header.phentsize;
    image->regions = calloc(header.phnum, sizeof(*image->regions));
    image->file_segments = calloc(header.phnum, sizeof(*image->file_segments));
    const char *error = "cannot allocate ELF load plan";
    if (image->regions && image->file_segments)
        error = plan_segments(bytes, size, class, &header, image, library);
    if (error) elf_plan_destroy(image);
    return error;
}

int elf_machine(const unsigned char *bytes, size_t size, GuestMachine *machine) {
    ElfHeader header;
    int class = read_header(bytes, size, &header);
    if (!class) return -1;
    if (class == ELFCLASS64 ? header.machine != GUEST_X86_64 && header.machine != GUEST_AARCH64
                            : !guest_machine_is_32bit((GuestMachine)header.machine))
        return -1;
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
