// The AArch64 engine's shared banks on macOS (shadow_share.h).

#include "shadow_share.h"

#include <libkern/OSCacheControl.h>
#include "darwin_vm.h"
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);

enum {
    DARWIN_CS_OPS_STATUS = 0,
    DARWIN_CS_OPS_ENTITLEMENTS_BLOB = 7,
    DARWIN_CS_RUNTIME = 0x00010000u,
};

// Under Hardened Runtime (CS_RUNTIME), XNU/AMFI enforces code signing lazily at instruction-fetch
// time (SIGKILL) rather than rejecting mach_vm_map/mprotect upfront. Probe our own kernel-verified
// code-signing status and XML entitlements via csops so Route A falls back cleanly to Route B
// before any unsigned executable page is ever entered.
static int darwin_can_dual_map(void) {
    uint32_t flags = 0;
    if (csops(getpid(), DARWIN_CS_OPS_STATUS, &flags, sizeof(flags)) != 0) return 0;
    if (!(flags & DARWIN_CS_RUNTIME)) return 1;
    char blob[16384];
    memset(blob, 0, sizeof(blob));
    if (csops(getpid(), DARWIN_CS_OPS_ENTITLEMENTS_BLOB, blob, sizeof(blob) - 1) != 0) return 0;
    const char *xml = blob + 8; // skip 8-byte CSMAGIC_EMBEDDED_ENTITLEMENTS header
    const char *key = strstr(xml, "<key>com.apple.security.cs.allow-unsigned-executable-memory</key>");
    if (!key) return 0;
    const char *p = key + strlen("<key>com.apple.security.cs.allow-unsigned-executable-memory</key>");
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    return strncmp(p, "<true/>", 7) == 0;
}

enum { BANK = SHADOW_SHARED_BANK_BYTES, HEADER = SHADOW_SHARED_HEADER_BYTES, CODE = BANK - HEADER };

// The banks' code mapped read-execute at `at` (count banks from it), each bank's header the process's
// own, probed read-execute to confirm the host permits unsigned executable memory. 0, or -1.
static int map_place(const DarwinSharedBanks *banks, mach_vm_address_t at) {
    for (size_t i = 0; i < banks->count; ++i) {
        mach_vm_address_t header = at + i * (mach_vm_address_t)BANK, code = header + HEADER;
        if (mach_vm_allocate(mach_task_self(), &header, HEADER, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE) != KERN_SUCCESS ||
            mach_vm_inherit(mach_task_self(), header, HEADER, VM_INHERIT_COPY) != KERN_SUCCESS)
            return -1;
        // Probe execute permission on the header page immediately so Hardened Runtime without
        // allow-unsigned-executable-memory fails cleanly here and can fall back to Route B.
        if (mprotect((void *)(uintptr_t)header, HEADER, PROT_READ | PROT_EXEC) != 0) return -1;
        if (at == banks->base) {
            if (mach_vm_map(mach_task_self(), &code, CODE, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, banks->entry,
                            i * (memory_object_offset_t)BANK + HEADER, FALSE, VM_PROT_READ | VM_PROT_EXECUTE,
                            VM_PROT_READ | VM_PROT_EXECUTE, VM_INHERIT_SHARE) != KERN_SUCCESS)
                return -1;
            continue;
        }
        // A view: the same pages as base's (no copy).
        vm_prot_t current, maximum;
        if (mach_vm_remap(mach_task_self(), &code, CODE, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                          banks->base + i * (mach_vm_address_t)BANK + HEADER, FALSE, &current, &maximum,
                          VM_INHERIT_SHARE) != KERN_SUCCESS)
            return -1;
    }
    return 0;
}

static int make_dual_map(DarwinSharedBanks *banks, size_t count) {
    if (!darwin_can_dual_map()) return -1;
    memory_object_size_t size = count * (memory_object_size_t)BANK;
    mach_vm_address_t base = 0, alias = 0;
    if (mach_make_memory_entry_64(mach_task_self(), &size, 0,
                                  MAP_MEM_NAMED_CREATE | VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE, &banks->entry,
                                  MACH_PORT_NULL) != KERN_SUCCESS)
        return -1;
    banks->count = count;
    if (mach_vm_allocate(mach_task_self(), &base, size, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) goto failed;
    banks->base = (uintptr_t)base;
    if (map_place(banks, base) ||
        mach_vm_map(mach_task_self(), &alias, size, 0, VM_FLAGS_ANYWHERE, banks->entry, 0, FALSE,
                    VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_SHARE) != KERN_SUCCESS)
        goto failed;
    banks->mode = DARWIN_SHADOW_SHARE_DUAL_MAP;
    banks->writable = (unsigned char *)(uintptr_t)alias;
    banks->places[banks->place_count++] = banks->base;
    return 0;
failed:
    if (alias) mach_vm_deallocate(mach_task_self(), alias, size);
    if (base) mach_vm_deallocate(mach_task_self(), base, size);
    if (banks->entry != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), banks->entry);
    memset(banks, 0, sizeof(*banks));
    return -1;
}

