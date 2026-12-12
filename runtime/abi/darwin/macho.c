#include "macho.h"
#include "wire.h"
#include "core/linux_errno.h"
#include "core/util/sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MH_MAGIC_64 0xfeedfacfu
#define FAT_CIGAM 0xbebafecau
#define FAT_CIGAM_64 0xbfbafecau
#define LC_MAIN 0x80000028u
#define LC_FILESET_ENTRY 0x80000035u
enum {
    CPU_TYPE_ARM64 = 0x0100000c,
    ARM_THREAD_STATE64 = 6, ARM_THREAD_STATE64_COUNT = 68,
    LC_BUILD_VERSION = 0x32, LC_SEGMENT_64 = 0x19, LC_UNIXTHREAD = 5, LC_LOAD_DYLINKER = 0xe, LC_CODE_SIGNATURE = 0x1d,
    MH_DYLIB = 6, MH_BUNDLE = 8,
    VM_PROT_READ = 1, VM_PROT_WRITE = 2, VM_PROT_EXECUTE = 4,
};

typedef struct { uint32_t magic, count; } FatHeader;
typedef struct { uint32_t cpu, subtype, offset, size, align; } FatArch;
typedef struct {
    uint32_t cpu, subtype;
    uint64_t offset, size;
    uint32_t align, reserved;
} FatArch64;
typedef struct {
    uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
} MachHeader;
typedef struct { uint32_t cmd, cmdsize; } LoadCommand;
typedef struct {
    uint32_t cmd, cmdsize;
    char name[16];
    uint64_t vmaddr, vmsize, fileoff, filesize;
    uint32_t maxprot, initprot, nsects, flags;
} SegmentCommand;
typedef struct { uint32_t cmd, cmdsize; uint64_t entryoff, stacksize; } EntryCommand;
typedef struct { uint32_t cmd, cmdsize, name_offset; } DylinkerCommand;

_Static_assert(sizeof(MachHeader) == 32 && sizeof(SegmentCommand) == 72, "Mach-O wire sizes");
_Static_assert(sizeof(FatArch) == 20 && sizeof(FatArch64) == 32, "Mach-O fat slice sizes");

static int in_file(uint64_t off, uint64_t len, size_t size) {
    return off <= size && len <= size - off;
}

static uint32_t word(const unsigned char *data) {
    uint32_t value;
    memcpy(&value, data, sizeof(value));
    return value;
}

static uint64_t quad(const unsigned char *data) {
    uint64_t value;
    memcpy(&value, data, sizeof(value));
    return value;
}

static const unsigned char *macho_commands(const unsigned char *data, size_t size, size_t start, MachHeader *header) {
    if (!in_file(start, sizeof(*header), size)) return NULL;
    memcpy(header, data + start, sizeof(*header));
    if (header->magic != MH_MAGIC_64 || !in_file(start + sizeof(*header), header->sizeofcmds, size) ||
        header->ncmds > header->sizeofcmds / sizeof(LoadCommand)) return NULL;
    return data + start + sizeof(*header);
}

static size_t sandbox_fileset_entry(const unsigned char *bytes, size_t size) {
    enum { MH_FILESET = 12, ENTRY_BYTES = 32 };
    static const char name[] = "com.apple.security.sandbox";
    MachHeader header;
    const unsigned char *cursor = macho_commands(bytes, size, 0, &header);
    if (!cursor || header.filetype != MH_FILESET) return 0;
    size_t remaining = header.sizeofcmds;
    for (unsigned i = 0; i < header.ncmds; ++i) {
        if (remaining < sizeof(LoadCommand)) return 0;
        uint32_t command = word(cursor), length = word(cursor + 4);
        if (length < sizeof(LoadCommand) || length > remaining) return 0;
        if (command == LC_FILESET_ENTRY && length >= ENTRY_BYTES) {
            uint32_t name_offset = word(cursor + 24);
            if (name_offset >= ENTRY_BYTES && in_file(name_offset, sizeof(name), length) &&
                !memcmp(cursor + name_offset, name, sizeof(name))) {
                uint64_t offset = quad(cursor + 16);
                return in_file(offset, sizeof(MachHeader), size) ? (size_t)offset : 0;
            }
        }
        remaining -= length;
        cursor += length;
    }
    return 0;
}

