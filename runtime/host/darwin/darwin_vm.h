#ifndef ELF_RUNTIME_DARWIN_VM_H
#define ELF_RUNTIME_DARWIN_VM_H

// Thin compatibility header for Mach VM calls across macOS and iOS SDKs:
// iOS SDK marks <mach/mach_vm.h> as unsupported, while <mach/vm_map.h> provides
// the 64-bit equivalent vm_* calls on arm64.

#include <TargetConditionals.h>
#include <mach/mach.h>

#if TARGET_OS_OSX
#include <mach/mach_vm.h>
#else
#include <mach/vm_map.h>

static inline kern_return_t mach_vm_allocate(vm_map_t target, mach_vm_address_t *address, mach_vm_size_t size,
                                             int flags) {
    vm_address_t addr = (vm_address_t)*address;
    kern_return_t kr = vm_allocate(target, &addr, (vm_size_t)size, flags);
    *address = (mach_vm_address_t)addr;
    return kr;
}

static inline kern_return_t mach_vm_deallocate(vm_map_t target, mach_vm_address_t address, mach_vm_size_t size) {
    return vm_deallocate(target, (vm_address_t)address, (vm_size_t)size);
}

static inline kern_return_t mach_vm_map(vm_map_t target_task, mach_vm_address_t *address, mach_vm_size_t size,
                                        mach_vm_offset_t mask, int flags, mem_entry_name_port_t object,
                                        memory_object_offset_t offset, boolean_t copy, vm_prot_t cur_protection,
                                        vm_prot_t max_protection, vm_inherit_t inheritance) {
    vm_address_t addr = (vm_address_t)*address;
    kern_return_t kr = vm_map(target_task, &addr, (vm_size_t)size, (vm_address_t)mask, flags, object,
                              (vm_offset_t)offset, copy, cur_protection, max_protection, inheritance);
    *address = (mach_vm_address_t)addr;
    return kr;
}

static inline kern_return_t mach_vm_remap(vm_map_t target_task, mach_vm_address_t *target_address, mach_vm_size_t size,
                                          mach_vm_offset_t mask, int flags, vm_map_t src_task,
                                          mach_vm_address_t src_address, boolean_t copy, vm_prot_t *cur_protection,
                                          vm_prot_t *max_protection, vm_inherit_t inheritance) {
    vm_address_t addr = (vm_address_t)*target_address;
    kern_return_t kr = vm_remap(target_task, &addr, (vm_size_t)size, (vm_address_t)mask, flags, src_task,
                                (vm_address_t)src_address, copy, cur_protection, max_protection, inheritance);
    *target_address = (mach_vm_address_t)addr;
    return kr;
}

static inline kern_return_t mach_vm_copy(vm_map_t target_task, mach_vm_address_t source_address, mach_vm_size_t size,
                                         mach_vm_address_t dest_address) {
    return vm_copy(target_task, (vm_address_t)source_address, (vm_size_t)size, (vm_address_t)dest_address);
}

static inline kern_return_t mach_vm_inherit(vm_map_t target_task, mach_vm_address_t address, mach_vm_size_t size,
                                            vm_inherit_t new_inheritance) {
    return vm_inherit(target_task, (vm_address_t)address, (vm_size_t)size, new_inheritance);
}

static inline kern_return_t mach_vm_read_overwrite(vm_map_t target_task, mach_vm_address_t address, mach_vm_size_t size,
                                                   mach_vm_address_t data, mach_vm_size_t *outsize) {
    vm_size_t out = 0;
    kern_return_t kr = vm_read_overwrite(target_task, (vm_address_t)address, (vm_size_t)size, (vm_address_t)data, &out);
    if (outsize) *outsize = (mach_vm_size_t)out;
    return kr;
}
#endif

#endif
