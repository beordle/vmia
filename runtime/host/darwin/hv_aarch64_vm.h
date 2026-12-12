#ifndef ELF_RUNTIME_DARWIN_HV_AARCH64_VM_H
#define ELF_RUNTIME_DARWIN_HV_AARCH64_VM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// ---- Hypervisor.framework ABI (Apple Silicon arm64) ---------------------------------------------

typedef int32_t hv_return_t;
typedef uint64_t hv_vcpu_t;
typedef uint64_t hv_ipa_t;
typedef uint64_t hv_memory_flags_t;
typedef void *hv_vm_config_t;
typedef void *hv_vcpu_config_t;

// Apple Silicon hv_simd_fp_uchar16_t is a 16-byte SIMD vector passed in Q0.
typedef unsigned char hv_simd_q_t __attribute__((ext_vector_type(16)));

enum {
    HV_OK = 0,
    HV_MEM_READ = 1ULL << 0,
    HV_MEM_WRITE = 1ULL << 1,
    HV_MEM_EXEC = 1ULL << 2,

    HV_EXIT_CANCELED = 0,
    HV_EXIT_EXCEPTION = 1,
    HV_EXIT_VTIMER = 2,

    HV_REG_X0 = 0,
    HV_REG_X1 = 1,
    HV_REG_X30 = 30,
    HV_REG_PC = 31,
    HV_REG_FPCR = 32,
    HV_REG_FPSR = 33,
    HV_REG_CPSR = 34,

    HV_SYS_SCTLR_EL1 = 0xC080,
    HV_SYS_MDSCR_EL1 = 0x8012,
    HV_SYS_CPACR_EL1 = 0xC082,
    HV_SYS_TTBR0_EL1 = 0xC100,
    HV_SYS_TTBR1_EL1 = 0xC101,
    HV_SYS_TCR_EL1 = 0xC102,
    HV_SYS_APIAKEYLO_EL1 = 0xC108,
    HV_SYS_APIAKEYHI_EL1 = 0xC109,
    HV_SYS_APIBKEYLO_EL1 = 0xC10A,
    HV_SYS_APIBKEYHI_EL1 = 0xC10B,
    HV_SYS_APDAKEYLO_EL1 = 0xC110,
    HV_SYS_APDAKEYHI_EL1 = 0xC111,
    HV_SYS_APDBKEYLO_EL1 = 0xC112,
    HV_SYS_APDBKEYHI_EL1 = 0xC113,
    HV_SYS_SPSR_EL1 = 0xC200,
    HV_SYS_ELR_EL1 = 0xC201,
    HV_SYS_SP_EL0 = 0xC208,
    HV_SYS_ESR_EL1 = 0xC290,
    HV_SYS_FAR_EL1 = 0xC300,
    HV_SYS_MAIR_EL1 = 0xC510,
    HV_SYS_VBAR_EL1 = 0xC600,
    HV_SYS_CNTKCTL_EL1 = 0xC708,
    HV_SYS_TPIDR_EL0 = 0xDE82,
    HV_SYS_TPIDRRO_EL0 = 0xDE83,
    HV_SYS_CNTV_CTL_EL0 = 0xDF19,
    HV_SYS_CNTV_CVAL_EL0 = 0xDF1A,
    HV_SYS_SP_EL1 = 0xE208,
};

typedef struct {
    uint64_t syndrome;
    uint64_t virtual_address;
    uint64_t physical_address;
} hv_vcpu_exit_exception_t;

typedef struct {
    uint32_t reason;
    uint32_t _pad;
    hv_vcpu_exit_exception_t exception;
} hv_vcpu_exit_t;

typedef struct {
    void *lib;
    hv_return_t (*vm_get_max_vcpu_count)(uint32_t *);
    hv_return_t (*vm_create)(hv_vm_config_t);
    hv_return_t (*vm_destroy)(void);
    hv_return_t (*vm_map)(void *, hv_ipa_t, size_t, hv_memory_flags_t);
    hv_return_t (*vm_unmap)(hv_ipa_t, size_t);
    hv_return_t (*vcpu_create)(hv_vcpu_t *, hv_vcpu_exit_t **, hv_vcpu_config_t);
    hv_return_t (*vcpu_destroy)(hv_vcpu_t);
    hv_return_t (*vcpu_run)(hv_vcpu_t);
    hv_return_t (*vcpus_exit)(hv_vcpu_t *, uint32_t);
    hv_return_t (*get_reg)(hv_vcpu_t, uint32_t, uint64_t *);
    hv_return_t (*set_reg)(hv_vcpu_t, uint32_t, uint64_t);
    hv_return_t (*get_sys)(hv_vcpu_t, uint16_t, uint64_t *);
    hv_return_t (*set_sys)(hv_vcpu_t, uint16_t, uint64_t);
    hv_return_t (*get_simd)(hv_vcpu_t, uint32_t, hv_simd_q_t *);
    hv_return_t (*set_simd)(hv_vcpu_t, uint32_t, hv_simd_q_t);
    hv_return_t (*set_vtimer_mask)(hv_vcpu_t, bool);
    hv_return_t (*set_vtimer_offset)(hv_vcpu_t, uint64_t);
} HvApi;

enum { HV_PAGE_SHIFT = 14, HV_PAGE_SIZE = 1 << HV_PAGE_SHIFT, HV_PT_ENTRIES = HV_PAGE_SIZE / sizeof(uint64_t) };

// HVC #0 is reserved for SMCCC and can consume a guest value in x0.
#define HV_EXCEPTION_HVC_IMMEDIATE 2u
#define HV_EXCEPTION_HVC (0xd4000002u | (HV_EXCEPTION_HVC_IMMEDIATE << 5))
#define HV_EL1_BASE UINT64_C(0x200000000)
#define HV_PAGE_ADDRESS_MASK UINT64_C(0x0000ffffffffc000)

static const uint64_t PTE_VALID = 1ULL << 0;
static const uint64_t PTE_TABLE = 1ULL << 1;
static const uint64_t PTE_PAGE = 1ULL << 1;
static const uint64_t PTE_AF = 1ULL << 10;
static const uint64_t PTE_SH_INNER = 3ULL << 8;
static const uint64_t PTE_AP_EL0_RW = 1ULL << 6;
static const uint64_t PTE_AP_EL0_RO = 3ULL << 6;
static const uint64_t PTE_UXN = 1ULL << 54;
static const uint64_t PTE_PXN = 1ULL << 53;

int hv_aarch64_api_load(HvApi *api);
void hv_aarch64_init_vectors(uint32_t *el1);
void hv_aarch64_prepare_vcpu(const HvApi *api, hv_vcpu_t cpu, uint64_t vector_base,
                             unsigned page_shift, uint64_t tcr_extra, uint64_t sctlr_extra);
uint64_t *hv_aarch64_page_entry(void *pool, uint64_t pool_ipa, size_t count, size_t *used,
                                uint64_t *root, uint64_t va, int create);

#endif
