#include "darwin_file.h"
#include "darwin_guest.h"
#include "guest_jit.h"
#include "jit_alias.h"
#include "jit_dispatch.h"
#include "jit_publish.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    SLOT_BYTES = 32, VENEER_BYTES = JIT_VENEER_COUNT * JIT_VENEER_SIZE,
    SLOT_COUNT = (JIT_HOST_PAGE_SIZE - VENEER_BYTES) / SLOT_BYTES,
    PAGE_COUNT = JIT_HOST_PAGE_SIZE / JIT_GUEST_PAGE_SIZE,
};

typedef struct {
    int (*entry)(uintptr_t, uintptr_t);
    _Atomic(unsigned) users;
    unsigned gated;
    int current;
} CodeVersion;

struct {
    _Atomic(uintptr_t) rx;
    _Atomic(unsigned) lock;
    uintptr_t gate_start, gate_end;
    CodeVersion *entries[PAGE_COUNT];
} guest_jit_fast;

_Static_assert(ATOMIC_INT_LOCK_FREE == 2 && ATOMIC_POINTER_LOCK_FREE == 2, "JIT dispatch atomics");
_Static_assert((1u << JIT_GROUP_SHIFT) == JIT_HOST_PAGE_SIZE &&
               (1u << JIT_SUBPAGE_SHIFT) == JIT_GUEST_PAGE_SIZE, "JIT dispatch page sizes");
_Static_assert(JIT_VENEER_DISPATCH + sizeof(uintptr_t) == JIT_VENEER_SIZE, "JIT veneer literal layout");
_Static_assert(offsetof(__typeof__(guest_jit_fast), rx) == JIT_DISPATCH_RX &&
               offsetof(__typeof__(guest_jit_fast), lock) == JIT_DISPATCH_LOCK &&
               offsetof(__typeof__(guest_jit_fast), gate_start) == JIT_DISPATCH_GATE_START &&
               offsetof(__typeof__(guest_jit_fast), gate_end) == JIT_DISPATCH_GATE_END &&
               offsetof(__typeof__(guest_jit_fast), entries) == JIT_DISPATCH_ENTRIES, "JIT dispatch layout");
_Static_assert(offsetof(CodeVersion, entry) == JIT_VERSION_ENTRY &&
               offsetof(CodeVersion, users) == JIT_VERSION_USERS &&
               offsetof(CodeVersion, gated) == JIT_VERSION_GATED, "JIT version layout");

extern const unsigned char guest_jit_veneers[], guest_jit_veneers_end[];
extern void guest_jit_dispatch(void);

static struct {
    int backing_fd;
    dev_t device;
    ino_t inode;
    unsigned char *writable, *executable, *backing, *code;
    uintptr_t image_start;
    uint64_t execute_faults;
    CodeVersion versions[SLOT_COUNT];
} jit = {.backing_fd = -1};

static void lock_dispatch(void) {
    while (atomic_exchange_explicit(&guest_jit_fast.lock, 1, memory_order_acquire)) {
        while (atomic_load_explicit(&guest_jit_fast.lock, memory_order_relaxed)) __asm__ volatile("yield");
    }
}

static void unlock_dispatch(void) {
    atomic_store_explicit(&guest_jit_fast.lock, 0, memory_order_release);
}

void guest_jit_set_arena(void *arena, uintptr_t image_start) {
    jit.code = arena;
    jit.image_start = image_start;
}

static uint32_t rewrite_call(uint32_t instruction, uintptr_t pc) {
    if ((instruction & 0xfffffc1f) != 0xd63f0000) return instruction;
    unsigned reg = (instruction >> 5) & 31;
    // BL replaces LR on entry to the veneer. Leave BLR LR and BLR XZR native.
    if (reg >= JIT_VENEER_COUNT) return instruction;
    uintptr_t veneer = (uintptr_t)jit.code + SLOT_COUNT * SLOT_BYTES + reg * JIT_VENEER_SIZE;
    intptr_t displacement = (intptr_t)veneer - (intptr_t)pc;
    if (displacement < -(1 << 27) || displacement >= (1 << 27)) return instruction;
    return 0x94000000 | ((uint32_t)(displacement / 4) & 0x03ffffff);
}

