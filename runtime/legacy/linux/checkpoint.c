#define _GNU_SOURCE
#include "checkpoint.h"
#include "../core/mm.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

/* Local little-endian format tied to an ISA, page size and bundle.
 * The fixed header is followed by a variable XSAVE stream and region records. */
static const char checkpoint_magic[8] = {'V', 'M', 'I', 'A', 'C', 'K', 'P', 'T'};
enum { CHECKPOINT_VERSION = 4 };

typedef struct {
    char magic[8];
    uint32_t version, machine, page_size, region_count;
    LinuxBundleIdentity bundle;
    uint64_t arena, image_base, brk;
    LinuxCheckpointState state;
} CheckpointHeader;

typedef struct {
    uint64_t start, size;
    uint32_t permissions, reserved;
} CheckpointRegion;

#define DISK_HEADER_SIZE offsetof(CheckpointHeader, state.xsave.data)

static uint64_t payload_start(uint32_t xsave_size, uint32_t count, size_t page) {
    uint64_t end = DISK_HEADER_SIZE + (uint64_t)xsave_size + (uint64_t)count * sizeof(CheckpointRegion);
    return (end + page - 1) & ~(uint64_t)(page - 1);
}

static int write_all(int fd, const void *buffer, size_t size) {
    const unsigned char *next = buffer;
    while (size) {
        ssize_t count = write(fd, next, size);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count < 0 ? -errno : -EIO;
        next += count;
        size -= (size_t)count;
    }
    return 0;
}

