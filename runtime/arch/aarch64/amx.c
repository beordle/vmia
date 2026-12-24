#include "arch/aarch64/amx.h"

#include <string.h>

static inline float amx_fmaf(float a, float b, float c) {
#if defined(__aarch64__) || defined(__FMA__)
    return __builtin_fmaf(a, b, c);
#else
    return (float)((double)a * (double)b + (double)c);
#endif
}

static inline double amx_fma(double a, double b, double c) {
#if defined(__aarch64__) || defined(__FMA__)
    return __builtin_fma(a, b, c);
#else
    return a * b + c;
#endif
}

// Apple AMX instruction encodings: 0x00201000 | (op << 5) | rt
// Reference: Apple AMX instruction set (op 0..22).
enum {
    AMX_OP_LDX    = 0,
    AMX_OP_LDY    = 1,
    AMX_OP_STX    = 2,
    AMX_OP_STY    = 3,
    AMX_OP_LDZ    = 4,
    AMX_OP_STZ    = 5,
    AMX_OP_LDZI   = 6,
    AMX_OP_STZI   = 7,
    AMX_OP_EXTRX  = 8,
    AMX_OP_EXTRY  = 9,
    AMX_OP_FMA64  = 10,
    AMX_OP_FMS64  = 11,
    AMX_OP_FMA32  = 12,
    AMX_OP_FMS32  = 13,
    AMX_OP_MAC16  = 14,
    AMX_OP_FMA16  = 15,
    AMX_OP_FMS16  = 16,
    AMX_OP_SETCLR = 17,
    AMX_OP_VECINT = 18,
    AMX_OP_VECFP  = 19,
    AMX_OP_MATINT = 20,
    AMX_OP_MATFP  = 21,
    AMX_OP_GENLUT = 22,
};

static inline uint64_t amx_bits(uint64_t v, unsigned lo, unsigned width) {
    return (v >> lo) & ((UINT64_C(1) << width) - 1u);
}