int darwin_macho_sandbox_collection(const unsigned char *bytes, size_t length,
                                    const unsigned char **collection, size_t *size) {
    enum { MH_KEXT_BUNDLE = 11, LC_SYMTAB = 2, SECTION_BYTES = 80, SYMBOL_BYTES = 16,
           N_STAB = 0xe0, N_TYPE = 0x0e, N_SECT = 0x0e };
    static const char symbol_name[] = "_collection_data";
    size_t kext = sandbox_fileset_entry(bytes, length);
    MachHeader header;
    const unsigned char *cursor = kext ? macho_commands(bytes, length, kext, &header) : NULL;
    if (!cursor || header.filetype != MH_KEXT_BUNDLE) return -LINUX_ENOENT;
    size_t remaining = header.sizeofcmds;
    uint64_t section_address = 0, section_size = 0;
    uint32_t section_offset = 0, sections = 0, section = 0;
    uint32_t symbols = 0, count = 0, strings = 0, strings_size = 0;
    for (unsigned i = 0; i < header.ncmds; ++i) {
        if (remaining < sizeof(LoadCommand)) return -LINUX_EINVAL;
        uint32_t command = word(cursor), command_size = word(cursor + 4);
        if (command_size < sizeof(LoadCommand) || command_size > remaining) return -LINUX_EINVAL;
        if (command == LC_SYMTAB) {
            if (symbols || command_size != 24) return -LINUX_EINVAL;
            symbols = word(cursor + 8);
            count = word(cursor + 12);
            strings = word(cursor + 16);
            strings_size = word(cursor + 20);
        } else if (command == LC_SEGMENT_64) {
            SegmentCommand segment;
            if (command_size < sizeof(segment)) return -LINUX_EINVAL;
            memcpy(&segment, cursor, sizeof(segment));
            if (segment.nsects > (command_size - sizeof(segment)) / SECTION_BYTES ||
                segment.nsects > 255 - sections) return -LINUX_EINVAL;
            const unsigned char *record = cursor + sizeof(segment);
            for (unsigned j = 0; j < segment.nsects; ++j, record += SECTION_BYTES) {
                if (memcmp(record, "__const", sizeof("__const")) ||
                    memcmp(record + 16, "__TEXT", sizeof("__TEXT"))) continue;
                if (section) return -LINUX_EINVAL;
                section = sections + j + 1;
                section_address = quad(record + 32);
                section_size = quad(record + 40);
                section_offset = word(record + 48);
            }
            sections += segment.nsects;
        }
        remaining -= command_size;
        cursor += command_size;
    }
    if (!section || !symbols || !in_file(symbols, (uint64_t)count * SYMBOL_BYTES, length) ||
        !in_file(strings, strings_size, length) || !in_file(section_offset, section_size, length))
        return -LINUX_EINVAL;
    // The next symbol in __TEXT,__const bounds the collection in this fileset.
    uint64_t start = section_size;
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char *symbol = bytes + symbols + (size_t)i * SYMBOL_BYTES;
        uint32_t name = word(symbol);
        if ((symbol[4] & (N_STAB | N_TYPE)) != N_SECT || symbol[5] != section ||
            !in_file(name, sizeof(symbol_name), strings_size) ||
            memcmp(bytes + strings + name, symbol_name, sizeof(symbol_name))) continue;
        uint64_t address = quad(symbol + 8);
        if (start != section_size || address < section_address ||
            address - section_address >= section_size) return -LINUX_EINVAL;
        start = address - section_address;
    }
    if (start == section_size) return -LINUX_ENOENT;
    uint64_t end = section_size;
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char *symbol = bytes + symbols + (size_t)i * SYMBOL_BYTES;
        uint64_t address = quad(symbol + 8);
        if ((symbol[4] & (N_STAB | N_TYPE)) != N_SECT || symbol[5] != section || address < section_address) continue;
        uint64_t offset = address - section_address;
        if (offset > start && offset < end) end = offset;
    }
    *collection = bytes + section_offset + start;
    *size = (size_t)(end - start);
    return 0;
}

