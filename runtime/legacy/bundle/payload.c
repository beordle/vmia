#define _POSIX_C_SOURCE 200809L

#include "payload.h"
#include "windows_pack.h"
#include "tar.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#define PATH_LITERAL(x) L##x
#define path_eq(a, b) (!wcscmp((a), (b)))
#define path_seek _fseeki64
#define path_tell _ftelli64
#define path_open _wfopen
#define path_remove _wremove
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#define PATH_LITERAL(x) x
#define path_eq(a, b) (!strcmp((a), (b)))
#define path_seek fseeko
#define path_tell ftello
#define path_open fopen
#define path_remove remove
#endif

enum { FOOTER_SIZE = 32 };
static const unsigned char magic[8] = "VMIAFS1";
static const volatile unsigned char template_tag[] = "VMIA-rootfs-compile-template-v1";

static uint64_t read_le(const unsigned char *bytes, size_t count) {
    uint64_t value = 0;
    while (count) value = (value << 8) | bytes[--count];
    return value;
}

static void write_le(unsigned char *bytes, uint64_t value, size_t count) {
    for (size_t i = 0; i < count; ++i, value >>= 8) bytes[i] = (unsigned char)value;
}

int vmia_payload_find(const unsigned char *file, size_t size, VmPayload *payload) {
    if (size < FOOTER_SIZE) return 0;
    const unsigned char *footer = file + size - FOOTER_SIZE;
    if (memcmp(footer, magic, sizeof(magic))) return 0;
    uint64_t start = read_le(footer + 8, 8), length = read_le(footer + 16, 8);
    unsigned kind = (unsigned)read_le(footer + 24, 4), machine = (unsigned)read_le(footer + 28, 2);
    if (start < 64 || start > size - FOOTER_SIZE || !length || length != size - FOOTER_SIZE - start ||
        (kind != VM_PAYLOAD_TAR && kind != VM_PAYLOAD_WINDOWS) ||
        (machine != VM_MACHINE_X86_64 && machine != VM_MACHINE_AARCH64) || read_le(footer + 30, 2)) return -1;
    *payload = (VmPayload){file + start, (size_t)length, (size_t)start, kind, machine};
    return 1;
}

static unsigned elf_machine(const unsigned char *bytes, size_t size) {
    if (size < 64 || memcmp(bytes, "\177ELF\002\001\001", 7)) return 0;
    unsigned machine = (unsigned)read_le(bytes + 18, 2);
    return machine == VM_MACHINE_X86_64 || machine == VM_MACHINE_AARCH64 ? machine : 0;
}

static unsigned template_kind(const unsigned char *bytes, size_t size, unsigned *machine) {
    unsigned kind = VM_PAYLOAD_TAR;
    *machine = elf_machine(bytes, size);
    if (!*machine) {
        if (size < 64 || memcmp(bytes, "MZ", 2)) return 0;
        size_t pe = (size_t)read_le(bytes + 60, 4);
        if (pe > size - 6 || memcmp(bytes + pe, "PE\0\0", 4) || read_le(bytes + pe + 4, 2) != 0x8664)
            return 0;
        *machine = VM_MACHINE_X86_64;
        kind = VM_PAYLOAD_WINDOWS;
    }
    const unsigned char *end = bytes + size;
    while ((size_t)(end - bytes) >= sizeof(template_tag)) {
        const unsigned char *match = memchr(bytes, template_tag[0], (size_t)(end - bytes) - sizeof(template_tag) + 1);
        if (!match) break;
        size_t i = 0;
        while (i < sizeof(template_tag) && match[i] == template_tag[i]) ++i;
        if (i == sizeof(template_tag)) return kind;
        bytes = match + 1;
    }
    return 0;
}

static const unsigned char *packed_record(const unsigned char *bytes, size_t count, const char *path) {
    size_t low = 0, high = count;
    while (low < high) {
        size_t index = low + (high - low) / 2;
        const unsigned char *record = bytes + 24 + 24 * index;
        int order = strcmp(path, (const char *)bytes + read_le(record, 8));
        if (order == 0) return record;
        if (order > 0) low = index + 1;
        else high = index;
    }
    return NULL;
}