static inline float load_f32(const uint8_t *p) {
    float v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline void store_f32(uint8_t *p, float v) {
    memcpy(p, &v, sizeof(v));
}

static inline double load_f64(const uint8_t *p) {
    double v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline void store_f64(uint8_t *p, double v) {
    memcpy(p, &v, sizeof(v));
}

static float f16_to_f32(uint16_t h) {
    uint32_t sign = ((uint32_t)h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1fu;
    uint32_t mant = h & 0x3ffu;
    uint32_t bits;
    if (exp == 0) {
        if (!mant) {
            bits = sign;
        } else {
            exp = 1;
            while (!(mant & 0x400u)) { mant <<= 1; --exp; }
            mant &= 0x3ffu;
            bits = sign | ((exp + 112u) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7f800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out;
    memcpy(&out, &bits, sizeof(out));
    return out;
}

static uint16_t f32_to_f16(float f) {
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    uint16_t sign = (uint16_t)((bits >> 16) & 0x8000u);
    int exp = (int)((bits >> 23) & 0xffu) - 127;
    uint32_t mant = bits & 0x7fffffu;
    if (exp == 128) return (uint16_t)(sign | 0x7c00u | (mant ? 0x200u | (mant >> 13) : 0));
    if (exp > 15) return (uint16_t)(sign | 0x7c00u);
    if (exp < -14) {
        if (exp < -24) return sign;
        mant |= 0x800000u;
        int shift = -14 - exp + 13;
        return (uint16_t)(sign | (mant >> shift));
    }
    return (uint16_t)(sign | ((uint16_t)(exp + 15) << 10) | (uint16_t)(mant >> 13));
}

// Parse a 7-bit AMX writemask (2-bit mode, 5-bit val) into a bitmask over `lanes` (<= 64).
// Sets `*force_zero = 1` when mode 0 val 3/4/5 forces the lane contribution to zero.
static uint64_t amx_writemask7(unsigned mode, unsigned val, unsigned lanes, int *force_zero) {
    uint64_t all = lanes >= 64 ? ~UINT64_C(0) : ((UINT64_C(1) << lanes) - 1u);
    if (force_zero) *force_zero = 0;
    switch (mode) {
    case 0:
        if (val == 0) return all;
        if (val == 1) return all & UINT64_C(0xaaaaaaaaaaaaaaaa); // odd lanes
        if (val == 2) return all & UINT64_C(0x5555555555555555); // even lanes
        if (val == 3 || val == 4 || val == 5) {
            if (force_zero) *force_zero = 1;
            return all;
        }
        return 0;
    case 1:
        return val < lanes ? (UINT64_C(1) << val) : 0;
    case 2:
        if (val == 0 || val >= lanes) return all;
        return (UINT64_C(1) << val) - 1u;
    case 3:
        if (val == 0 || val >= lanes) return all;
        return all & ~((UINT64_C(1) << (lanes - val)) - 1u);
    default:
        return 0;
    }
}

static int amx_ldst_xy(uint8_t regs[8][64], uint64_t operand, int is_store,
                       AArch64AmxMemRead read_mem, AArch64AmxMemWrite write_mem, void *mem_ctx) {
    uint64_t addr = operand & AARCH64_AMX_ADDRESS;
    unsigned reg = (unsigned)amx_bits(operand, 56, 3);
    unsigned multiple = (unsigned)amx_bits(operand, AARCH64_AMX_PAIR_BIT, 1);
    unsigned count = multiple ? 2u : 1u;
    for (unsigned i = 0; i < count; ++i) {
        unsigned r = (reg + i) & 7u;
        int err = is_store ? write_mem(mem_ctx, addr + i * 64u, regs[r], 64)
                           : read_mem(mem_ctx, addr + i * 64u, regs[r], 64);
        if (err) return -1;
    }
    return 0;
}

static int amx_ldst_z(AArch64AmxState *amx, uint64_t operand, int is_store,
                      AArch64AmxMemRead read_mem, AArch64AmxMemWrite write_mem, void *mem_ctx) {
    uint64_t addr = operand & AARCH64_AMX_ADDRESS;
    unsigned row = (unsigned)amx_bits(operand, 56, 6);
    unsigned multiple = (unsigned)amx_bits(operand, AARCH64_AMX_PAIR_BIT, 1);
    unsigned count = multiple ? 2u : 1u;
    for (unsigned i = 0; i < count; ++i) {
        unsigned r = (row + i) & 63u;
        int err = is_store ? write_mem(mem_ctx, addr + i * 64u, amx->z[r], 64)
                           : read_mem(mem_ctx, addr + i * 64u, amx->z[r], 64);
        if (err) return -1;
    }
    return 0;
}

static int amx_ldst_zi(AArch64AmxState *amx, uint64_t operand, int is_store,
                       AArch64AmxMemRead read_mem, AArch64AmxMemWrite write_mem, void *mem_ctx) {
    uint64_t addr = operand & AARCH64_AMX_ADDRESS;
    unsigned row = (unsigned)amx_bits(operand, 56, 6);
    unsigned right = row & 1u;
    unsigned base_row = row & ~1u;
    uint8_t buf[64];
    if (!is_store) {
        if (read_mem(mem_ctx, addr, buf, 64)) return -1;
        for (unsigned i = 0; i < 16; ++i) {
            unsigned r = base_row + (i & 1u);
            unsigned col = right * 32u + (i >> 1) * 4u;
            memcpy(&amx->z[r][col], &buf[i * 4u], 4);
        }
    } else {
        for (unsigned i = 0; i < 16; ++i) {
            unsigned r = base_row + (i & 1u);
            unsigned col = right * 32u + (i >> 1) * 4u;
            memcpy(&buf[i * 4u], &amx->z[r][col], 4);
        }
        if (write_mem(mem_ctx, addr, buf, 64)) return -1;
    }
    return 0;
}

static void amx_extr_xy(AArch64AmxState *amx, uint64_t operand, int is_extry) {
    unsigned generic = (unsigned)amx_bits(operand, 26, 1);
    if (!generic) {
        if (amx_bits(operand, 27, 1)) return;
        unsigned z_row = (unsigned)amx_bits(operand, 20, 6);
        unsigned wmode = (unsigned)amx_bits(operand, 46, 2);
        unsigned wval = (unsigned)amx_bits(operand, 41, 5);
        int force_zero = 0;
        if (!is_extry) {
            // EXTRX (bit26=0): horizontal row extraction Z[z_row] -> X[x_off]
            unsigned x_off = (unsigned)amx_bits(operand, 10, 9);
            unsigned lw = (unsigned)amx_bits(operand, 28, 2); // 0=64b, 1=32b, 2=16b, 3=8b
            unsigned elem = 8u >> lw;
            unsigned count = 64u / elem;
            uint64_t mask = amx_writemask7(wmode, wval, count, &force_zero);
            uint8_t *x_flat = &amx->x[0][0];
            for (unsigned i = 0; i < count; ++i) {
                if (!(mask & (UINT64_C(1) << i))) continue;
                for (unsigned b = 0; b < elem; ++b)
                    x_flat[(x_off + i * elem + b) & 511u] = force_zero ? 0 : amx->z[z_row][i * elem + b];
            }
        } else {
            // EXTRY (bit26=0): vertical column extraction Z -> Y[y_off]
            unsigned y_off = (unsigned)amx_bits(operand, 0, 9);
            unsigned lw = (unsigned)amx_bits(operand, 28, 2); // 0=64b, 1=32b, 2=16b, 3=8b
            unsigned elem = 8u >> lw;
            unsigned count = 64u / elem;
            unsigned step = elem;
            unsigned row_off = z_row & (step - 1u);
            unsigned col = (z_row / step) * elem;
            uint64_t mask = amx_writemask7(wmode, wval, count, &force_zero);
            uint8_t *y_flat = &amx->y[0][0];
            for (unsigned i = 0; i < count; ++i) {
                if (!(mask & (UINT64_C(1) << i))) continue;
                unsigned r = (row_off + i * step) & 63u;
                for (unsigned b = 0; b < elem; ++b)
                    y_flat[(y_off + i * elem + b) & 511u] = force_zero ? 0 : amx->z[r][(col + b) & 63u];
            }
        }
        return;
    }
    // Generic mode (bit26=1): bit10 selects target Y (1) vs X (0) for EXTRY;
    // EXTRX generic is horizontal, EXTRY generic is vertical.
    unsigned to_y = is_extry ? (unsigned)amx_bits(operand, 10, 1) : 0u;
    unsigned dst_off = to_y ? (unsigned)amx_bits(operand, 0, 9) : (unsigned)amx_bits(operand, 10, 9);
    unsigned z_row = (unsigned)amx_bits(operand, 20, 6);
    uint8_t *dst_flat = to_y ? &amx->y[0][0] : &amx->x[0][0];
    if (!is_extry) {
        for (unsigned b = 0; b < 64; ++b)
            dst_flat[(dst_off + b) & 511u] = amx->z[z_row][b];
    } else {
        unsigned lw = (unsigned)amx_bits(operand, 28, 2);
        unsigned elem = 8u >> lw;
        unsigned count = 64u / elem;
        unsigned step = elem;
        unsigned row_off = z_row & (step - 1u);
        unsigned col = (z_row / step) * elem;
        for (unsigned i = 0; i < count; ++i) {
            unsigned r = (row_off + i * step) & 63u;
            for (unsigned b = 0; b < elem; ++b)
                dst_flat[(dst_off + i * elem + b) & 511u] = amx->z[r][(col + b) & 63u];
        }
    }
}

static void amx_fma64(AArch64AmxState *amx, uint64_t operand, int sub) {
    unsigned y_off = (unsigned)amx_bits(operand, 0, 9);
    unsigned x_off = (unsigned)amx_bits(operand, 10, 9);
    unsigned z_row = (unsigned)amx_bits(operand, 20, 6);
    unsigned skip_z = (unsigned)amx_bits(operand, 27, 1);
    unsigned skip_y = (unsigned)amx_bits(operand, 28, 1);
    unsigned skip_x = (unsigned)amx_bits(operand, 29, 1);
    unsigned vec_mode = (unsigned)amx_bits(operand, 63, 1);
    int x_zero = 0, y_zero = 0;
    uint64_t x_mask = amx_writemask7((unsigned)amx_bits(operand, 46, 2), (unsigned)amx_bits(operand, 41, 5), 8, &x_zero);
    uint64_t y_mask = vec_mode ? UINT64_C(0xff)
                               : amx_writemask7((unsigned)amx_bits(operand, 37, 2), (unsigned)amx_bits(operand, 32, 5), 8, &y_zero);
    const uint8_t *x_flat = &amx->x[0][0];
    const uint8_t *y_flat = &amx->y[0][0];
    int zero_prod = (skip_x && skip_y) || x_zero || y_zero;
    double xv[8], yv[8];
    for (unsigned i = 0; i < 8; ++i) {
        xv[i] = skip_x ? 1.0 : load_f64(&x_flat[(x_off + i * 8u) & 511u]);
        yv[i] = skip_y ? 1.0 : load_f64(&y_flat[(y_off + i * 8u) & 511u]);
    }
    if (vec_mode) {
        for (unsigned j = 0; j < 8; ++j) {
            if (!(x_mask & (UINT64_C(1) << j))) continue;
            double acc = skip_z ? 0.0 : load_f64(&amx->z[z_row][j * 8u]);
            double res = zero_prod ? acc : amx_fma(sub ? -xv[j] : xv[j], yv[j], acc);
            store_f64(&amx->z[z_row][j * 8u], res);
        }
    } else {
        unsigned z_sub = z_row & 7u;
        for (unsigned i = 0; i < 8; ++i) {
            if (!(y_mask & (UINT64_C(1) << i))) continue;
            unsigned r = (i * 8u + z_sub) & 63u;
            for (unsigned j = 0; j < 8; ++j) {
                if (!(x_mask & (UINT64_C(1) << j))) continue;
                double acc = skip_z ? 0.0 : load_f64(&amx->z[r][j * 8u]);
                double res = zero_prod ? acc : amx_fma(sub ? -xv[j] : xv[j], yv[i], acc);
                store_f64(&amx->z[r][j * 8u], res);
            }
        }
    }
}

static void amx_fma32(AArch64AmxState *amx, uint64_t operand, int sub) {
    unsigned y_off = (unsigned)amx_bits(operand, 0, 9);
    unsigned x_off = (unsigned)amx_bits(operand, 10, 9);
    unsigned z_row = (unsigned)amx_bits(operand, 20, 6);
    unsigned skip_z = (unsigned)amx_bits(operand, 27, 1);
    unsigned skip_y = (unsigned)amx_bits(operand, 28, 1);
    unsigned skip_x = (unsigned)amx_bits(operand, 29, 1);
    unsigned y_f16 = (unsigned)amx_bits(operand, 60, 1);
    unsigned x_f16 = (unsigned)amx_bits(operand, 61, 1);
    unsigned vec_mode = (unsigned)amx_bits(operand, 63, 1);
    int x_zero = 0, y_zero = 0;
    uint64_t x_mask = amx_writemask7((unsigned)amx_bits(operand, 46, 2), (unsigned)amx_bits(operand, 41, 5), 16, &x_zero);
    uint64_t y_mask = vec_mode ? UINT64_C(0xffff)
                               : amx_writemask7((unsigned)amx_bits(operand, 37, 2), (unsigned)amx_bits(operand, 32, 5), 16, &y_zero);
    const uint8_t *x_flat = &amx->x[0][0];
    const uint8_t *y_flat = &amx->y[0][0];
    int zero_prod = (skip_x && skip_y) || x_zero || y_zero;
    float xv[16], yv[16];
    for (unsigned i = 0; i < 16; ++i) {
        if (skip_x) {
            xv[i] = 1.0f;
        } else if (x_f16) {
            uint16_t h = 0;
            memcpy(&h, &x_flat[(x_off + i * 2u) & 511u], 2);
            xv[i] = f16_to_f32(h);
        } else {
            xv[i] = load_f32(&x_flat[(x_off + i * 4u) & 511u]);
        }
        if (skip_y) {
            yv[i] = 1.0f;
        } else if (y_f16) {
            uint16_t h = 0;
            memcpy(&h, &y_flat[(y_off + i * 2u) & 511u], 2);
            yv[i] = f16_to_f32(h);
        } else {
            yv[i] = load_f32(&y_flat[(y_off + i * 4u) & 511u]);
        }
    }
    if (vec_mode) {
        for (unsigned j = 0; j < 16; ++j) {
            if (!(x_mask & (UINT64_C(1) << j))) continue;
            float acc = skip_z ? 0.0f : load_f32(&amx->z[z_row][j * 4u]);
            float res = zero_prod ? acc : amx_fmaf(sub ? -xv[j] : xv[j], yv[j], acc);
            store_f32(&amx->z[z_row][j * 4u], res);
        }
    } else {
        unsigned z_sub = z_row & 3u;
        for (unsigned i = 0; i < 16; ++i) {
            if (!(y_mask & (UINT64_C(1) << i))) continue;
            unsigned r = (i * 4u + z_sub) & 63u;
            for (unsigned j = 0; j < 16; ++j) {
                if (!(x_mask & (UINT64_C(1) << j))) continue;
                float acc = skip_z ? 0.0f : load_f32(&amx->z[r][j * 4u]);
                float res = zero_prod ? acc : amx_fmaf(sub ? -xv[j] : xv[j], yv[i], acc);
                store_f32(&amx->z[r][j * 4u], res);
            }
        }
    }
}

static void amx_fma16(AArch64AmxState *amx, uint64_t operand, int sub) {
    unsigned y_off = (unsigned)amx_bits(operand, 0, 9);
    unsigned x_off = (unsigned)amx_bits(operand, 10, 9);
    unsigned z_row = (unsigned)amx_bits(operand, 20, 6);
    unsigned skip_z = (unsigned)amx_bits(operand, 27, 1);
    unsigned skip_y = (unsigned)amx_bits(operand, 28, 1);
    unsigned skip_x = (unsigned)amx_bits(operand, 29, 1);
    unsigned f32_z = (unsigned)amx_bits(operand, AARCH64_AMX_PAIR_BIT, 1);
    unsigned vec_mode = (unsigned)amx_bits(operand, 63, 1);
    int x_zero = 0, y_zero = 0;
    uint64_t x_mask = amx_writemask7((unsigned)amx_bits(operand, 46, 2), (unsigned)amx_bits(operand, 41, 5), 32, &x_zero);
    uint64_t y_mask = vec_mode ? UINT64_C(0xffffffff)
                               : amx_writemask7((unsigned)amx_bits(operand, 37, 2), (unsigned)amx_bits(operand, 32, 5), 32, &y_zero);
    const uint8_t *x_flat = &amx->x[0][0];
    const uint8_t *y_flat = &amx->y[0][0];
    int zero_prod = (skip_x && skip_y) || x_zero || y_zero;
    float xv[32], yv[32];
    for (unsigned i = 0; i < 32; ++i) {
        uint16_t xh = 0, yh = 0;
        memcpy(&xh, &x_flat[(x_off + i * 2u) & 511u], 2);
        memcpy(&yh, &y_flat[(y_off + i * 2u) & 511u], 2);
        xv[i] = skip_x ? 1.0f : f16_to_f32(xh);
        yv[i] = skip_y ? 1.0f : f16_to_f32(yh);
    }
    if (vec_mode) {
        for (unsigned j = 0; j < 32; ++j) {
            if (!(x_mask & (UINT64_C(1) << j))) continue;
            if (f32_z) {
                unsigned r = (z_row & ~1u) + (j & 1u);
                unsigned col = (j >> 1) * 4u;
                float acc = skip_z ? 0.0f : load_f32(&amx->z[r][col]);
                float res = zero_prod ? acc : amx_fmaf(sub ? -xv[j] : xv[j], yv[j], acc);
                store_f32(&amx->z[r][col], res);
            } else {
                uint16_t zh = 0;
                memcpy(&zh, &amx->z[z_row][j * 2u], 2);
                float acc = skip_z ? 0.0f : f16_to_f32(zh);
                float res = zero_prod ? acc : amx_fmaf(sub ? -xv[j] : xv[j], yv[j], acc);
                uint16_t out = f32_to_f16(res);
                memcpy(&amx->z[z_row][j * 2u], &out, 2);
            }
        }
    } else {
        unsigned z_sub = z_row & 1u;
        for (unsigned i = 0; i < 32; ++i) {
            if (!(y_mask & (UINT64_C(1) << i))) continue;
            unsigned r = (i * 2u + z_sub) & 63u;
            for (unsigned j = 0; j < 32; ++j) {
                if (!(x_mask & (UINT64_C(1) << j))) continue;
                uint16_t zh = 0;
                memcpy(&zh, &amx->z[r][j * 2u], 2);
                float acc = skip_z ? 0.0f : f16_to_f32(zh);
                float res = zero_prod ? acc : amx_fmaf(sub ? -xv[j] : xv[j], yv[i], acc);
                uint16_t out = f32_to_f16(res);
                memcpy(&amx->z[r][j * 2u], &out, 2);
            }
        }
    }
}

int aarch64_amx_memory(uint32_t insn, int *pair) {
    unsigned op = (insn >> 5) & 0x1fu;
    *pair = op <= AMX_OP_STZ;
    switch (op) {
    case AMX_OP_LDX: case AMX_OP_LDY: case AMX_OP_LDZ: case AMX_OP_LDZI: return 1;
    case AMX_OP_STX: case AMX_OP_STY: case AMX_OP_STZ: case AMX_OP_STZI: return 2;
    default: return 0;
    }
}

int aarch64_amx_exec(AArch64AmxState *amx, uint32_t insn, const uint64_t regs[31],
                     AArch64AmxMemRead read_mem, AArch64AmxMemWrite write_mem, void *mem_ctx) {
    if (!amx || (insn & 0xfffffc00u) != 0x00201000u) return -1;
    unsigned op = (insn >> 5) & 0x1fu;
    unsigned rt = insn & 0x1fu;
    if (op == AMX_OP_SETCLR) {
        if (rt == 0) {
            memset(amx, 0, sizeof(*amx));
            amx->active = 1;
        } else if (rt == 1) {
            memset(amx, 0, sizeof(*amx));
        }
        return 0;
    }
    uint64_t operand = rt < 31 ? regs[rt] : 0;
    switch (op) {
    case AMX_OP_LDX:   return amx_ldst_xy(amx->x, operand, 0, read_mem, write_mem, mem_ctx);
    case AMX_OP_LDY:   return amx_ldst_xy(amx->y, operand, 0, read_mem, write_mem, mem_ctx);
    case AMX_OP_STX:   return amx_ldst_xy(amx->x, operand, 1, read_mem, write_mem, mem_ctx);
    case AMX_OP_STY:   return amx_ldst_xy(amx->y, operand, 1, read_mem, write_mem, mem_ctx);
    case AMX_OP_LDZ:   return amx_ldst_z(amx, operand, 0, read_mem, write_mem, mem_ctx);
    case AMX_OP_STZ:   return amx_ldst_z(amx, operand, 1, read_mem, write_mem, mem_ctx);
    case AMX_OP_LDZI:  return amx_ldst_zi(amx, operand, 0, read_mem, write_mem, mem_ctx);
    case AMX_OP_STZI:  return amx_ldst_zi(amx, operand, 1, read_mem, write_mem, mem_ctx);
    case AMX_OP_EXTRX: amx_extr_xy(amx, operand, 0); return 0;
    case AMX_OP_EXTRY: amx_extr_xy(amx, operand, 1); return 0;
    case AMX_OP_FMA64: amx_fma64(amx, operand, 0); return 0;
    case AMX_OP_FMS64: amx_fma64(amx, operand, 1); return 0;
    case AMX_OP_FMA32: amx_fma32(amx, operand, 0); return 0;
    case AMX_OP_FMS32: amx_fma32(amx, operand, 1); return 0;
    case AMX_OP_FMA16: amx_fma16(amx, operand, 0); return 0;
    case AMX_OP_FMS16: amx_fma16(amx, operand, 1); return 0;
    default:
        return 0;
    }
}