static void code_signature(const unsigned char *data, size_t size, size_t file_offset, DarwinExecutable *executable) {
    enum { CODE_DIRECTORY = 0xfade0c02u, EMBEDDED_SIGNATURE = 0xfade0cc0u,
           XML_ENTITLEMENTS = 0xfade7171u, DER_ENTITLEMENTS = 0xfade7172u };
    enum { SUPER_HEADER = 12, SLOT_BYTES = 8, HASH_TYPE = 37, SHA256_HASH = 2, SHA256_TRUNCATED = 3,
           XML_SLOT = 5, DER_SLOT = 7, BLOB_HEADER = 8, DIRECTORY_HEADER = 44 };
    if (size < SUPER_HEADER || __builtin_bswap32(word(data)) != EMBEDDED_SIGNATURE) return;
    uint32_t length = __builtin_bswap32(word(data + 4));
    uint32_t count = __builtin_bswap32(word(data + 8));
    if (length < SUPER_HEADER || length > size || count > (length - SUPER_HEADER) / SLOT_BYTES) return;
    const unsigned char *best = NULL;
    uint32_t best_size = 0, der_offset = 0, der_size = 0, xml_offset = 0, xml_size = 0;
    unsigned der_slots = 0, xml_slots = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char *slot = data + SUPER_HEADER + i * SLOT_BYTES;
        uint32_t type = __builtin_bswap32(word(slot)), offset = __builtin_bswap32(word(slot + 4));
        if (type == DER_SLOT) ++der_slots;
        if (type == XML_SLOT) ++xml_slots;
        if (offset < SUPER_HEADER + count * SLOT_BYTES || !in_file(offset, BLOB_HEADER, length)) continue;
        const unsigned char *directory = data + offset;
        uint32_t directory_size = __builtin_bswap32(word(directory + 4));
        if (type == DER_SLOT) {
            if (__builtin_bswap32(word(directory)) == DER_ENTITLEMENTS &&
                directory_size >= BLOB_HEADER && in_file(offset, directory_size, length)) {
                der_offset = offset;
                der_size = directory_size;
            }
            continue;
        }
        if (type == XML_SLOT) {
            if (__builtin_bswap32(word(directory)) == XML_ENTITLEMENTS &&
                directory_size >= BLOB_HEADER && in_file(offset, directory_size, length)) {
                xml_offset = offset;
                xml_size = directory_size;
            }
            continue;
        }
        if ((type && (type < 0x1000 || type >= 0x1005)) || __builtin_bswap32(word(directory)) != CODE_DIRECTORY ||
            directory_size <= HASH_TYPE || !in_file(offset, directory_size, length)) continue;
        if (directory[HASH_TYPE] != SHA256_HASH && directory[HASH_TYPE] != SHA256_TRUNCATED) continue;
        if (best && best[HASH_TYPE] == SHA256_HASH) continue;
        best = directory;
        best_size = directory_size;
    }
    if (!best) return;
    unsigned char digest[SHA256_DIGEST_BYTES];
    sha256(best, best_size, digest);
    memcpy(executable->cdhash, digest, DARWIN_CDHASH_BYTES);
    executable->has_cdhash = 1;
    if (best_size >= DIRECTORY_HEADER) {
        uint32_t ident_offset = __builtin_bswap32(word(best + 20));
        if (ident_offset >= DIRECTORY_HEADER && ident_offset < best_size) {
            size_t avail = best_size - ident_offset;
            const unsigned char *nul = memchr(best + ident_offset, 0, avail);
            size_t len = nul ? (size_t)(nul - (best + ident_offset)) : 0;
            if (len > 0 && len < sizeof(executable->identity)) {
                memcpy(executable->identity, best + ident_offset, len);
                executable->identity[len] = '\0';
            }
        }
        uint32_t version = __builtin_bswap32(word(best + 8));
        if (version >= 0x20200u && best_size >= 52) {
            uint32_t team_offset = __builtin_bswap32(word(best + 48));
            if (team_offset >= 52 && team_offset < best_size) {
                size_t avail = best_size - team_offset;
                const unsigned char *nul = memchr(best + team_offset, 0, avail);
                size_t len = nul ? (size_t)(nul - (best + team_offset)) : 0;
                if (len > 0 && len < sizeof(executable->team_id)) {
                    memcpy(executable->team_id, best + team_offset, len);
                    executable->team_id[len] = '\0';
                }
            }
        }
    }
    if (best_size < DIRECTORY_HEADER) return;
    unsigned hash_size = best[HASH_TYPE] == SHA256_HASH ? SHA256_DIGEST_BYTES : DARWIN_CDHASH_BYTES;
    uint32_t hash_offset = __builtin_bswap32(word(best + 16));
    uint32_t special_slots = __builtin_bswap32(word(best + 24));
    if (best[36] != hash_size || hash_offset > best_size) return;
    if (der_slots == 1 && der_size && special_slots >= DER_SLOT &&
        hash_offset >= DIRECTORY_HEADER + DER_SLOT * hash_size) {
        sha256(data + der_offset, der_size, digest);
        if (!memcmp(best + hash_offset - DER_SLOT * hash_size, digest, hash_size)) {
            executable->der_entitlements_offset = file_offset + der_offset;
            executable->der_entitlements_size = der_size;
        }
    }
    if (xml_slots == 1 && xml_size && special_slots >= XML_SLOT &&
        hash_offset >= DIRECTORY_HEADER + XML_SLOT * hash_size) {
        sha256(data + xml_offset, xml_size, digest);
        if (!memcmp(best + hash_offset - XML_SLOT * hash_size, digest, hash_size)) {
            executable->xml_entitlements_offset = file_offset + xml_offset;
            executable->xml_entitlements_size = xml_size;
        }
    }
}