static unsigned packed_shell_machine(const unsigned char *bytes, size_t size) {
    if (size < 24) return 0;
    int typed = !memcmp(bytes, VM_WINDOWS_PACK_V2, 8);
    if (!typed && memcmp(bytes, VM_WINDOWS_PACK_V1, 8)) return 0;
    uint64_t count = read_le(bytes + 8, 8), strings_end = read_le(bytes + 16, 8);
    if (count > (size - 24) / 24 || strings_end < 24 + 24 * count || strings_end > size) return 0;
    unsigned machine = 0;
    const char *previous = NULL;
    for (size_t i = 0; i < count; ++i) {
        const unsigned char *record = bytes + 24 + 24 * i;
        uint64_t name = read_le(record, 8), offset = read_le(record + 8, 8), length = read_le(record + 16, 8);
        int link = typed && (length & VM_WINDOWS_PACK_LINK);
        if (link) length &= ~VM_WINDOWS_PACK_LINK;
        if (name < 24 + 24 * count || name >= strings_end || offset < strings_end ||
            offset > size || length > size - offset ||
            (link && (length < 2 || length > 4096 || bytes[offset + length - 1] ||
                   memchr(bytes + offset, 0, (size_t)length - 1)))) return 0;
        const char *path = (const char *)(bytes + name);
        size_t room = (size_t)(strings_end - name);
        if (*path != '/' || !memchr(path, 0, room < 4096 ? room : 4096) ||
            (previous && strcmp(previous, path) >= 0)) return 0;
        if (!typed && !strcmp(path, "/bin/sh")) machine = elf_machine(bytes + offset, (size_t)length);
        previous = path;
    }
    if (!typed) return machine;
    char path[4096] = "/bin/sh";
    for (unsigned links = 0; links <= 40; ++links) {
        char *tail = path + 1;
        for (;;) {
            tail = strchr(tail, '/');
            if (tail) *tail = 0;
            const unsigned char *record = packed_record(bytes, (size_t)count, path);
            if (!record) {
                if (!tail) return 0;
                *tail++ = '/';
                continue;
            }
            uint64_t length = read_le(record + 16, 8);
            const unsigned char *data = bytes + read_le(record + 8, 8);
            if (!(length & VM_WINDOWS_PACK_LINK)) return tail ? 0 : elf_machine(data, (size_t)length);
            char target[sizeof(path)];
            size_t target_length = (size_t)(length & ~VM_WINDOWS_PACK_LINK) - 1;
            size_t suffix_length = tail ? strlen(tail + 1) + 1 : 0;
            if (target_length + suffix_length >= sizeof(target)) return 0;
            memcpy(target, data, target_length + 1);
            if (tail) {
                *tail = '/';
                memcpy(target + target_length, tail, suffix_length + 1);
                *tail = 0;
            }
            if (vmia_tar_link_path(path, sizeof(path), target)) return 0;
            break;
        }
    }
    return 0;
}

static const unsigned char *linked_windows_pack(const unsigned char *bytes, size_t *size) {
    if (*size < 64 || memcmp(bytes, "MZ", 2)) return NULL;
    size_t pe = (size_t)read_le(bytes + 60, 4);
    if (pe > *size - 24 || memcmp(bytes + pe, "PE\0\0", 4)) return NULL;
    size_t count = (size_t)read_le(bytes + pe + 6, 2);
    size_t optional = (size_t)read_le(bytes + pe + 20, 2);
    if (optional > *size - pe - 24) return NULL;
    size_t first = pe + 24 + optional;
    if (count > (*size - first) / 40) return NULL;
    for (size_t i = 0; i < count; ++i) {
        const unsigned char *section = bytes + first + 40 * i;
        if (memcmp(section, ".vmia\0\0\0", 8)) continue;
        size_t virtual_size = (size_t)read_le(section + 8, 4);
        size_t raw_size = (size_t)read_le(section + 16, 4);
        size_t offset = (size_t)read_le(section + 20, 4);
        if (offset > *size || raw_size > *size - offset) return NULL;
        *size = virtual_size < raw_size ? virtual_size : raw_size;
        return bytes + offset;
    }
    return NULL;
}

static unsigned tar_shell_machine(const VmTar *tar) {
    const VmTarEntry *shell = vmia_tar_resolve(tar, "bin/sh");
    if (!shell || shell->type != VM_TAR_FILE || !(shell->mode & 0111)) return 0;
    return elf_machine(shell->data, shell->size);
}

typedef struct {
    const VmTarEntry *file;
    char name[260];
} PackEntry;

static int compare_pack_entries(const void *a, const void *b) {
    return strcmp(((const PackEntry *)a)->name, ((const PackEntry *)b)->name);
}