static int make_jit(DarwinSharedBanks *banks, size_t count) {
    size_t size = count * (size_t)BANK;
    void *mem = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANON | MAP_PRIVATE | MAP_JIT, -1, 0);
    if (mem == MAP_FAILED) return -1;
    banks->mode = DARWIN_SHADOW_SHARE_JIT;
    banks->base = (uintptr_t)mem;
    banks->count = count;
    banks->entry = MACH_PORT_NULL;
    banks->writable = (unsigned char *)mem;
    banks->places[banks->place_count++] = banks->base;
    return 0;
}

int darwin_shared_banks_make(DarwinSharedBanks *banks, size_t count, DarwinShadowShareMode requested,
                             int allow_fallback) {
    memset(banks, 0, sizeof(*banks));
    if (!count || count > SHADOW_SHARED_MAX_BANKS) return -1;
    if (requested == DARWIN_SHADOW_SHARE_DUAL_MAP) {
        if (!make_dual_map(banks, count)) return 0;
        if (!allow_fallback) return -1;
        return make_jit(banks, count);
    }
    if (requested == DARWIN_SHADOW_SHARE_JIT) return make_jit(banks, count);
    return -1;
}

uintptr_t darwin_shared_banks_view(DarwinSharedBanks *banks) {
    if (banks->mode != DARWIN_SHADOW_SHARE_DUAL_MAP || !banks->base ||
        banks->place_count == sizeof(banks->places) / sizeof(banks->places[0]))
        return 0;
    mach_vm_size_t size = banks->count * (mach_vm_size_t)BANK;
    mach_vm_address_t at = 0;
    if (mach_vm_allocate(mach_task_self(), &at, size, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) return 0;
    if (map_place(banks, at)) {
        mach_vm_deallocate(mach_task_self(), at, size);
        return 0;
    }
    banks->places[banks->place_count++] = (uintptr_t)at;
    return (uintptr_t)at;
}

// The place of the banks `address` is in, and its offset there; 0 when it is none of them.
static int place_of(const DarwinSharedBanks *banks, uintptr_t address, size_t *place, uintptr_t *offset) {
    for (size_t i = 0; i < banks->place_count; ++i)
        if (address - banks->places[i] < banks->count * (size_t)BANK) {
            *place = i;
            *offset = address - banks->places[i];
            return 1;
        }
    return 0;
}

int darwin_shared_write(const DarwinSharedBanks *banks, void *destination, const void *source, size_t size) {
    size_t place;
    uintptr_t offset;
    if (banks->mode != DARWIN_SHADOW_SHARE_DUAL_MAP || !banks->base ||
        !place_of(banks, (uintptr_t)destination, &place, &offset))
        return 0;
    if (offset % BANK < HEADER) {
        // The engine's own header: written once, as the engine starts. Skip mprotect when
        // identical bytes are already present so attaching an in-process child never strips
        // PROT_EXEC from a live shared bank header.
        if (memcmp(destination, source, size) == 0) return 1;
        void *page = (void *)(banks->places[place] + (offset / BANK) * (uintptr_t)BANK);
        if (mprotect(page, HEADER, PROT_READ | PROT_WRITE) == 0) {
            memcpy(destination, source, size);
            mprotect(page, HEADER, PROT_READ | PROT_EXEC);
        }
    } else {
        memcpy(banks->writable + offset, source, size);
    }
    sys_icache_invalidate(destination, size);
    return 1;
}

int darwin_shared_patch(const DarwinSharedBanks *banks, uint32_t *site, uint32_t instruction) {
    size_t place;
    uintptr_t offset;
    if (banks->mode != DARWIN_SHADOW_SHARE_DUAL_MAP || !banks->base ||
        !place_of(banks, (uintptr_t)site, &place, &offset) || offset % BANK < HEADER)
        return 0;
    __atomic_store_n((uint32_t *)(void *)(banks->writable + offset), instruction, __ATOMIC_RELEASE);
    sys_icache_invalidate(site, sizeof(*site));
    return 1;
}
