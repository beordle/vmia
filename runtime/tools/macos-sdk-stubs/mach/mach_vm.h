/* Declaration stub for compile checks; see tools/macos-sdk-stubs/README.md. */
#ifndef VMIA_STUB_MACH_MACH_VM_H
#define VMIA_STUB_MACH_MACH_VM_H

#include <mach/mach.h>

kern_return_t mach_vm_copy(vm_map_t target_task, mach_vm_address_t source_address, mach_vm_size_t size,
                           mach_vm_address_t dest_address);
kern_return_t mach_vm_remap(vm_map_t target_task, mach_vm_address_t *target_address, mach_vm_size_t size,
                            mach_vm_offset_t mask, int flags, vm_map_t src_task, mach_vm_address_t src_address,
                            boolean_t copy, vm_prot_t *cur_protection, vm_prot_t *max_protection,
                            vm_inherit_t inheritance);

#endif
