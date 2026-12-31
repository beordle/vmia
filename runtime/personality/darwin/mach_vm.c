// Mach's view of a process's memory (mach_vm.defs and the vm traps), over the core's mmap family.

#include "personality/darwin/mach.h"
#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/mm/mm.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

// The region that holds addr, or the next one above it. The mappings the kernel owns (the
// commpage) are not in the task's map.
static int darwin_vm_region_find(KernelTask *task, const GuestMemory *memory, uint64_t addr, GuestRegion *out) {
    unsigned held = task->locks_held;
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int found = 0;
    while (mm_region_at_or_after(memory, addr, out)) {
        if (!(out->permissions & GUEST_PERMANENT)) {
            found = 1;
            break;
        }
        addr = out->start.value + out->size;
    }
    kernel_lock_narrow(task, held);
    return found;
}

int darwin_mach_vm_rpc(KernelTask *task, uint64_t send_address,
                       uint64_t receive_address, uint32_t local, uint32_t id, uint32_t sent,
                       uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    uint8_t req[64];
    if (sent < 32 || sent > sizeof(req) || guest_copy_in(memory, send_address, req, sent))
        return MACH_SEND_INVALID_DATA;
    if (id == 4816) { // mach_vm_region
        if (sent != 48) return MACH_SEND_INVALID_DATA;
        uint64_t addr = 0;
        uint32_t flavor = 0, count = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&flavor, req + 40, 4);
        memcpy(&count, req + 44, 4);
        GuestRegion best;
        if (!darwin_vm_region_find(task, memory, addr, &best)) {
            if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
            DarwinMachStatusReply err = {
                .header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                           .local_port = local, .id = 4916},
                .ndr = {[4] = 1}, .result = DARWIN_KERN_INVALID_ADDRESS, .trailer_size = 8,
            };
            return guest_copy_out(memory, receive_address, &err, sizeof(err)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        uint64_t rstart = best.start.value, rsize = best.size, roff = best.offset;
        unsigned rperms = best.permissions;
        uint32_t prot = (rperms & GUEST_READ ? 1u : 0u) | (rperms & GUEST_WRITE ? 2u : 0u) |
                        (rperms & GUEST_EXEC ? 4u : 0u);
        uint32_t max_prot = (rperms & GUEST_NO_ACCESS) ? 0u :
            (7u & ~(rperms & GUEST_SHARED_NO_WRITE ? 2u : 0u) & ~(rperms & GUEST_NO_EXEC ? 4u : 0u));
        uint32_t info[10] = {0};
        uint32_t out_cnt = 9;
        if (flavor == 13) { // VM_REGION_EXTENDED_INFO
            out_cnt = 8;
            info[0] = prot;
            info[4] = (rperms & GUEST_SHARED) ? 4u : 3u;
            info[6] = (uint32_t)(rsize / memory->page_size);
        } else { // VM_REGION_BASIC_INFO_64 (9)
            out_cnt = 9;
            info[0] = prot;
            info[1] = max_prot;
            info[2] = (rperms & GUEST_SHARED) ? 0u : 1u;
            info[3] = (rperms & GUEST_SHARED) ? 1u : 0u;
            memcpy(&info[5], &roff, 8);
        }
        if (out_cnt > count && count) out_cnt = count;
        if (out_cnt > 10) out_cnt = 10;
        #pragma pack(push, 4)
        struct {
            DarwinMachHeader header;
            uint32_t descriptors;
            DarwinMachPortDescriptor object_name;
            uint8_t ndr[8];
            uint64_t address, size;
            uint32_t info_count;
            uint32_t info[10];
            uint32_t trailer_type, trailer_size;
        } reply = {0};
        #pragma pack(pop)
        uint32_t msg_size = 0x44u + out_cnt * 4u;
        if (capacity < msg_size + 8u) return MACH_RECEIVE_TOO_LARGE;
        reply.header = (DarwinMachHeader){
            .bits = 0x80000000u | (MACH_MOVE_SEND_ONCE << 8), .size = msg_size,
            .local_port = local, .id = 4916,
        };
        reply.descriptors = 1;
        reply.object_name.disposition = MACH_MOVE_SEND;
        reply.ndr[4] = 1;
        reply.address = rstart;
        reply.size = rsize;
        reply.info_count = out_cnt;
        memcpy(reply.info, info, out_cnt * 4u);
        uint8_t out_buf[128] = {0};
        memcpy(out_buf, &reply, msg_size);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + msg_size, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, msg_size + 8u) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4815) { // mach_vm_region_recurse
        if (sent != 48) return MACH_SEND_INVALID_DATA;
        uint64_t addr = 0;
        uint32_t depth = 0, count = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&depth, req + 40, 4);
        memcpy(&count, req + 44, 4);
        GuestRegion best;
        if (!darwin_vm_region_find(task, memory, addr, &best)) {
            if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
            DarwinMachStatusReply err = {
                .header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                           .local_port = local, .id = 4915},
                .ndr = {[4] = 1}, .result = DARWIN_KERN_INVALID_ADDRESS, .trailer_size = 8,
            };
            return guest_copy_out(memory, receive_address, &err, sizeof(err)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        uint64_t rstart = best.start.value, rsize = best.size, roff = best.offset;
        unsigned rperms = best.permissions;
        uint32_t prot = (rperms & GUEST_READ ? 1u : 0u) | (rperms & GUEST_WRITE ? 2u : 0u) |
                        (rperms & GUEST_EXEC ? 4u : 0u);
        uint32_t max_prot = (rperms & GUEST_NO_ACCESS) ? 0u :
            (7u & ~(rperms & GUEST_SHARED_NO_WRITE ? 2u : 0u) & ~(rperms & GUEST_NO_EXEC ? 4u : 0u));
        uint32_t out_cnt = count >= 19 ? 19u : (count >= 12 ? 12u : count);
        uint32_t info[19] = {0};
        info[0] = prot;
        info[1] = max_prot;
        info[2] = (rperms & GUEST_SHARED) ? 0u : 1u;
        memcpy(&info[3], &roff, 8);
        info[6] = (uint32_t)(rsize / memory->page_size);
        info[10] = 1u;
        info[11] = ((rperms & GUEST_SHARED) ? 4u : 3u) << 24;
        uint32_t msg_size = 0x3cu + out_cnt * 4u;
        if (capacity < msg_size + 8u) return MACH_RECEIVE_TOO_LARGE;
        uint8_t out_buf[160] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = msg_size, .local_port = local, .id = 4915};
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1; // ndr[4]
        memcpy(out_buf + 0x24, &rstart, 8);
        memcpy(out_buf + 0x2c, &rsize, 8);
        memcpy(out_buf + 0x34, &depth, 4);
        memcpy(out_buf + 0x38, &out_cnt, 4);
        if (out_cnt) memcpy(out_buf + 0x3c, info, out_cnt * 4u);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + msg_size, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, msg_size + 8u) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4801 && sent == 48) { // mach_vm_deallocate
        uint64_t addr = 0, sz = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&sz, req + 40, 8);
        uint64_t prefix = addr & (memory->page_size - 1);
        uint32_t rc = (sz > UINT64_MAX - prefix || darwin_mach_unmap(task, addr - prefix, sz + prefix) < 0)
                          ? DARWIN_KERN_INVALID_ARGUMENT : 0;
        if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
        DarwinMachStatusReply r = {.header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                                              .local_port = local, .id = 4901}, .ndr = {[4] = 1}, .result = rc, .trailer_size = 8};
        return guest_copy_out(memory, receive_address, &r, sizeof(r)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4802 && sent == 56) { // mach_vm_protect
        uint64_t addr = 0, sz = 0;
        uint32_t set_max = 0, prot = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&sz, req + 40, 8);
        memcpy(&set_max, req + 48, 4);
        memcpy(&prot, req + 52, 4);
        uint32_t rc = 0;
        if (!set_max && sz) {
            GuestSyscall call = {.number = 226, .args = {addr, sz, prot & 7u}};
            int64_t r = kernel_darwin_linux_syscall(task, &call).value;
            if (r < 0) rc = r == -LINUX_EACCES ? DARWIN_KERN_PROTECTION_FAILURE : DARWIN_KERN_INVALID_ADDRESS;
        }
        if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
        DarwinMachStatusReply r = {.header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                                              .local_port = local, .id = 4902}, .ndr = {[4] = 1}, .result = rc, .trailer_size = 8};
        return guest_copy_out(memory, receive_address, &r, sizeof(r)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4803 || id == 4809 || id == 4810) { // inherit, msync, behavior_set
        if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
        DarwinMachStatusReply r = {.header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                                              .local_port = local, .id = id + 100}, .ndr = {[4] = 1}, .result = 0, .trailer_size = 8};
        return guest_copy_out(memory, receive_address, &r, sizeof(r)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if ((id == 4807 || id == 4808) && sent == 56) { // mach_vm_copy / mach_vm_read_overwrite
        uint64_t src = 0, sz = 0, dst = 0;
        memcpy(&src, req + 32, 8);
        memcpy(&sz, req + 40, 8);
        memcpy(&dst, req + 48, 8);
        uint32_t rc = 0;
        if (sz) {
            void *tmp = malloc(sz <= (64u << 20) ? (size_t)sz : 0);
            if (!tmp) rc = DARWIN_KERN_NO_SPACE;
            else {
                if (guest_copy_in(memory, src, tmp, (size_t)sz) || guest_copy_out(memory, dst, tmp, (size_t)sz))
                    rc = DARWIN_KERN_INVALID_ADDRESS;
                free(tmp);
            }
        }
        if (id == 4807) {
            if (capacity < sizeof(DarwinMachStatusReply)) return MACH_RECEIVE_TOO_LARGE;
            DarwinMachStatusReply r = {.header = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                                                  .local_port = local, .id = 4907}, .ndr = {[4] = 1}, .result = rc, .trailer_size = 8};
            return guest_copy_out(memory, receive_address, &r, sizeof(r)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        uint64_t out_sz = rc ? 0 : sz;
        uint8_t out_buf[52] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 44, .local_port = local, .id = 4908};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        memcpy(out_buf + 32, &rc, 4);
        memcpy(out_buf + 36, &out_sz, 8);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 44, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4822 && sent >= 40) { // mach_vm_deferred_reclamation_buffer_allocate
        uint32_t len = 0, max_len = 0;
        memcpy(&len, req + 32, 4);
        memcpy(&max_len, req + 36, 4);
        uint64_t want = max_len > len ? max_len : len;
        uint64_t pmask = memory->page_size ? memory->page_size - 1 : 16383;
        if (!want) want = pmask + 1;
        uint64_t alloc_sz = (want + pmask) & ~pmask;
        uint32_t rc = 0;
        uint64_t addr = 0, period = 0;
        if (alloc_sz > (UINT64_C(64) << 20)) {
            rc = DARWIN_KERN_INVALID_ARGUMENT;
        } else {
            GuestSyscall map = {.number = 222, .args = {0, alloc_sz, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
            int64_t mapped = kernel_darwin_linux_syscall(task, &map).value;
            if (mapped < 0) rc = DARWIN_KERN_NO_SPACE;
            else addr = (uint64_t)mapped;
        }
        uint8_t out_buf[60] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 52, .local_port = local, .id = 4922};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        memcpy(out_buf + 32, &rc, 4);
        memcpy(out_buf + 36, &addr, 8);
        memcpy(out_buf + 44, &period, 8);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 52, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4823 || id == 4826) { // mach_vm_deferred_reclamation_buffer_flush / resize
        uint8_t out_buf[52] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 44, .local_port = local, .id = (int32_t)(id + 100)};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 44, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4828) { // mach_vm_deferred_reclamation_buffer_query
        uint8_t out_buf[60] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 52, .local_port = local, .id = 4928};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 52, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if ((id == 4812 || id == 4818) && sent >= 48) { // machine_attribute / purgable_control
        uint32_t val = 0;
        memcpy(&val, req + sent - 4, 4);
        uint8_t out_buf[48] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 40, .local_port = local, .id = id + 100};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        memcpy(out_buf + 36, &val, 4);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 40, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4820 && sent == 56) { // mach_vm_page_range_query
        uint64_t addr = 0, sz = 0, disp_addr = 0, disp_cnt = 0;
        memcpy(&addr, req + 32, 8);
        memcpy(&sz, req + 40, 8);
        memcpy(&disp_addr, req + 48, 8);
        uint64_t pages = memory->page_size ? (sz + memory->page_size - 1) / memory->page_size : 0;
        disp_cnt = pages;
        uint32_t rc = 0;
        if (disp_addr && pages && pages <= (1u << 20)) {
            uint32_t *disps = calloc((size_t)pages, sizeof(uint32_t));
            if (!disps) rc = DARWIN_KERN_NO_SPACE;
            else {
                for (uint64_t i = 0; i < pages; ++i) {
                    size_t idx;
                    if (mm_find_region(memory, addr + i * memory->page_size, &idx)) disps[i] = 1u;
                }
                if (guest_copy_out(memory, disp_addr, disps, (size_t)pages * sizeof(uint32_t)))
                    rc = DARWIN_KERN_INVALID_ADDRESS;
                free(disps);
            }
        }
        uint8_t out_buf[52] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 44, .local_port = local, .id = 4920};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        memcpy(out_buf + 32, &rc, 4);
        memcpy(out_buf + 36, &disp_cnt, 8);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 44, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4822 && sent >= 40) { // mach_vm_deferred_reclamation_buffer_allocate
        uint32_t len = 0, max_len = 0;
        memcpy(&len, req + 32, 4);
        memcpy(&max_len, req + 36, 4);
        uint64_t want = max_len > len ? max_len : len;
        uint64_t pmask = memory->page_size ? memory->page_size - 1 : 16383;
        if (!want) want = pmask + 1;
        uint64_t alloc_sz = (want + pmask) & ~pmask;
        uint32_t rc = 0;
        uint64_t addr = 0, period = 0;
        if (alloc_sz > (UINT64_C(64) << 20)) {
            rc = DARWIN_KERN_INVALID_ARGUMENT;
        } else {
            GuestSyscall map = {.number = 222, .args = {0, alloc_sz, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
            int64_t mapped = kernel_darwin_linux_syscall(task, &map).value;
            if (mapped < 0) rc = DARWIN_KERN_NO_SPACE;
            else addr = (uint64_t)mapped;
        }
        uint8_t out_buf[60] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 52, .local_port = local, .id = 4922};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        memcpy(out_buf + 32, &rc, 4);
        memcpy(out_buf + 36, &addr, 8);
        memcpy(out_buf + 44, &period, 8);
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 52, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4823 || id == 4826) { // mach_vm_deferred_reclamation_buffer_flush / resize
        uint8_t out_buf[52] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 44, .local_port = local, .id = (int32_t)(id + 100)};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 44, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if (id == 4828) { // mach_vm_deferred_reclamation_buffer_query
        uint8_t out_buf[60] = {0};
        DarwinMachHeader hdr = {.bits = MACH_MOVE_SEND_ONCE << 8, .size = 52, .local_port = local, .id = 4928};
        if (capacity < sizeof(out_buf)) return MACH_RECEIVE_TOO_LARGE;
        memcpy(out_buf, &hdr, 24);
        out_buf[28] = 1;
        uint32_t trailer[2] = {0, 8};
        memcpy(out_buf + 52, trailer, 8);
        return guest_copy_out(memory, receive_address, out_buf, sizeof(out_buf)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    return DARWIN_MACH_SEND_INVALID_DEST;
}

int64_t darwin_mach_unmap(KernelTask *task, uint64_t start, uint64_t size) {
    if (!size) return 0;
    GuestSyscall call = {.number = 215, .args = {start, size}};
    return kernel_darwin_linux_syscall(task, &call).value;
}

int darwin_mach_vm(KernelTask *task, int64_t number, const uint64_t args[6]) {
    const GuestMemory *memory = task->process->memory;
    if (args[0] != DARWIN_TASK_SELF) return DARWIN_MACH_SEND_INVALID_DEST;
    const uint64_t mask = memory->page_size - 1;
    GuestSyscall call = {0};
    if (number == -10 || number == -15) { // mach_vm_allocate and anonymous mach_vm_map
        uint32_t flags = (uint32_t)args[number == -10 ? 3 : 4] & ~(uint32_t)DARWIN_VM_ALIAS_MASK;
        uint64_t protection = number == -10 ? DARWIN_PROT_DEFAULT : args[5];
        uint64_t alignment_mask = number == -10 || args[3] < mask ? mask : args[3];
        uint64_t address = 0;
        if ((protection & ~(uint64_t)DARWIN_PROT_ALL) || !args[2] || args[2] > INT64_MAX - mask ||
            alignment_mask > INT64_MAX || ((alignment_mask + 1) & alignment_mask))
            return DARWIN_KERN_INVALID_ARGUMENT;
        const uint64_t length = (args[2] + mask) & ~mask;
        const uint32_t allowed_flags = DARWIN_VM_FLAGS_RANDOM_ADDR | DARWIN_VM_FLAGS_PURGABLE |
                                       DARWIN_VM_FLAGS_MTE | 0x10u | 0x20u | 0x40u | 0x80u;
        const int skip_pre_read = (flags & ~allowed_flags) == DARWIN_VM_FLAGS_ANYWHERE &&
                                  (flags & DARWIN_VM_FLAGS_RANDOM_ADDR);
        if (!skip_pre_read) {
            kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
            int addr_bad = guest_copy_in(memory, args[1], &address, sizeof(address)) ||
                           guest_memory_prefix(memory, (GuestAddress){args[1]}, sizeof(address), GUEST_WRITE) != sizeof(address);
            kernel_lock_release(task);
            if (addr_bad)
                return DARWIN_KERN_INVALID_ADDRESS;
        }
        if (number == -15 && (flags & ~allowed_flags) == DARWIN_VM_FLAGS_OVERWRITE) {
            // A fixed request can replace an existing anonymous guest mapping. Never pass a
            // fixed host address through for a range the guest has not already mapped.
            kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
            int anon_ok = !(address & alignment_mask) &&
                          guest_memory_prefix(memory, (GuestAddress){address}, length, GUEST_ANONYMOUS) == length &&
                          !(address < args[1] + sizeof(address) && args[1] < address + length);
            kernel_lock_release(task);
            if (!anon_ok)
                return DARWIN_KERN_INVALID_ADDRESS;
            call = (GuestSyscall){.number = 222, .args = {address, length, protection,
                                  2 | DARWIN_MAP_FIXED | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
            int64_t mapped = kernel_darwin_linux_syscall(task, &call).value;
            return mapped < 0 ? DARWIN_KERN_NO_SPACE : DARWIN_KERN_SUCCESS;
        }
        if (!(flags & ~allowed_flags)) {
            // VM_FLAGS_FIXED (0): the address, truncated to a page, and only where nothing is mapped.
            call = (GuestSyscall){.number = 222,
                                  .args = {address & ~alignment_mask, length, protection,
                                           2 | LINUX_MAP_ANONYMOUS | LINUX_MAP_FIXED_NOREPLACE, UINT64_MAX, 0}};
            int64_t mapped = kernel_darwin_linux_syscall(task, &call).value;
            return mapped < 0 ? DARWIN_KERN_NO_SPACE : DARWIN_KERN_SUCCESS;
        }
        if ((flags & ~allowed_flags) != DARWIN_VM_FLAGS_ANYWHERE)
            return DARWIN_KERN_NOT_SUPPORTED;
        const uint64_t padding = alignment_mask - mask;
        if (length > INT64_MAX - padding) return DARWIN_KERN_NO_SPACE;
        uint64_t hint = flags & DARWIN_VM_FLAGS_RANDOM_ADDR ? 0 : address & ~alignment_mask;
        if (padding) {
            const uint64_t map_args[6] = {hint, length, protection, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0};
            int64_t direct = kernel_mem_map_aligned(task, map_args, alignment_mask + 1u);
            if (direct >= 0) {
                address = (uint64_t)direct;
                kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
                int out_bad = guest_copy_out(memory, args[1], &address, sizeof(address));
                kernel_lock_release(task);
                if (!out_bad) return DARWIN_KERN_SUCCESS;
                darwin_mach_unmap(task, address, length);
                return DARWIN_KERN_INVALID_ADDRESS;
            }
            if (direct != -LINUX_ENOSYS) return DARWIN_KERN_NO_SPACE;
        }
        const uint64_t reservation = length + padding;
        call = (GuestSyscall){.number = 222,
                              .args = {hint, reservation, protection, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
        int64_t mapped = kernel_darwin_linux_syscall(task, &call).value;
        if (mapped < 0) return DARWIN_KERN_NO_SPACE;
        const uint64_t start = (uint64_t)mapped;
        address = (start + alignment_mask) & ~alignment_mask;
        const uint64_t before = address - start, after = padding - before;
        if (darwin_mach_unmap(task, start, before)) {
            darwin_mach_unmap(task, start, reservation);
            return DARWIN_KERN_NO_SPACE;
        }
        if (darwin_mach_unmap(task, address + length, after)) {
            darwin_mach_unmap(task, address, length + after);
            return DARWIN_KERN_NO_SPACE;
        }
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int out_bad = guest_copy_out(memory, args[1], &address, sizeof(address));
        kernel_lock_release(task);
        if (!out_bad) return DARWIN_KERN_SUCCESS;
        darwin_mach_unmap(task, address, length);
        return DARWIN_KERN_INVALID_ADDRESS;
    }

    if (number == -14) {
        if ((args[3] & ~UINT64_C(1)) || (args[4] & ~(uint64_t)(DARWIN_PROT_ALL | 0x10u)))
            return DARWIN_KERN_NOT_SUPPORTED;
        if (args[3]) return DARWIN_KERN_SUCCESS; // set_maximum
    }
    if (!args[2]) return DARWIN_KERN_SUCCESS;
    uint64_t prefix = args[1] & mask;
    if (args[2] > UINT64_MAX - prefix) return DARWIN_KERN_INVALID_ADDRESS;
    call = (GuestSyscall){.number = number == -12 ? 215 : 226,
                          .args = {args[1] - prefix, args[2] + prefix, args[4] & DARWIN_PROT_ALL}};
    int64_t result = kernel_darwin_linux_syscall(task, &call).value;
    if (result == 0) return DARWIN_KERN_SUCCESS;
    return result == -LINUX_EACCES ? DARWIN_KERN_PROTECTION_FAILURE : DARWIN_KERN_INVALID_ADDRESS;
}
