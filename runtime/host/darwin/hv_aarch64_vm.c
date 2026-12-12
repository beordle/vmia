// Hardware vCPU setup and Stage-1 page tables shared by the Darwin HV runtimes.
#include "host/darwin/hv_aarch64_vm.h"

#include <dlfcn.h>
#include <string.h>

int hv_aarch64_api_load(HvApi *api) {
    if (api->lib) return 0;
    void *lib = dlopen("/System/Library/Frameworks/Hypervisor.framework/Hypervisor", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return -1;
#define LOAD(field, sym) \
    do { \
        *(void **)(&api->field) = dlsym(lib, sym); \
        if (!api->field) { dlclose(lib); memset(api, 0, sizeof(*api)); return -1; } \
    } while (0)
    LOAD(vm_get_max_vcpu_count, "hv_vm_get_max_vcpu_count");
    LOAD(vm_create, "hv_vm_create");
    LOAD(vm_destroy, "hv_vm_destroy");
    LOAD(vm_map, "hv_vm_map");
    LOAD(vm_unmap, "hv_vm_unmap");
    LOAD(vcpu_create, "hv_vcpu_create");
    LOAD(vcpu_destroy, "hv_vcpu_destroy");
    LOAD(vcpu_run, "hv_vcpu_run");
    LOAD(vcpus_exit, "hv_vcpus_exit");
    LOAD(get_reg, "hv_vcpu_get_reg");
    LOAD(set_reg, "hv_vcpu_set_reg");
    LOAD(get_sys, "hv_vcpu_get_sys_reg");
    LOAD(set_sys, "hv_vcpu_set_sys_reg");
    LOAD(get_simd, "hv_vcpu_get_simd_fp_reg");
    LOAD(set_simd, "hv_vcpu_set_simd_fp_reg");
    LOAD(set_vtimer_mask, "hv_vcpu_set_vtimer_mask");
    LOAD(set_vtimer_offset, "hv_vcpu_set_vtimer_offset");
#undef LOAD
    api->lib = lib;
    return 0;
}

void hv_aarch64_init_vectors(uint32_t *el1) {
    // VBAR_EL1 + 0x400: Lower EL (AArch64) synchronous exception -> VMIA exception HVC
    el1[0x400 / 4] = HV_EXCEPTION_HVC;
    el1[0x404 / 4] = 0xD69F03E0u; // eret
    // VBAR_EL1 + 0x408: TLB flush + eret (used after demand-map / mprotect / munmap / execve)
    el1[0x408 / 4] = 0xD5033A9Fu; // dsb ishst
    el1[0x40C / 4] = 0xD508871Fu; // tlbi vmalle1
    el1[0x410 / 4] = 0xD5033B9Fu; // dsb ish
    el1[0x414 / 4] = 0xD5033FDFu; // isb
    el1[0x418 / 4] = 0xD69F03E0u; // eret
    // VBAR_EL1 + 0x480 / 0x500 / 0x580: IRQ / FIQ / SError from Lower EL -> VMIA exception HVC
    el1[0x480 / 4] = HV_EXCEPTION_HVC;
    el1[0x500 / 4] = HV_EXCEPTION_HVC;
    el1[0x580 / 4] = HV_EXCEPTION_HVC;
}

void hv_aarch64_prepare_vcpu(const HvApi *api, hv_vcpu_t cpu, uint64_t vector_base,
                             unsigned page_shift, uint64_t tcr_extra, uint64_t sctlr_extra) {
    api->set_sys(cpu, HV_SYS_CPACR_EL1, 3ULL << 20);
    api->set_sys(cpu, HV_SYS_MAIR_EL1, 0xFFULL);
    // T0SZ=17 (47-bit VA, 128 TiB), IRGN0/ORGN0=WBWA, SH0=Inner, TG0=4 or 16 KiB, EPD1=1, IPS=40-bit, AS=16-bit ASID
    uint64_t granule = page_shift == 12 ? 0 : (2ULL << 14);
    uint64_t tcr = 17ULL | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | granule |
                   (1ULL << 23) | (2ULL << 32) | (1ULL << 36);
    api->set_sys(cpu, HV_SYS_TCR_EL1, tcr | tcr_extra);
    api->set_sys(cpu, HV_SYS_TTBR1_EL1, 0);
    api->set_sys(cpu, HV_SYS_VBAR_EL1, vector_base);
    api->set_sys(cpu, HV_SYS_CNTKCTL_EL1, 0x3ULL); // EL0PCTEN | EL0VCTEN
    uint64_t sctlr = (1ULL << 0) | (1ULL << 2) | (1ULL << 12) | (1ULL << 14) | (1ULL << 15) | (1ULL << 26);
    api->set_sys(cpu, HV_SYS_SCTLR_EL1, sctlr | sctlr_extra);
    api->set_sys(cpu, HV_SYS_SP_EL1, vector_base + HV_PAGE_SIZE);
    api->set_sys(cpu, HV_SYS_CNTV_CTL_EL0, 0);
    api->set_reg(cpu, HV_REG_CPSR, 0x3C5ULL); // EL1h
}

uint64_t *hv_aarch64_page_entry(void *pool, uint64_t pool_ipa, size_t count, size_t *used,
                                uint64_t *root, uint64_t va, int create) {
    uint64_t *table = root;
    for (int shift = HV_PAGE_SHIFT + 22; shift > HV_PAGE_SHIFT; shift -= 11) {
        uint64_t *entry = &table[(va >> shift) & (HV_PT_ENTRIES - 1)];
        if (!(*entry & PTE_VALID)) {
            if (!create || *used >= count) return NULL;
            uint64_t ipa = pool_ipa + *used * HV_PAGE_SIZE;
            memset((unsigned char *)pool + *used * HV_PAGE_SIZE, 0, HV_PAGE_SIZE);
            ++*used;
            *entry = (ipa & HV_PAGE_ADDRESS_MASK) | PTE_VALID | PTE_TABLE;
        }
        table = (uint64_t *)((unsigned char *)pool + ((*entry & HV_PAGE_ADDRESS_MASK) - pool_ipa));
    }
    return &table[(va >> HV_PAGE_SHIFT) & (HV_PT_ENTRIES - 1)];
}
