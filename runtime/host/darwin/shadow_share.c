// The AArch64 engine's shared banks on macOS (shadow_share.h). Compiled only.

#include "shadow_share.h"

#include <libkern/OSCacheControl.h>
#include <mach/mach_vm.h>
#include <string.h>
#include <sys/mman.h>

enum { BANK = SHADOW_SHARED_BANK_BYTES, HEADER = SHADOW_SHARED_HEADER_BYTES, CODE = BANK - HEADER };

// The banks' code mapped read-execute at `at` (count banks from it), each bank's header the process's
// own, read-write until the engine wrote it. 0, or -1.
static int map_place(const DarwinSharedBanks *banks, mach_vm_address_t at) {
    for (size_t i = 0; i < banks->count; ++i) {
        mach_vm_address_t header = at + i * (mach_vm_address_t)BANK, code = header + HEADER;
        if (mach_vm_allocate(mach_task_self(), &header, HEADER, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE) != KERN_SUCCESS ||
            mach_vm_inherit(mach_task_self(), header, HEADER, VM_INHERIT_SHARE) != KERN_SUCCESS)
            return -1;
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

int darwin_shared_banks_make(DarwinSharedBanks *banks, size_t count) {
    memset(banks, 0, sizeof(*banks));
    if (!count || count > SHADOW_SHARED_MAX_BANKS) return -1;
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
    banks->writable = (unsigned char *)(uintptr_t)alias;
    banks->places[banks->place_count++] = banks->base;
    return 0;
failed:
    if (base) mach_vm_deallocate(mach_task_self(), base, size);
    mach_port_deallocate(mach_task_self(), banks->entry);
    memset(banks, 0, sizeof(*banks));
    return -1;
}

uintptr_t darwin_shared_banks_view(DarwinSharedBanks *banks) {
    if (!banks->base || banks->place_count == sizeof(banks->places) / sizeof(banks->places[0])) return 0;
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
static int place_of(const DarwinSharedBanks *banks, uintptr_t address, uintptr_t *offset) {
    for (size_t i = 0; i < banks->place_count; ++i)
        if (address - banks->places[i] < banks->count * (size_t)BANK) {
            *offset = address - banks->places[i];
            return 1;
        }
    return 0;
}

int darwin_shared_write(const DarwinSharedBanks *banks, void *destination, const void *source, size_t size) {
    uintptr_t offset;
    if (!banks->base || !place_of(banks, (uintptr_t)destination, &offset)) return 0;
    if (offset % BANK < HEADER) {
        // The engine's own header: written once, as the engine starts.
        void *page = (void *)((uintptr_t)destination & ~(uintptr_t)(HEADER - 1));
        mprotect(page, HEADER, PROT_READ | PROT_WRITE);
        memcpy(destination, source, size);
        mprotect(page, HEADER, PROT_READ | PROT_EXEC);
    } else {
        memcpy(banks->writable + offset, source, size);
    }
    sys_icache_invalidate(destination, size);
    return 1;
}

int darwin_shared_patch(const DarwinSharedBanks *banks, uint32_t *site, uint32_t instruction) {
    uintptr_t offset;
    if (!banks->base || !place_of(banks, (uintptr_t)site, &offset) || offset % BANK < HEADER) return 0;
    __atomic_store_n((uint32_t *)(void *)(banks->writable + offset), instruction, __ATOMIC_RELEASE);
    sys_icache_invalidate(site, sizeof(*site));
    return 1;
}