static unsigned char *build_windows_pack(const VmTar *tar, size_t *bytes) {
    PackEntry *entries = calloc(tar->count, sizeof(*entries));
    size_t *offsets = calloc(tar->count, sizeof(*offsets));
    unsigned char *pack = NULL;
    if (!entries || !offsets) goto done;
    size_t count = 0, strings = 0, contents = 0;
    for (size_t i = 1; i < tar->count; ++i) {
        const VmTarEntry *entry = &tar->entries[i];
        const VmTarEntry *file = entry;
        int length = snprintf(entries[count].name, sizeof(entries[count].name), "/%s%s",
                              entry->path, file->type == VM_TAR_DIR ? "/" : "");
        if (length < 0 || (size_t)length >= sizeof(entries[count].name) ||
            (size_t)length + 1 > SIZE_MAX - strings) goto done;
        strings += (size_t)length + 1;
        if (file->type != VM_TAR_DIR) {
            size_t index = (size_t)(file - tar->entries);
            size_t length = file->type == VM_TAR_SYMLINK ? strlen(file->link) + 1 : file->size;
            if (!offsets[index]) {
                if (length >= SIZE_MAX - contents) goto done;
                offsets[index] = contents + 1;
                contents += length;
            }
            entries[count].file = file;
        }
        ++count;
    }
    qsort(entries, count, sizeof(*entries), compare_pack_entries);
    if (count > (SIZE_MAX - 24) / 24 || strings > SIZE_MAX - (24 + 24 * count)) goto done;
    size_t name_offset = 24 + 24 * count;
    size_t data_offset = name_offset + strings;
    if (contents > SIZE_MAX - data_offset) goto done;
    *bytes = data_offset + contents;
    pack = malloc(*bytes);
    if (!pack) goto done;
    memcpy(pack, VM_WINDOWS_PACK_V2, 8);
    write_le(pack + 8, count, 8);
    write_le(pack + 16, data_offset, 8);
    for (size_t i = 0; i < count; ++i) {
        const PackEntry *entry = &entries[i];
        size_t offset = data_offset, size = 0, length = strlen(entry->name) + 1;
        if (entry->file) {
            offset += offsets[entry->file - tar->entries] - 1;
            size = entry->file->type == VM_TAR_SYMLINK ?
                   (strlen(entry->file->link) + 1) | VM_WINDOWS_PACK_LINK : entry->file->size;
        }
        unsigned char *record = pack + 24 + 24 * i;
        write_le(record, name_offset, 8);
        write_le(record + 8, offset, 8);
        write_le(record + 16, size, 8);
        memcpy(pack + name_offset, entry->name, length);
        name_offset += length;
    }
    for (size_t i = 1; i < tar->count; ++i) {
        if (!offsets[i]) continue;
        const VmTarEntry *entry = &tar->entries[i];
        unsigned char *out = pack + data_offset + offsets[i] - 1;
        if (entry->type == VM_TAR_SYMLINK) memcpy(out, entry->link, strlen(entry->link) + 1);
        else memcpy(out, entry->data, entry->size);
    }
done:
    free(offsets);
    free(entries);
    return pack;
}

static unsigned char *read_file(const VmPath *name, size_t *size) {
    FILE *stream = path_open(name, PATH_LITERAL("rb"));
    if (!stream) return NULL;
    unsigned char *bytes = NULL;
    if (!path_seek(stream, 0, SEEK_END)) {
        int64_t length = path_tell(stream);
        if (length > 0 && (uint64_t)length <= SIZE_MAX && !path_seek(stream, 0, SEEK_SET)) {
            *size = (size_t)length;
            bytes = malloc(*size);
            if (bytes && fread(bytes, 1, *size, stream) != *size) {
                free(bytes);
                bytes = NULL;
            }
        }
    }
    fclose(stream);
    return bytes;
}