void guest_jit_enable_calls(GuestRegion text) {
    if ((uintptr_t)guest_jit_veneers_end - (uintptr_t)guest_jit_veneers != VENEER_BYTES) abort();
    unsigned char veneers[VENEER_BYTES];
    memcpy(veneers, guest_jit_veneers, sizeof(veneers));
    uintptr_t dispatch = (uintptr_t)guest_jit_dispatch;
    for (size_t index = 0; index < JIT_VENEER_COUNT; ++index)
        memcpy(veneers + index * JIT_VENEER_SIZE + JIT_VENEER_DISPATCH, &dispatch, sizeof(dispatch));
    jit_publish(jit.code + SLOT_COUNT * SLOT_BYTES, veneers, sizeof(veneers));

    // The first successful memfd call suspends the only guest thread. Rewrite
    // then, so executables which never request a JIT backing keep native BLR.
    uint32_t *words = (void *)(uintptr_t)text.start.value;
    size_t count = text.size / sizeof(*words);
    pthread_jit_write_protect_np(0);
    for (size_t index = 0; index < count; ++index) {
        uint32_t instruction = words[index];
        uint32_t replacement = rewrite_call(instruction, (uintptr_t)&words[index]);
        if (replacement != instruction) words[index] = replacement;
    }
    sys_icache_invalidate(words, count * sizeof(*words));
    pthread_jit_write_protect_np(1);
}

void guest_jit_reset(void) {
    if (jit.backing_fd >= 0) close(jit.backing_fd);
    if (jit.backing) munmap(jit.backing, JIT_HOST_PAGE_SIZE);
    memset(&jit, 0, sizeof(jit));
    atomic_store_explicit(&guest_jit_fast.rx, 0, memory_order_relaxed);
    guest_jit_fast.gate_start = guest_jit_fast.gate_end = 0;
    memset(guest_jit_fast.entries, 0, sizeof(guest_jit_fast.entries));
    jit.backing_fd = -1;
}

int guest_jit_active(void) {
    return jit.backing_fd >= 0;
}

int guest_jit_backing_fd(int fd) {
    struct stat info;
    return jit.backing_fd >= 0 && !fstat(fd, &info) && info.st_dev == jit.device && info.st_ino == jit.inode;
}

int guest_jit_memfd(GuestFdTable *files, const GuestMemory *memory, uint64_t name, uint64_t flags) {
    if (!jit.code || jit.backing_fd >= 0) return -38;
    if (flags & ~UINT64_C(1)) return -22; // MFD_CLOEXEC
    char label[250];
    int error = guest_copy_string(memory, name, label, sizeof(label));
    if (error) return error;
    char path[PATH_MAX];
    const char suffix[] = "elfrun-code.XXXXXX";
    size_t prefix = confstr(_CS_DARWIN_USER_TEMP_DIR, path, sizeof(path));
    if (!prefix || prefix > sizeof(path) - sizeof(suffix)) return -5;
    memcpy(path + prefix - 1, suffix, sizeof(suffix));
    int backing = mkstemp(path);
    if (backing < 0) return -darwin_linux_errno(errno);
    struct stat info;
    if (unlink(path) || fstat(backing, &info) || fcntl(backing, F_SETFD, FD_CLOEXEC)) {
        error = errno;
        close(backing);
        return -darwin_linux_errno(error);
    }
    int duplicate = fcntl(backing, F_DUPFD_CLOEXEC, 0);
    if (duplicate < 0) {
        error = errno;
        close(backing);
        return -darwin_linux_errno(error);
    }
    GuestFdResource resource;
    int fd = darwin_native_file(duplicate, &resource);
    if (!fd) fd = guest_fd_add(files, resource, (unsigned)flags);
    if (fd < 0) {
        close(backing);
        return fd;
    }
    jit.backing_fd = backing;
    jit.device = info.st_dev;
    jit.inode = info.st_ino;
    // Image permissions and mappings are fixed once this backing is opened.
    // Bounds for one writable PT_LOAD keep the gated leaf's fast check exact.
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = memory->regions[i];
        uintptr_t start = region.start.value;
        uintptr_t limit = (uintptr_t)jit.code;
        if ((region.permissions & (GUEST_READ | GUEST_WRITE)) != (GUEST_READ | GUEST_WRITE) ||
            start < jit.image_start || start >= limit || region.size > limit - start) continue;
        if (region.size <= guest_jit_fast.gate_end - guest_jit_fast.gate_start) continue;
        guest_jit_fast.gate_start = start;
        guest_jit_fast.gate_end = start + region.size;
    }
    return fd;
}

