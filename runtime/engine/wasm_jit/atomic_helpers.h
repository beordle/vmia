#ifndef ELF_RUNTIME_ENGINE_WASM_JIT_ATOMIC_HELPERS_H
#define ELF_RUNTIME_ENGINE_WASM_JIT_ATOMIC_HELPERS_H

#include <stddef.h>
#include <stdint.h>

static inline uint32_t wasm_atomic_width(uint32_t sub) {
    if (sub == 0x00u || sub == 0x01u) return 4u;
    if (sub == 0x02u) return 8u;
    if (sub >= 0x10u && sub <= 0x16u) {
        static const uint8_t w[7] = {4, 8, 1, 2, 1, 2, 4};
        return w[sub - 0x10u];
    }
    if (sub >= 0x17u && sub <= 0x1du) {
        static const uint8_t w[7] = {4, 8, 1, 2, 1, 2, 4};
        return w[sub - 0x17u];
    }
    if (sub >= 0x1eu && sub <= 0x4eu) {
        static const uint8_t w[7] = {4, 8, 1, 2, 1, 2, 4};
        return w[(sub - 0x1eu) % 7u];
    }
    return 0u;
}

static inline void wasm_atomic_fence_impl(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static inline uint64_t wasm_atomic_load_impl(uint8_t *mem, uint64_t ea, uint32_t sub) {
    void *p = mem + ea;
    switch (sub) {
    case 0x10u: case 0x16u: return (uint64_t)__atomic_load_n((uint32_t *)p, __ATOMIC_SEQ_CST);
    case 0x11u:             return __atomic_load_n((uint64_t *)p, __ATOMIC_SEQ_CST);
    case 0x12u: case 0x14u: return (uint64_t)__atomic_load_n((uint8_t *)p, __ATOMIC_SEQ_CST);
    case 0x13u: case 0x15u: return (uint64_t)__atomic_load_n((uint16_t *)p, __ATOMIC_SEQ_CST);
    default: return 0u;
    }
}

static inline void wasm_atomic_store_impl(uint8_t *mem, uint64_t ea, uint32_t sub, uint64_t val) {
    void *p = mem + ea;
    switch (sub) {
    case 0x17u: case 0x1du: __atomic_store_n((uint32_t *)p, (uint32_t)val, __ATOMIC_SEQ_CST); break;
    case 0x18u:             __atomic_store_n((uint64_t *)p, val, __ATOMIC_SEQ_CST); break;
    case 0x19u: case 0x1bu: __atomic_store_n((uint8_t *)p, (uint8_t)val, __ATOMIC_SEQ_CST); break;
    case 0x1au: case 0x1cu: __atomic_store_n((uint16_t *)p, (uint16_t)val, __ATOMIC_SEQ_CST); break;
    default: break;
    }
}

static inline uint64_t wasm_atomic_rmw_impl(uint8_t *mem, uint64_t ea, uint32_t sub, uint64_t val) {
    void *p = mem + ea;
    uint32_t op = (sub - 0x1eu) / 7u; // 0=add, 1=sub, 2=and, 3=or, 4=xor, 5=xchg
    uint32_t w = wasm_atomic_width(sub);
    if (w == 1u) {
        uint8_t v = (uint8_t)val;
        switch (op) {
        case 0: return __atomic_fetch_add((uint8_t *)p, v, __ATOMIC_SEQ_CST);
        case 1: return __atomic_fetch_sub((uint8_t *)p, v, __ATOMIC_SEQ_CST);
        case 2: return __atomic_fetch_and((uint8_t *)p, v, __ATOMIC_SEQ_CST);
        case 3: return __atomic_fetch_or((uint8_t *)p, v, __ATOMIC_SEQ_CST);
        case 4: return __atomic_fetch_xor((uint8_t *)p, v, __ATOMIC_SEQ_CST);
        default: return __atomic_exchange_n((uint8_t *)p, v, __ATOMIC_SEQ_CST);
        }
    }
    if (w == 2u) {
        uint16_t v = (uint16_t)val;
        switch (op) {
        case 0: return __atomic_fetch_add((uint16_t *)p, v, __ATOMIC_SEQ_CST);
        case 1: return __atomic_fetch_sub((uint16_t *)p, v, __ATOMIC_SEQ_CST);
        case 2: return __atomic_fetch_and((uint16_t *)p, v, __ATOMIC_SEQ_CST);
        case 3: return __atomic_fetch_or((uint16_t *)p, v, __ATOMIC_SEQ_CST);
        case 4: return __atomic_fetch_xor((uint16_t *)p, v, __ATOMIC_SEQ_CST);
        default: return __atomic_exchange_n((uint16_t *)p, v, __ATOMIC_SEQ_CST);
        }
    }
    if (w == 4u) {
        uint32_t v = (uint32_t)val;
        switch (op) {
        case 0: return __atomic_fetch_add((uint32_t *)p, v, __ATOMIC_SEQ_CST);
        case 1: return __atomic_fetch_sub((uint32_t *)p, v, __ATOMIC_SEQ_CST);
        case 2: return __atomic_fetch_and((uint32_t *)p, v, __ATOMIC_SEQ_CST);
        case 3: return __atomic_fetch_or((uint32_t *)p, v, __ATOMIC_SEQ_CST);
        case 4: return __atomic_fetch_xor((uint32_t *)p, v, __ATOMIC_SEQ_CST);
        default: return __atomic_exchange_n((uint32_t *)p, v, __ATOMIC_SEQ_CST);
        }
    }
    switch (op) {
    case 0: return __atomic_fetch_add((uint64_t *)p, val, __ATOMIC_SEQ_CST);
    case 1: return __atomic_fetch_sub((uint64_t *)p, val, __ATOMIC_SEQ_CST);
    case 2: return __atomic_fetch_and((uint64_t *)p, val, __ATOMIC_SEQ_CST);
    case 3: return __atomic_fetch_or((uint64_t *)p, val, __ATOMIC_SEQ_CST);
    case 4: return __atomic_fetch_xor((uint64_t *)p, val, __ATOMIC_SEQ_CST);
    default: return __atomic_exchange_n((uint64_t *)p, val, __ATOMIC_SEQ_CST);
    }
}

static inline uint64_t wasm_atomic_cmpxchg_impl(uint8_t *mem, uint64_t ea, uint32_t sub,
                                                uint64_t exp, uint64_t rep) {
    void *p = mem + ea;
    uint32_t w = wasm_atomic_width(sub);
    if (w == 1u) {
        uint8_t e = (uint8_t)exp;
        (void)__atomic_compare_exchange_n((uint8_t *)p, &e, (uint8_t)rep, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        return e;
    }
    if (w == 2u) {
        uint16_t e = (uint16_t)exp;
        (void)__atomic_compare_exchange_n((uint16_t *)p, &e, (uint16_t)rep, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        return e;
    }
    if (w == 4u) {
        uint32_t e = (uint32_t)exp;
        (void)__atomic_compare_exchange_n((uint32_t *)p, &e, (uint32_t)rep, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        return e;
    }
    uint64_t e = exp;
    (void)__atomic_compare_exchange_n((uint64_t *)p, &e, rep, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return e;
}

#endif
