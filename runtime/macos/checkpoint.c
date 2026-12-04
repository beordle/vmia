#include "checkpoint.h"
#include "../core/mm.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* Same-host ARM64 snapshot. Only architectural guest state and bytes at
 * guest virtual addresses are recorded. The worker rebuilds its code banks. */
static const char magic[8] = {'V', 'M', 'I', 'A', 'D', 'C', 'P', '1'};

typedef struct {
    uint64_t start, size;
    uint32_t permissions, flags;
} RegionRecord;

typedef struct {
    char magic[8];
    uint32_t page_size, regions;
    uint64_t arena;
    DarwinCheckpointIdentity elf;
    DarwinCheckpointState state;
    RegionRecord stack;
} CheckpointHeader;

enum { MAX_REGIONS = 65536 };
static const uint64_t arena_candidates[] = {UINT64_C(0x8000000000), UINT64_C(0x800000000)};
static const uint64_t arena_size = UINT64_C(2) << 30;
static uint64_t arena_base, arena_next;

static int reserve_at(uint64_t base) {
    mach_vm_address_t address = base;
    // With no OVERWRITE flag, the reservation fails on an occupied range.
    if (mach_vm_allocate(mach_task_self(), &address, arena_size, VM_FLAGS_FIXED) != KERN_SUCCESS)
        return EADDRINUSE;
    if (mprotect((void *)(uintptr_t)address, arena_size, PROT_NONE)) {
        int error = errno;
        mach_vm_deallocate(mach_task_self(), address, arena_size);
        return error;
    }
    arena_base = arena_next = base;
    return 0;
}

int darwin_checkpoint_reserve(void) {
    for (size_t i = 0; i < sizeof(arena_candidates) / sizeof(*arena_candidates); ++i) {
        int error = reserve_at(arena_candidates[i]);
        if (error != EADDRINUSE) return error;
    }
    return EADDRINUSE;
}

int darwin_checkpoint_arena_active(void) { return arena_base != 0; }

int darwin_checkpoint_contains(uint64_t address, uint64_t size) {
    return arena_base && address >= arena_base && address < arena_base + arena_size &&
           size && size <= arena_base + arena_size - address;
}

void *darwin_checkpoint_allocate(size_t size, int protection) {
    if (!darwin_checkpoint_contains(arena_next, size)) { errno = ENOMEM; return MAP_FAILED; }
    void *address = (void *)(uintptr_t)arena_next;
    if (protection != PROT_NONE && mprotect(address, size, protection)) return MAP_FAILED;
    arena_next += size;
    return address;
}

void darwin_checkpoint_extend(uint64_t end) {
    if (end > arena_next) arena_next = end;
}

int darwin_checkpoint_identity(int elf, DarwinCheckpointIdentity *identity) {
    struct stat st;
    if (fstat(elf, &st)) return errno;
    if (!S_ISREG(st.st_mode) || st.st_size <= 0) return EINVAL;
    *identity = (DarwinCheckpointIdentity){st.st_dev, st.st_ino, (uint64_t)st.st_size,
        st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec, st.st_ctimespec.tv_sec, st.st_ctimespec.tv_nsec};
    return 0;
}

static int transfer(int fd, void *buffer, size_t length, int writing) {
    unsigned char *bytes = buffer;
    while (length) {
        size_t chunk = length < (1 << 20) ? length : (1 << 20);
        ssize_t amount = writing ? write(fd, bytes, chunk) : read(fd, bytes, chunk);
        if (amount < 0 && errno == EINTR) continue;
        if (amount <= 0) return amount < 0 ? errno : EIO;
        bytes += amount;
        length -= (size_t)amount;
    }
    return 0;
}

static int host_protection(unsigned permissions) {
    return (permissions & (GUEST_READ | GUEST_EXEC) ? PROT_READ : 0) |
           (permissions & GUEST_WRITE ? PROT_WRITE : 0);
}

static RegionRecord record_for(GuestRegion region) {
    return (RegionRecord){region.start.value, region.size, region.permissions, region.flags};
}

static int save_region(int fd, GuestRegion region) {
    void *bytes = (void *)(uintptr_t)region.start.value;
    int prot = host_protection(region.permissions);
    if (!(prot & PROT_READ) && mprotect(bytes, region.size, prot | PROT_READ)) return errno;
    int error = transfer(fd, bytes, region.size, 1);
    if (!(prot & PROT_READ) && mprotect(bytes, region.size, prot) && !error) error = errno;
    return error;
}

static int valid_region(RegionRecord region, size_t page) {
    return darwin_checkpoint_contains(region.start, region.size) && !((region.start | region.size) & (page - 1)) &&
           !(region.permissions & ~(GUEST_READ | GUEST_WRITE | GUEST_EXEC)) &&
           (region.flags == 0 || region.flags == GUEST_MAP_ANONYMOUS);
}