typedef struct {
    const uint8_t *bytes;
    size_t size;
} DerData;

static int der_read(DerData *input, uint8_t *tag, DerData *value) {
    if (input->size < 2) return 0;
    *tag = input->bytes[0];
    size_t length = input->bytes[1], header = 2;
    if ((*tag & 0x1f) == 0x1f) return 0;
    if (length & 0x80) {
        size_t count = length & 0x7f;
        if (!count || count > sizeof(length) || count > input->size - header || !input->bytes[header]) return 0;
        length = 0;
        while (count--) length = (length << 8) | input->bytes[header++];
        if (length < 128) return 0;
    }
    if (length > input->size - header) return 0;
    *value = (DerData){input->bytes + header, length};
    input->bytes += header + length;
    input->size -= header + length;
    return 1;
}

int darwin_der_entitlement_enabled(const uint8_t *bytes, size_t size, const char *name) {
    enum { BLOB_HEADER = 8, APPLICATION = 0x70, DICTIONARY = 0xb0, INTEGER = 2,
           SEQUENCE = 0x30, UTF8_STRING = 0x0c, BOOLEAN = 1 };
    if (!bytes || !name || size < BLOB_HEADER || __builtin_bswap32(word(bytes)) != UINT32_C(0xfade7172) ||
        __builtin_bswap32(word(bytes + 4)) != size) return 0;
    DerData blob = {bytes + BLOB_HEADER, size - BLOB_HEADER}, app, version, dict;
    uint8_t tag;
    if (!der_read(&blob, &tag, &app) || tag != APPLICATION || blob.size ||
        !der_read(&app, &tag, &version) || tag != INTEGER || version.size != 1 || version.bytes[0] != 1 ||
        !der_read(&app, &tag, &dict) || tag != DICTIONARY || app.size) return 0;
    size_t length = strlen(name);
    int found = 0;
    while (dict.size) {
        DerData pair, key, value;
        if (!der_read(&dict, &tag, &pair) || tag != SEQUENCE ||
            !der_read(&pair, &tag, &key) || tag != UTF8_STRING ||
            !der_read(&pair, &tag, &value) || pair.size) return 0;
        if (key.size != length || memcmp(key.bytes, name, length)) continue;
        if (found || tag != BOOLEAN || value.size != 1 || value.bytes[0] != 0xff) return 0;
        found = 1;
    }
    return found;
}

int darwin_macho_candidate(const unsigned char *bytes, size_t length) {
    if (length < sizeof(uint32_t)) return 0;
    uint32_t magic = word(bytes);
    return magic == MH_MAGIC_64 || magic == FAT_CIGAM || magic == FAT_CIGAM_64;
}

static int arm64_slice(const unsigned char *data, size_t size, uint64_t at, uint64_t amount,
                       size_t *start, size_t *length) {
    if (size < sizeof(uint32_t)) return 0;
    uint32_t magic = word(data);
    if (magic == MH_MAGIC_64) {
        *start = 0;
        *length = size;
        return in_file(at, amount, size);
    }
    if (magic != FAT_CIGAM && magic != FAT_CIGAM_64) return 0;
    if (size < sizeof(FatHeader)) return 0;
    size_t stride = magic == FAT_CIGAM ? sizeof(FatArch) : sizeof(FatArch64);
    uint32_t count = __builtin_bswap32(word(data + sizeof(uint32_t)));
    if (count > (size - sizeof(FatHeader)) / stride) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char *record = data + sizeof(FatHeader) + i * stride;
        if (__builtin_bswap32(word(record)) != CPU_TYPE_ARM64) continue;
        uint64_t offset, slice_size;
        if (magic == FAT_CIGAM) {
            FatArch arch;
            memcpy(&arch, record, sizeof(arch));
            offset = __builtin_bswap32(arch.offset);
            slice_size = __builtin_bswap32(arch.size);
        } else {
            FatArch64 arch;
            memcpy(&arch, record, sizeof(arch));
            offset = __builtin_bswap64(arch.offset);
            slice_size = __builtin_bswap64(arch.size);
        }
        if (!in_file(offset, slice_size, size)) return 0;
        if (amount && (at < offset || !in_file(at - offset, amount, (size_t)slice_size))) continue;
        *start = (size_t)offset;
        *length = (size_t)slice_size;
        return 1;
    }
    return 0;
}