int guest_jit_truncate(int fd, uint64_t length) {
    if (!guest_jit_backing_fd(fd)) return -38;
    if (length != JIT_HOST_PAGE_SIZE || jit.backing) return -22;
    return ftruncate(fd, (off_t)length) ? -darwin_linux_errno(errno) : 0;
}

int64_t guest_jit_map(GuestMemory *memory, int fd, const uint64_t args[6]) {
    if (!guest_jit_backing_fd(fd)) return -38;
    if (args[0] || args[1] != JIT_HOST_PAGE_SIZE || args[3] != 1 || args[5] || (args[2] != 3 && args[2] != 5))
        return -22; // One host page, MAP_SHARED, offset zero, RW or RX.
    unsigned char **alias = args[2] == 3 ? &jit.writable : &jit.executable;
    if (*alias) return -16;
    if (memory->region_count >= SIZE_MAX / sizeof(GuestRegion) - 1) return -12;
    struct stat info;
    if (fstat(fd, &info) || info.st_size != JIT_HOST_PAGE_SIZE) return -22;
    if (!jit.backing) {
        void *data = mmap(NULL, JIT_HOST_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (data == MAP_FAILED) return -darwin_linux_errno(errno);
        jit.backing = data;
    }
    GuestRegion *regions = realloc(memory->regions, (memory->region_count + 1) * sizeof(*regions));
    if (!regions) return -12;
    memory->regions = regions;
    // Both guest VAs are nonexecutable on the host. Guest stores fault here and
    // are replayed through the separate writable view, without unprotecting 16 KiB.
    void *view = mmap(NULL, JIT_HOST_PAGE_SIZE, PROT_READ, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED) return -darwin_linux_errno(errno);
    *alias = view;
    // Ordinary syscall copy-out must not write through the protected alias.
    unsigned permissions = GUEST_READ | (args[2] == 5 ? GUEST_EXEC : 0);
    regions[memory->region_count++] = (GuestRegion){.start = {(uintptr_t)view}, .size = JIT_HOST_PAGE_SIZE, .permissions = permissions};
    if (alias == &jit.executable) atomic_store_explicit(&guest_jit_fast.rx, (uintptr_t)view, memory_order_release);
    return (intptr_t)view;
}

static int overlaps(const void *view, uint64_t start, uint64_t size) {
    uint64_t base = (uintptr_t)view;
    if (!base || !size) return 0;
    return start < base ? base - start < size : start - base < JIT_HOST_PAGE_SIZE;
}

int guest_jit_overlaps(uint64_t start, uint64_t size) {
    return overlaps(jit.writable, start, size) || overlaps(jit.executable, start, size);
}

static void retire_page(size_t page) {
    CodeVersion *version = guest_jit_fast.entries[page];
    if (!version) return;
    version->current = 0;
    guest_jit_fast.entries[page] = NULL;
}

int guest_jit_unmap(GuestMemory *memory, uint64_t start, uint64_t size) {
    unsigned char **alias = start == (uintptr_t)jit.writable ? &jit.writable : &jit.executable;
    if (!*alias || start != (uintptr_t)*alias || size != JIT_HOST_PAGE_SIZE) return -22;
    lock_dispatch();
    if (munmap(*alias, size)) {
        int error = errno;
        unlock_dispatch();
        return -darwin_linux_errno(error);
    }
    if (alias == &jit.executable) {
        atomic_store_explicit(&guest_jit_fast.rx, 0, memory_order_release);
        for (size_t page = 0; page < PAGE_COUNT; ++page) retire_page(page);
    }
    unlock_dispatch();
    *alias = NULL;
    for (size_t i = 0; i < memory->region_count; ++i) {
        if (memory->regions[i].start.value != start) continue;
        memory->regions[i] = memory->regions[--memory->region_count];
        break;
    }
    return 0;
}

int guest_jit_store(uintptr_t address, uint64_t value, unsigned size, int trace) {
    size_t offset = address - (uintptr_t)jit.writable;
    if (!jit.writable || !size || size > sizeof(value) || offset >= JIT_HOST_PAGE_SIZE ||
        size > JIT_HOST_PAGE_SIZE - offset) return 0;
    size_t first = offset / JIT_GUEST_PAGE_SIZE;
    size_t last = (offset + size - 1) / JIT_GUEST_PAGE_SIZE;
    // Retired versions lose their entry point immediately. Active calls still
    // hold their slot until they return, even if a new version is published.
    lock_dispatch();
    for (size_t page = first; page <= last; ++page) {
        CodeVersion *version = guest_jit_fast.entries[page];
        if (trace && version) {
            unsigned users = atomic_load_explicit(&version->users, memory_order_relaxed);
            if (users) dprintf(2, "elfrun jit retire page=%zu slot=%zu users=%u\n", page,
                               (size_t)(version - jit.versions), users);
        }
        retire_page(page);
    }
    memcpy(jit.backing + offset, &value, size);
    unlock_dispatch();
    if (trace) dprintf(2, "elfrun jit store offset=%zu size=%u pages=%zu-%zu\n", offset, size, first, last);
    return 1;
}

static size_t leaf_size(const uint32_t *insn, int *gated) {
    static const uint32_t wait_gate[] = {0x52800022, 0x889ffc02, 0x88dffc22, 0x34ffffe2};
    if ((insn[0] & ~UINT32_C(0x001fffe0)) == 0x52800000 && insn[1] == 0xd65f03c0) return 8;
    if (!memcmp(insn, wait_gate, sizeof(wait_gate)) &&
        (insn[4] & ~UINT32_C(0x001fffe0)) == 0x52800000 && insn[5] == 0xd65f03c0) {
        *gated = 1;
        return 24;
    }
    return 0;
}

int guest_jit_retain(uintptr_t pc, GuestJitCall *call, int trace) {
    size_t offset = pc - (uintptr_t)jit.executable;
    if (!jit.executable || offset >= JIT_HOST_PAGE_SIZE || offset % JIT_GUEST_PAGE_SIZE) return 0;
    ++jit.execute_faults;
    size_t page = offset / JIT_GUEST_PAGE_SIZE;
    lock_dispatch();
    CodeVersion *version = guest_jit_fast.entries[page];
    if (!version) {
        size_t index = 0;
        while (index < SLOT_COUNT && (jit.versions[index].current ||
               atomic_load_explicit(&jit.versions[index].users, memory_order_acquire))) ++index;
        const uint32_t *source = (const void *)(jit.executable + offset);
        int gated = 0;
        size_t size = leaf_size(source, &gated);
        if (index == SLOT_COUNT || !size) {
            unlock_dispatch();
            return 0;
        }
        jit_publish(jit.code + index * SLOT_BYTES, source, size);
        version = &jit.versions[index];
        version->entry = (int (*)(uintptr_t, uintptr_t))(jit.code + index * SLOT_BYTES);
        version->current = 1;
        version->gated = (unsigned)gated;
        guest_jit_fast.entries[page] = version;
        if (trace) dprintf(2, "elfrun jit publish page=%zu slot=%zu\n", page, index);
    }
    atomic_fetch_add_explicit(&version->users, 1, memory_order_relaxed);
    *call = (GuestJitCall){version->entry, (size_t)(version - jit.versions), (int)version->gated};
    unlock_dispatch();
    return 1;
}

void guest_jit_release(const GuestJitCall *call) {
    atomic_fetch_sub_explicit(&jit.versions[call->slot].users, 1, memory_order_release);
}

void guest_jit_report(void) {
    if (guest_jit_active()) dprintf(2, "elfrun jit stats execute_faults=%llu\n", jit.execute_faults);
}