static int valid_state(const GuestMemory *memory, const DarwinCheckpointState *state) {
    const AArch64GuestRegisters *registers = &state->registers;
    if (state->stdio_mask > 7 || state->umask > 0777 || !registers->sp || (registers->sp & 15) ||
        (registers->pc & 3) || (registers->pstate & ~UINT64_C(0xf0000000)) ||
        state->cmdline_len > sizeof(state->cmdline) ||
        (state->cmdline_len && state->cmdline[state->cmdline_len - 1]) ||
        !memchr(state->exe_path, 0, sizeof(state->exe_path)) ||
        !darwin_checkpoint_contains(state->image_base, state->image_size) ||
        state->brk != state->image_base + state->image_size) return 0;
    return guest_memory_prefix(memory, (GuestAddress){registers->pc}, 4, GUEST_EXEC) == 4 &&
           guest_memory_prefix(memory, (GuestAddress){registers->sp - 1}, 1, GUEST_WRITE) == 1 &&
           (!registers->tls || guest_memory_prefix(memory, (GuestAddress){registers->tls}, 1, 0) == 1) &&
           (!state->vdso || guest_memory_prefix(memory, (GuestAddress){state->vdso}, memory->page_size,
                                                GUEST_READ | GUEST_EXEC) == memory->page_size);
}

int darwin_checkpoint_save(int fd, const DarwinCheckpointIdentity *identity,
                           const GuestMemory *memory, const DarwinCheckpointState *state) {
    RegionRecord stack = record_for(memory->stack);
    if (memory->host_view || !memory->region_count || memory->region_count > MAX_REGIONS ||
        !valid_region(stack, memory->page_size) || !valid_state(memory, state)) return ENOTSUP;
    uint64_t bytes = stack.size;
    for (size_t i = 0; i < memory->region_count; ++i) {
        RegionRecord r = record_for(memory->regions[i]);
        if (!valid_region(r, memory->page_size) || r.size > arena_size - bytes) return ENOTSUP;
        bytes += r.size;
    }
    CheckpointHeader header = {.page_size = (uint32_t)memory->page_size, .regions = (uint32_t)memory->region_count,
                               .arena = arena_base,
                               .elf = *identity, .state = *state, .stack = stack};
    memcpy(header.magic, magic, sizeof(magic));
    int error = transfer(fd, &header, sizeof(header), 1);
    for (size_t i = 0; !error && i < memory->region_count; ++i) {
        RegionRecord r = record_for(memory->regions[i]);
        error = transfer(fd, &r, sizeof(r), 1);
        if (!error) error = save_region(fd, memory->regions[i]);
    }
    if (!error) error = save_region(fd, memory->stack);
    return error;
}

static int load_region(int fd, RegionRecord region) {
    void *bytes = (void *)(uintptr_t)region.start;
    if (mprotect(bytes, region.size, PROT_READ | PROT_WRITE)) return errno;
    int error = transfer(fd, bytes, region.size, 0);
    if (!error && mprotect(bytes, region.size, host_protection(region.permissions))) error = errno;
    if (!error) darwin_checkpoint_extend(region.start + region.size);
    return error;
}

int darwin_checkpoint_restore(int fd, const DarwinCheckpointIdentity *identity,
                              GuestMemory *memory, DarwinCheckpointState *state) {
    struct stat st;
    if (fstat(fd, &st)) return errno;
    CheckpointHeader header;
    int error = transfer(fd, &header, sizeof(header), 0);
    if (error) return error;
    size_t page = memory->page_size;
    if (!S_ISREG(st.st_mode) || st.st_size < (off_t)sizeof(header) ||
        memcmp(header.magic, magic, sizeof(magic)) || memcmp(&header.elf, identity, sizeof(*identity)) ||
        header.page_size != page || !header.regions || header.regions > MAX_REGIONS) return EINVAL;
    size_t slot = 0;
    while (slot < sizeof(arena_candidates) / sizeof(*arena_candidates) && arena_candidates[slot] != header.arena)
        ++slot;
    if (slot == sizeof(arena_candidates) / sizeof(*arena_candidates)) return EINVAL;
    error = reserve_at(header.arena);
    if (error) return error;
    if (!valid_region(header.stack, page) || header.stack.start < arena_base + page ||
        header.stack.permissions != (GUEST_READ | GUEST_WRITE)) return EINVAL;
    uint64_t remaining = (uint64_t)st.st_size - sizeof(header);
    if (remaining < header.stack.size || remaining > arena_size + MAX_REGIONS * sizeof(RegionRecord)) return EINVAL;
    remaining -= header.stack.size;

    GuestMemory candidate = {.page_size = page};
    if (mm_reserve_regions(&candidate, header.regions)) return ENOMEM;
    for (uint32_t i = 0; !error && i < header.regions; ++i) {
        RegionRecord r;
        if (remaining < sizeof(r)) { error = EINVAL; break; }
        error = transfer(fd, &r, sizeof(r), 0);
        if (error) break;
        remaining -= sizeof(r);
        if (!valid_region(r, page) || r.size > remaining || !mm_range_free(&candidate, r.start, r.size)) {
            error = EINVAL;
            break;
        }
        error = load_region(fd, r);
        if (error) break;
        remaining -= r.size;
        mm_add_region(&candidate, (GuestRegion){.start = {r.start}, .size = r.size,
                                               .permissions = r.permissions, .flags = r.flags});
    }
    RegionRecord s = header.stack;
    if (!error && (remaining || !mm_range_free(&candidate, s.start - page, s.size + page))) error = EINVAL;
    if (!error) error = load_region(fd, s);
    if (!error) {
        candidate.stack = (GuestRegion){.start = {s.start}, .size = s.size, .permissions = s.permissions};
        if (!valid_state(&candidate, &header.state)) error = EINVAL;
    }
    if (error) {
        mm_clear_regions(&candidate);
        return error;
    }
    *memory = candidate;
    *state = header.state;
    return 0;
}