static int signed_code_covers(const unsigned char *blob, size_t size, uint64_t end) {
    enum { SUPER_HEADER = 12, SLOT_SIZE = 8, DIRECTORY_HEADER = 44, SCATTER_VERSION = 0x20100,
           SCATTER_OFFSET = 44, LIMIT64_VERSION = 0x20300, LIMIT64_OFFSET = 56 };
    if (size < SUPER_HEADER || __builtin_bswap32(word(blob)) != 0xfade0cc0u) return 0;
    uint32_t length = __builtin_bswap32(word(blob + 4)), count = __builtin_bswap32(word(blob + 8));
    if (length < SUPER_HEADER || length > size || count > (length - SUPER_HEADER) / SLOT_SIZE) return 0;
    int have_primary = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char *slot = blob + SUPER_HEADER + i * SLOT_SIZE;
        uint32_t type = __builtin_bswap32(word(slot));
        if (type && (type < 0x1000 || type >= 0x1005)) continue;
        uint32_t offset = __builtin_bswap32(word(slot + 4));
        if (offset < SUPER_HEADER + count * SLOT_SIZE || !in_file(offset, DIRECTORY_HEADER, length)) return 0;
        const unsigned char *dir = blob + offset;
        uint32_t bytes = __builtin_bswap32(word(dir + 4)), version = __builtin_bswap32(word(dir + 8));
        if (__builtin_bswap32(word(dir)) != 0xfade0c02u || bytes < DIRECTORY_HEADER ||
            !in_file(offset, bytes, length)) return 0;
        if (version >= SCATTER_VERSION &&
            (bytes < SCATTER_OFFSET + 4 || word(dir + SCATTER_OFFSET))) return 0;
        uint64_t limit = __builtin_bswap32(word(dir + 32));
        if (!limit && version >= LIMIT64_VERSION) {
            uint64_t large;
            if (bytes < LIMIT64_OFFSET + sizeof(large)) return 0;
            memcpy(&large, dir + LIMIT64_OFFSET, sizeof(large));
            limit = __builtin_bswap64(large);
        }
        unsigned hash_size = dir[36], page_shift = dir[39];
        uint32_t hash_offset = __builtin_bswap32(word(dir + 16)), slots = __builtin_bswap32(word(dir + 28));
        if (end > limit || !hash_size || !page_shift || page_shift > 30 ||
            hash_offset < DIRECTORY_HEADER || ((end - 1) >> page_shift) >= slots ||
            !in_file(hash_offset, (uint64_t)slots * hash_size, bytes)) return 0;
        have_primary |= type == 0;
    }
    return have_primary;
}

int darwin_macho_library_text(const unsigned char *bytes, size_t length, uint64_t offset, uint64_t size) {
    size_t start, slice_size;
    if (!size || !arm64_slice(bytes, length, offset, size, &start, &slice_size) || slice_size < sizeof(MachHeader))
        return 0;
    const unsigned char *data = bytes + start;
    MachHeader header;
    memcpy(&header, data, sizeof(header));
    if (header.magic != MH_MAGIC_64 || header.cputype != CPU_TYPE_ARM64 ||
        (header.filetype != MH_DYLIB && header.filetype != MH_BUNDLE) ||
        !in_file(sizeof(header), header.sizeofcmds, slice_size) ||
        !header.ncmds || header.ncmds > header.sizeofcmds / sizeof(LoadCommand)) return 0;

    uint64_t at = offset - start, end = at + size;
    const unsigned char *cursor = data + sizeof(header), *commands_end = cursor + header.sizeofcmds;
    int text = 0, signed_text = 0;
    for (uint32_t i = 0; i < header.ncmds; ++i) {
        LoadCommand command;
        if ((size_t)(commands_end - cursor) < sizeof(command)) return 0;
        memcpy(&command, cursor, sizeof(command));
        if (command.cmdsize < sizeof(command) || command.cmdsize > (size_t)(commands_end - cursor) ||
            (command.cmdsize & 7)) return 0;
        if (command.cmd == LC_SEGMENT_64) {
            SegmentCommand seg;
            if (command.cmdsize < sizeof(seg)) return 0;
            memcpy(&seg, cursor, sizeof(seg));
            if ((seg.initprot & VM_PROT_EXECUTE) && !((seg.initprot | seg.maxprot) & VM_PROT_WRITE) &&
                seg.filesize <= seg.vmsize && at >= seg.fileoff && in_file(at - seg.fileoff, size, seg.filesize) &&
                in_file(seg.fileoff, seg.filesize, slice_size)) text = 1;
        } else if (command.cmd == LC_CODE_SIGNATURE) {
            if (command.cmdsize != 16 || signed_text) return 0;
            uint32_t signature = word(cursor + 8), sig_size = word(cursor + 12);
            if (end > signature || !in_file(signature, sig_size, slice_size) ||
                !signed_code_covers(data + signature, sig_size, end)) return 0;
            signed_text = 1;
        }
        cursor += command.cmdsize;
    }
    return cursor == commands_end && text && signed_text;
}