static int read_at(int fd, void *buffer, size_t size, uint64_t offset) {
    unsigned char *next = buffer;
    while (size) {
        ssize_t count = pread(fd, next, size, (off_t)offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count < 0 ? -errno : -EINVAL;
        next += count;
        size -= (size_t)count;
        offset += (uint64_t)count;
    }
    return 0;
}

static int valid_register_addresses(const GuestMemory *memory, const LinuxGuestRegisters *registers) {
    uint64_t sp = linux_registers_sp(registers);
    /* A stack pointer can sit directly at the top of its mapping. */
    return sp && guest_memory_prefix(memory, (GuestAddress){sp - 1}, 1, GUEST_WRITE) &&
           guest_memory_prefix(memory, (GuestAddress){registers->pc}, 1, GUEST_EXEC) &&
           (!registers->tls || guest_memory_prefix(memory, (GuestAddress){registers->tls}, 1, 0));
}

static int write_region_record(int fd, const GuestRegion *region) {
    CheckpointRegion record = {.start = region->start.value, .size = region->size,
                               .permissions = region->permissions};
    return write_all(fd, &record, sizeof(record));
}

static int save_region(int fd, const GuestRegion *region) {
    void *address = (void *)(uintptr_t)region->start.value;
    int prot = (int)mm_linux_prot_from_perms(region->permissions);
    if (!(prot & PROT_READ) && mprotect(address, region->size, prot | PROT_READ)) return -errno;
    int error = write_all(fd, address, region->size);
    if (!(prot & PROT_READ) && mprotect(address, region->size, prot) && !error) error = -errno;
    return error;
}

int linux_checkpoint_save(const char *path, GuestMachine machine, const LinuxBundleIdentity *bundle,
                          uintptr_t arena, const LinuxMemory *memory, const LinuxCheckpointState *state) {
    const GuestMemory *guest = &memory->guest;
    if (!valid_register_addresses(guest, &state->registers)) return -ENOTSUP;
    for (size_t i = 0; i < guest->region_count; ++i) {
        if (guest->regions[i].flags != GUEST_MAP_ANONYMOUS) return -ENOTSUP;
    }
    CheckpointHeader header = {.version = CHECKPOINT_VERSION, .machine = machine,
        .page_size = (uint32_t)guest->page_size, .region_count = (uint32_t)guest->region_count,
        .bundle = *bundle, .arena = arena, .image_base = memory->base, .brk = memory->brk, .state = *state};
    memcpy(header.magic, checkpoint_magic, sizeof(header.magic));

    const char *slash = strrchr(path, '/');
    size_t directory = slash ? (size_t)(slash - path) + 1 : 0;
    static const char name[] = ".vmia-checkpoint.XXXXXX";
    if (!path[directory] || directory > KERNEL_VFS_PATH_MAX - sizeof(name)) return -EINVAL;
    char temporary[KERNEL_VFS_PATH_MAX];
    memcpy(temporary, path, directory);
    memcpy(temporary + directory, name, sizeof(name));
    int fd = mkstemp(temporary);
    if (fd < 0) return -errno;
    int error = fchmod(fd, S_IRUSR | S_IWUSR) ? -errno : 0;
    if (!error) error = write_all(fd, &header, DISK_HEADER_SIZE);
    if (!error) error = write_all(fd, state->xsave.data, state->xsave.size);
    for (size_t i = 0; !error && i < guest->region_count; ++i) error = write_region_record(fd, &guest->regions[i]);
    if (!error && lseek(fd, (off_t)payload_start(state->xsave.size, header.region_count, guest->page_size), SEEK_SET) < 0)
        error = -errno;
    for (size_t i = 0; !error && i < guest->region_count; ++i) error = save_region(fd, &guest->regions[i]);
    if (!error && fsync(fd)) error = -errno;
    if (close(fd) && !error) error = -errno;
    if (!error && link(temporary, path)) error = -errno;
    unlink(temporary);
    return error;
}

static int validate_header(const CheckpointHeader *h, GuestMachine machine,
                           const LinuxBundleIdentity *bundle, size_t page) {
    if (memcmp(h->magic, checkpoint_magic, sizeof(h->magic)) ||
        h->version != CHECKPOINT_VERSION ||
        h->machine != (uint32_t)machine || h->page_size != page ||
        memcmp(&h->bundle, bundle, sizeof(*bundle))) return -EINVAL;
    if (!h->arena || (h->arena & (LINUX_GUEST_ARENA_SIZE - 1)) || h->arena > UINTPTR_MAX - LINUX_GUEST_ARENA_SIZE ||
        (h->image_base != h->arena && h->image_base != h->arena + LINUX_GUEST_IMAGE_SIZE) ||
        h->brk < h->image_base + page || h->brk > h->image_base + LINUX_GUEST_HEAP_SIZE ||
        !h->region_count || h->region_count >= LINUX_GUEST_IMAGE_SIZE / page ||
        h->state.umask > 0777 || h->state.stdio_mask > 7 || h->state.cmdline_len > sizeof(h->state.cmdline) ||
        (h->state.cmdline_len && h->state.cmdline[h->state.cmdline_len - 1]) ||
        !memchr(h->state.exe_path, 0, sizeof(h->state.exe_path)) || h->state.exe_path[0] != '/' ||
        !memchr(h->state.cwd, 0, sizeof(h->state.cwd)) || h->state.cwd[0] != '/' ||
        !memchr(h->state.state_path, 0, sizeof(h->state.state_path))) return -EINVAL;
    return 0;
}

bool linux_checkpoint_can_map(int fd) {
    // Include mappings which the guest may make executable later with mprotect.
    struct statvfs fs;
    return !fstatvfs(fd, &fs) && !(fs.f_flag & ST_NOEXEC);
}

int linux_checkpoint_restore_region(int fd, uint64_t offset, GuestRegion region, bool lazy, LinuxMemory *memory) {
    if (lazy) return linux_memory_map_snapshot(memory, region, fd, offset);
    uint64_t start = region.start.value, size = region.size;
    int64_t mapped = linux_memory_map(memory, (uint64_t[6]){start, size, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE}, -1, NULL, 0, 0);
    if (mapped < 0) return (int)mapped;
    char *address = (char *)(uintptr_t)start;
    int error = read_at(fd, address, size, offset);
    if (error) return error;
    if (region.permissions & GUEST_EXEC) __builtin___clear_cache(address, address + size);
    return (int)linux_memory_protect(memory, start, size, mm_linux_prot_from_perms(region.permissions));
}

static int load_regions(int fd, const CheckpointHeader *header, uint64_t length, bool lazy, LinuxMemory *memory) {
    uint64_t end = memory->base + LINUX_GUEST_IMAGE_SIZE;
    uint64_t previous_end = memory->base + memory->guest.page_size;
    uint64_t alignment = memory->guest.page_size - 1;
    uint64_t descriptor = DISK_HEADER_SIZE + (uint64_t)header->state.xsave.size;
    uint64_t data = payload_start(header->state.xsave.size, header->region_count, memory->guest.page_size);
    if (data > length) return -EINVAL;
    for (uint32_t i = 0; i < header->region_count; ++i) {
        CheckpointRegion r;
        if (sizeof(r) > length - descriptor) return -EINVAL;
        int error = read_at(fd, &r, sizeof(r), descriptor);
        if (error) return error;
        descriptor += sizeof(r);
        if (!r.size || r.size > length - data || r.start < previous_end ||
            r.start >= end || r.size > end - r.start || ((r.start | r.size) & alignment) || r.reserved ||
            r.permissions & ~(GUEST_READ | GUEST_WRITE | GUEST_EXEC)) return -EINVAL;
        previous_end = r.start + r.size;
        GuestRegion region = {.start = {r.start}, .size = r.size, .permissions = r.permissions,
                              .flags = GUEST_MAP_ANONYMOUS};
        error = linux_checkpoint_restore_region(fd, data, region, lazy, memory);
        if (error) return error;
        data += r.size;
    }
    return data == length ? 0 : -EINVAL;
}

int linux_checkpoint_load(const char *path, GuestMachine machine, const LinuxBundleIdentity *bundle,
                          size_t page, bool eager, uintptr_t *arena, LinuxMemory *memory,
                          LinuxCheckpointState *state) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -errno;
    struct stat file;
    CheckpointHeader h = {0};
    int error = fstat(fd, &file) ? -errno : 0;
    if (!error && (!S_ISREG(file.st_mode) || file.st_size < (off_t)DISK_HEADER_SIZE ||
        (uint64_t)file.st_size > payload_start(LINUX_XSAVE_LIMIT, LINUX_GUEST_IMAGE_SIZE / page, page) +
            LINUX_GUEST_IMAGE_SIZE)) error = -EINVAL;
    if (!error) error = read_at(fd, &h, DISK_HEADER_SIZE, 0);
    if (!error && h.version != CHECKPOINT_VERSION) {
        fprintf(stderr, "vmia: unsupported Linux checkpoint format version %u\n", h.version);
        error = -EINVAL;
    }
    if (!error) error = validate_header(&h, machine, bundle, page);
    if (!error && h.state.xsave.size > LINUX_XSAVE_LIMIT) error = -EINVAL;
    if (!error && h.state.xsave.size) {
        h.state.xsave.data = malloc(h.state.xsave.size);
        error = h.state.xsave.data ? read_at(fd, h.state.xsave.data, h.state.xsave.size, DISK_HEADER_SIZE) : -ENOMEM;
    }
    if (!error) error = linux_xsave_prepare(&h.state.registers, &h.state.xsave);
    if (!error) error = linux_memory_reserve_at(h.arena);
    if (!error) {
        LinuxMemory candidate;
        linux_memory_init(&candidate, h.image_base, page);
        candidate.brk = h.brk;
        bool lazy = !eager && linux_checkpoint_can_map(fd);
        error = load_regions(fd, &h, (uint64_t)file.st_size, lazy, &candidate);
        if (!error && !valid_register_addresses(&candidate.guest, &h.state.registers)) error = -EINVAL;
        if (error) {
            munmap((void *)(uintptr_t)h.arena, LINUX_GUEST_ARENA_SIZE);
            mm_clear_regions(&candidate.guest);
        } else {
            *memory = candidate;
            *arena = h.arena;
            *state = h.state;
        }
    }
    if (error) linux_xsave_clear(&h.state.xsave);
    close(fd);
    return error;
}