static FILE *stage_output(const VmPath *path, VmPath **temp) {
    enum { SUFFIX_ROOM = 64 };
#ifdef _WIN32
    size_t length = wcslen(path);
#else
    size_t length = strlen(path);
#endif
    if (length > SIZE_MAX / sizeof(VmPath) - SUFFIX_ROOM) return NULL;
    VmPath *staged = malloc((length + SUFFIX_ROOM) * sizeof(*staged));
    if (!staged) return NULL;
    memcpy(staged, path, length * sizeof(*staged));
#ifdef _WIN32
    swprintf(staged + length, SUFFIX_ROOM, L".vmia-%lu-%llu.tmp",
             (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64());
    HANDLE handle = CreateFileW(staged, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE) { free(staged); return NULL; }
    int fd = _open_osfhandle((intptr_t)handle, _O_WRONLY | _O_BINARY);
    if (fd < 0) { CloseHandle(handle); path_remove(staged); free(staged); return NULL; }
    FILE *stream = _fdopen(fd, "wb");
    if (!stream) _close(fd);
#else
    memcpy(staged + length, ".vmia-XXXXXX", sizeof(".vmia-XXXXXX"));
    int fd = mkstemp(staged);
    if (fd < 0) { free(staged); return NULL; }
    mode_t mask = umask(0);
    umask(mask);
    FILE *stream = !fchmod(fd, 0755 & ~mask) ? fdopen(fd, "wb") : NULL;
    if (!stream) close(fd);
#endif
    if (!stream) { path_remove(staged); free(staged); return NULL; }
    *temp = staged;
    return stream;
}

static int publish_output(const VmPath *temp, const VmPath *path) {
#ifdef _WIN32
    return MoveFileW(temp, path) ? 0 : -1;
#else
    return link(temp, path);
#endif
}

int vmia_compile(int argc, VmPath **argv, const VmPath *self) {
    const VmPath *input = NULL, *template = self, *output = NULL;
    for (int i = 0; i + 1 < argc; i += 2) {
        if (path_eq(argv[i], PATH_LITERAL("--rootfs")) && !input) input = argv[i + 1];
        else if (path_eq(argv[i], PATH_LITERAL("--template")) && template == self) template = argv[i + 1];
        else if ((path_eq(argv[i], PATH_LITERAL("--output")) || path_eq(argv[i], PATH_LITERAL("-o"))) && !output)
            output = argv[i + 1];
        else { input = NULL; break; }
    }
    if (!input || !output || (argc & 1)) {
        fprintf(stderr, "Usage: vmia compile [--template VMIA_ELF_OR_EXE] --rootfs PAYLOAD -o NEW_FILE\n");
        return 2;
    }
    size_t base_size, payload_size;
    unsigned char *base = read_file(template, &base_size), *payload = NULL, *converted = NULL;
    int result = 1;
    if (!base) { fputs("vmia: cannot read executable template\n", stderr); goto done; }
    VmPayload existing;
    int has_footer = vmia_payload_find(base, base_size, &existing);
    if (has_footer < 0) { fputs("vmia: invalid template footer\n", stderr); goto done; }
    if (has_footer) base_size = existing.base_size;
    unsigned machine, kind = template_kind(base, base_size, &machine);
    if (!kind) { fputs("vmia: supply a VMIA Linux ELF or Windows EXE built with compile support\n", stderr); goto done; }
    payload = read_file(input, &payload_size);
    if (!payload) { fputs("vmia: cannot read rootfs payload\n", stderr); goto done; }
    const unsigned char *rootfs = payload;
    VmPayload input_bundle;
    int bundled = vmia_payload_find(payload, payload_size, &input_bundle);
    if (bundled < 0) {
        fputs("vmia: invalid source bundle footer\n", stderr);
        goto done;
    }
    if (bundled) {
        rootfs = input_bundle.bytes;
        payload_size = input_bundle.size;
    } else if (kind == VM_PAYLOAD_WINDOWS) {
        const unsigned char *linked = linked_windows_pack(payload, &payload_size);
        if (linked) rootfs = linked;
    }
    unsigned guest = 0;
    if (kind == VM_PAYLOAD_WINDOWS && payload_size >= 8 &&
        (!memcmp(rootfs, VM_WINDOWS_PACK_V1, 8) || !memcmp(rootfs, VM_WINDOWS_PACK_V2, 8))) {
        guest = packed_shell_machine(rootfs, payload_size);
    } else {
        VmTar archive;
        if (!vmia_tar_open(rootfs, payload_size, NULL, &archive)) {
            guest = tar_shell_machine(&archive);
            if (kind == VM_PAYLOAD_WINDOWS && guest == machine) {
                converted = build_windows_pack(&archive, &payload_size);
                rootfs = converted;
            }
            vmia_tar_close(&archive);
            if (!rootfs) { fputs("vmia: cannot build Windows rootfs pack\n", stderr); goto done; }
        }
    }
    if (guest != machine) {
        fprintf(stderr, "vmia: expected an uncompressed %s with /bin/sh for %s\n",
                kind == VM_PAYLOAD_TAR ? "ustar archive" : "ustar archive or Windows rootfs pack",
                machine == VM_MACHINE_AARCH64 ? "arm64" : "x86_64");
        goto done;
    }
    unsigned char footer[FOOTER_SIZE] = {0};
    memcpy(footer, magic, sizeof(magic));
    write_le(footer + 8, base_size, 8);
    write_le(footer + 16, payload_size, 8);
    write_le(footer + 24, kind, 4);
    write_le(footer + 28, machine, 2);
    VmPath *temp;
    FILE *stream = stage_output(output, &temp);
    if (!stream) { fputs("vmia: cannot create output in the destination directory\n", stderr); goto done; }
    int ok = fwrite(base, 1, base_size, stream) == base_size &&
             fwrite(rootfs, 1, payload_size, stream) == payload_size &&
             fwrite(footer, 1, sizeof(footer), stream) == sizeof(footer);
    if (fclose(stream) || !ok) {
        fputs("vmia: cannot write complete output\n", stderr);
    } else if (publish_output(temp, output)) {
        fputs("vmia: cannot publish output; choose a new writable file\n", stderr);
    } else {
        result = 0;
    }
    path_remove(temp);
    free(temp);
done:
    free(converted);
    free(payload);
    free(base);
    return result;
}