// Plan Mach-O segments in the existing image loader's format. phdr holds the Mach header address;
// unlike an ELF phdr, it is the start of the file-backed __TEXT mapping.
int darwin_macho_plan(const unsigned char *bytes, size_t length, unsigned type, ElfImage *plan,
                      DarwinExecutable *executable) {
    size_t offset, size;
    if (!arm64_slice(bytes, length, 0, 0, &offset, &size) || size < sizeof(MachHeader))
        return -LINUX_ENOEXEC;
    if (executable) executable->slice_offset = offset;
    const unsigned char *data = bytes + offset;
    MachHeader header;
    memcpy(&header, data, sizeof(header));
    if (header.magic != MH_MAGIC_64 || header.cputype != CPU_TYPE_ARM64 || header.filetype != type ||
        !in_file(sizeof(header), header.sizeofcmds, size) ||
        !header.ncmds || header.ncmds > header.sizeofcmds / sizeof(LoadCommand))
        return -LINUX_ENOEXEC;

    plan->regions = calloc(header.ncmds, sizeof(*plan->regions));
    plan->file_segments = calloc(header.ncmds, sizeof(*plan->file_segments));
    if (!plan->regions || !plan->file_segments) return -LINUX_ENOMEM;
    const unsigned char *cursor = data + sizeof(header);
    const unsigned char *end = cursor + header.sizeofcmds;
    uint64_t previous_end = 0, entry_offset = 0;
    int have_header = 0, have_entry = 0, entry_in_file = 0, have_signature = 0;
    for (uint32_t i = 0; i < header.ncmds; ++i) {
        LoadCommand lc;
        if ((size_t)(end - cursor) < sizeof(lc)) return -LINUX_ENOEXEC;
        memcpy(&lc, cursor, sizeof(lc));
        if (lc.cmdsize < sizeof(lc) || lc.cmdsize > (size_t)(end - cursor) || (lc.cmdsize & 7))
            return -LINUX_ENOEXEC;
        if (lc.cmd == LC_SEGMENT_64) {
            SegmentCommand seg;
            if (lc.cmdsize < sizeof(seg)) return -LINUX_ENOEXEC;
            memcpy(&seg, cursor, sizeof(seg));
            if (seg.vmsize && seg.initprot) {
                const uint64_t mask = 16383;
                if (seg.initprot & ~(VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE) ||
                    (seg.vmaddr & mask) || seg.vmaddr < previous_end ||
                    seg.vmsize > INT64_MAX - mask || seg.vmaddr > INT64_MAX - mask - seg.vmsize ||
                    seg.filesize > seg.vmsize || !in_file(seg.fileoff, seg.filesize, size))
                    return -LINUX_ENOEXEC;
                size_t j = plan->region_count++;
                unsigned access = (seg.initprot & VM_PROT_READ ? GUEST_READ : 0) |
                                  (seg.initprot & VM_PROT_WRITE ? GUEST_WRITE : 0) |
                                  (seg.initprot & VM_PROT_EXECUTE ? GUEST_EXEC : 0);
                plan->regions[j] = (GuestRegion){.start = {seg.vmaddr}, .size = seg.vmsize, .permissions = access};
                plan->file_segments[j] = (struct ElfFileSegment){offset + seg.fileoff, seg.filesize};
                previous_end = (seg.vmaddr + seg.vmsize + mask) & ~mask;
                if (!seg.fileoff && seg.filesize >= sizeof(header) + header.sizeofcmds) {
                    plan->phdr.value = seg.vmaddr;
                    have_header = 1;
                }
            }
        } else if (lc.cmd == 0x1b) { // LC_UUID
            if (lc.cmdsize != sizeof(lc) + 16) return -LINUX_ENOEXEC;
            if (executable) memcpy(executable->uuid, cursor + sizeof(lc), sizeof(executable->uuid));
        } else if (lc.cmd == LC_BUILD_VERSION && executable) {
            if (lc.cmdsize < 24 || word(cursor + 20) > (lc.cmdsize - 24) / 8) return -LINUX_ENOEXEC;
            executable->build_platform = word(cursor + 8);
        } else if (lc.cmd == LC_CODE_SIGNATURE && executable) {
            if (have_signature || lc.cmdsize != 16) return -LINUX_ENOEXEC;
            have_signature = 1;
            uint32_t signature = word(cursor + 8), length = word(cursor + 12);
            if (in_file(signature, length, size))
                code_signature(data + signature, length, offset + signature, executable);
        } else if (lc.cmd == LC_MAIN) {
            EntryCommand entry;
            if (lc.cmdsize < sizeof(entry) || have_entry || type != DARWIN_MH_EXECUTE) return -LINUX_ENOEXEC;
            memcpy(&entry, cursor, sizeof(entry));
            entry_offset = entry.entryoff;
            have_entry = entry_in_file = 1;
        } else if (lc.cmd == LC_UNIXTHREAD) {
            // arm_thread_state64_t places PC after x0..x28, fp, lr and sp.
            const size_t pc_offset = sizeof(lc) + 2 * sizeof(uint32_t) + 32 * sizeof(uint64_t);
            if (lc.cmdsize < pc_offset + sizeof(uint64_t) || have_entry ||
                word(cursor + sizeof(lc)) != ARM_THREAD_STATE64 ||
                word(cursor + sizeof(lc) + sizeof(uint32_t)) != ARM_THREAD_STATE64_COUNT)
                return -LINUX_ENOEXEC;
            memcpy(&plan->entry.value, cursor + pc_offset, sizeof(plan->entry.value));
            have_entry = 1;
        } else if (lc.cmd == LC_LOAD_DYLINKER) {
            DylinkerCommand linker;
            if (lc.cmdsize < sizeof(linker) || plan->interpreter || type != DARWIN_MH_EXECUTE)
                return -LINUX_ENOEXEC;
            memcpy(&linker, cursor, sizeof(linker));
            if (linker.name_offset < sizeof(linker) || linker.name_offset >= lc.cmdsize)
                return -LINUX_ENOEXEC;
            const char *path = (const char *)cursor + linker.name_offset;
            if (*path != '/' || !memchr(path, 0, lc.cmdsize - linker.name_offset))
                return -LINUX_ENOEXEC;
            size_t path_size = strlen(path) + 1;
            plan->interpreter = malloc(path_size);
            if (!plan->interpreter) return -LINUX_ENOMEM;
            memcpy(plan->interpreter, path, path_size);
        }
        cursor += lc.cmdsize;
    }
    if (cursor != end || !have_header || !have_entry || !plan->region_count) return -LINUX_ENOEXEC;
    for (size_t i = 0; i < plan->region_count; ++i) {
        const GuestRegion *segment = &plan->regions[i];
        const struct ElfFileSegment *file_segment = &plan->file_segments[i];
        if (!(segment->permissions & GUEST_EXEC)) continue;
        if (entry_in_file) {
            uint64_t start = file_segment->offset - offset;
            if (entry_offset < start || entry_offset - start >= file_segment->size) continue;
            plan->entry.value = segment->start.value + entry_offset - start;
            return plan->entry.value & 3 ? -LINUX_ENOEXEC : 0;
        }
        if (plan->entry.value >= segment->start.value &&
            plan->entry.value - segment->start.value < file_segment->size)
            return plan->entry.value & 3 ? -LINUX_ENOEXEC : 0;
    }
    return -LINUX_ENOEXEC;
}

static uint64_t push_string(GuestRegion stack, unsigned char *storage, size_t *cursor, const char *prefix, const char *string) {
    size_t prefix_length = strlen(prefix);
    size_t length = strlen(string) + 1;
    if (prefix_length > *cursor || length > *cursor - prefix_length) return 0;
    *cursor -= prefix_length + length;
    char *destination = (char *)storage + *cursor;
    memcpy(destination, prefix, prefix_length);
    memcpy(destination + prefix_length, string, length);
    return stack.start.value + *cursor;
}

int darwin_macho_stack(GuestRegion stack, unsigned char *storage, uint64_t header, int dynamic,
                       const char *path, size_t argc, char *const argv[], size_t envc, char *const envp[],
                       size_t guard_size, const uint64_t random[4], const DarwinExecutable *executable,
                       const uint64_t boot_salt[2], GuestAddress *sp) {
    size_t cursor = (size_t)stack.size;
    const size_t extra = 10 + (size_t)dynamic + (executable->has_cdhash ? 2 : 0);
    const size_t available_words = cursor / sizeof(uint64_t);
    if (extra > available_words || argc > available_words - extra ||
        envc > available_words - extra - argc) return -1;
    const size_t words = argc + envc + extra;
    const size_t table_bytes = words * sizeof(uint64_t);
    uint64_t *table = calloc(words, sizeof(*table));
    if (!table) return -1;
    uint64_t *entry = table;
    if (dynamic) *entry++ = header;
    *entry++ = argc;
    int error = 0;
    for (size_t i = 0; i < argc; ++i)
        if (!(*entry++ = push_string(stack, storage, &cursor, "", argv[i]))) error = -1;
    ++entry; // argv terminator
    for (size_t i = 0; i < envc; ++i)
        if (!(*entry++ = push_string(stack, storage, &cursor, "", envp[i]))) error = -1;
    ++entry; // envp terminator
    char main_stack[76], thread_port[19], ptr_munge[19], stack_guard[19], malloc_entropy[38];
    snprintf(main_stack, sizeof(main_stack), "0x%llx,0x%llx,0x%llx,0x%llx",
             (unsigned long long)(stack.start.value + stack.size), (unsigned long long)stack.size,
             (unsigned long long)(stack.start.value - guard_size), (unsigned long long)(stack.size + guard_size));
    snprintf(thread_port, sizeof(thread_port), "0x%x", (unsigned)DARWIN_THREAD_SELF);
    snprintf(ptr_munge, sizeof(ptr_munge), "0x%llx", (unsigned long long)(random[0] ? random[0] : 1));
    snprintf(stack_guard, sizeof(stack_guard), "0x%llx", (unsigned long long)(random[1] & ~UINT64_C(0xff00)));
    snprintf(malloc_entropy, sizeof(malloc_entropy), "0x%llx,0x%llx",
             (unsigned long long)random[2], (unsigned long long)random[3]);
    const struct { const char *key, *value; } apple[] = {
        {"executable_path=", path}, {"main_stack=", main_stack}, {"th_port=", thread_port},
        {"ptr_munge=", ptr_munge}, {"stack_guard=", stack_guard}, {"malloc_entropy=", malloc_entropy},
    };
    for (size_t i = 0; i < sizeof(apple) / sizeof(apple[0]); ++i)
        if (!(*entry++ = push_string(stack, storage, &cursor, apple[i].key, apple[i].value))) error = -1;
    if (executable->has_cdhash) {
        // Give libmalloc an executable identity salted for this VMIA boot. The hash of the
        // embedded CodeDirectory identifies its bytes without asserting a signing decision.
        Sha256 hash;
        unsigned char digest[SHA256_DIGEST_BYTES];
        sha256_init(&hash);
        sha256_update(&hash, boot_salt, 2 * sizeof(*boot_salt));
        sha256_update(&hash, executable->cdhash, DARWIN_CDHASH_BYTES);
        sha256_final(&hash, digest);
        char cdhash[2 * DARWIN_CDHASH_BYTES + 1], boothash[sizeof(cdhash)];
        for (size_t i = 0; i < DARWIN_CDHASH_BYTES; ++i) {
            snprintf(cdhash + 2 * i, 3, "%02x", (unsigned)executable->cdhash[i]);
            snprintf(boothash + 2 * i, 3, "%02x", (unsigned)digest[i]);
        }
        if (!(*entry++ = push_string(stack, storage, &cursor, "executable_cdhash=", cdhash))) error = -1;
        if (!(*entry++ = push_string(stack, storage, &cursor, "executable_boothash=", boothash))) error = -1;
    }
    if (!error && table_bytes <= cursor) {
        sp->value = stack.start.value + ((cursor - table_bytes) & ~(size_t)15);
        memcpy(storage + (sp->value - stack.start.value), table, table_bytes);
    } else {
        error = -1;
    }
    free(table);
    return error;
}
