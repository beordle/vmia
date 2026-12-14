// The x86-64 guest's registers as a debugger reads them (engine/shadow/gdb_rsp.h,
// refactor/40-vdebug.md): GDB's amd64 Linux target description (its features core, sse and
// linux), the `g` packet in that order, and lldb's qRegisterInfo for the same registers.
//
// The x87 and SSE registers are in the thread's XSAVE area (GuestContext.xsave, standard format):
// its legacy region as FXSAVE lays it out, and its header's XSTATE_BV, where a clear bit says the
// component is in its initial state and the region's bytes for it are stale (XSAVEOPT, XSAVEC).
#include "x86_64_internal.h"
#include "gdb_rsp.h"

#include <stdio.h>
#include <string.h>

enum {
    LEGACY_BYTES = 416, // FXSAVE's region up to the end of XMM15
    FX_FCW = 0, FX_FSW = 2, FX_FTW = 4, FX_FOP = 6, FX_FIP = 8, FX_FCS = 12, FX_FDP = 16, FX_FDS = 20,
    FX_MXCSR = 24, FX_ST = 32, FX_XMM = 160,
    XSTATE_BV = 512, // the header's first word
    COMPONENT_X87 = 1, COMPONENT_SSE = 2, COMPONENT_AVX = 4,
};

typedef enum { REG_GPR, REG_RIP, REG_FLAGS, REG_SEG, REG_ST, REG_FPU, REG_XMM, REG_MXCSR, REG_ORIG_RAX } RegKind;

typedef struct {
    const char *name;
    unsigned bits;
    RegKind kind;
    unsigned field; // REG_GPR, REG_SEG: GuestContext's; REG_ST, REG_XMM: the index; REG_FPU: FXSAVE's offset
    unsigned field_bytes; // REG_FPU: the bytes FXSAVE keeps of it
    const char *type, *group, *generic;
    int dwarf; // -1: none
} Reg;

#define GPR(name, member, dwarf, generic) {name, 64, REG_GPR, offsetof(GuestContext, member), 8, "int64", "general", generic, dwarf}
#define SEG(name, member) {name, 32, REG_SEG, offsetof(GuestContext, member), 2, "int32", "general", NULL, -1}
#define NOSEG(name) {name, 32, REG_SEG, 0, 0, "int32", "general", NULL, -1}
#define ST(i) {"st" #i, 80, REG_ST, i, 10, "i387_ext", "float", NULL, 33 + (i)}
#define FPU(name, offset, bytes) {name, 32, REG_FPU, offset, bytes, "int", "float", NULL, -1}
#define XMM(i) {"xmm" #i, 128, REG_XMM, i, 16, "vec128", "vector", NULL, 17 + (i)}

// GDB's register numbers: the index here.
static const Reg regs[] = {
    GPR("rax", rax, 0, NULL), GPR("rbx", rbx, 3, NULL), GPR("rcx", rcx, 2, NULL), GPR("rdx", rdx, 1, NULL),
    GPR("rsi", rsi, 4, NULL), GPR("rdi", rdi, 5, NULL), GPR("rbp", rbp, 6, "fp"), GPR("rsp", rsp, 7, "sp"),
    GPR("r8", r8, 8, NULL), GPR("r9", r9, 9, NULL), GPR("r10", r10, 10, NULL), GPR("r11", r11, 11, NULL),
    GPR("r12", r12, 12, NULL), GPR("r13", r13, 13, NULL), GPR("r14", r14, 14, NULL), GPR("r15", r15, 15, NULL),
    {"rip", 64, REG_RIP, 0, 8, "code_ptr", "general", "pc", 16},
    {"eflags", 32, REG_FLAGS, 0, 4, "i386_eflags", "general", "flags", -1},
    SEG("cs", cs), SEG("ss", ss), NOSEG("ds"), NOSEG("es"), SEG("fs", fs), SEG("gs", gs),
    ST(0), ST(1), ST(2), ST(3), ST(4), ST(5), ST(6), ST(7),
    FPU("fctrl", FX_FCW, 2), FPU("fstat", FX_FSW, 2), FPU("ftag", FX_FTW, 0), FPU("fiseg", FX_FCS, 2),
    FPU("fioff", FX_FIP, 4), FPU("foseg", FX_FDS, 2), FPU("fooff", FX_FDP, 4), FPU("fop", FX_FOP, 2),
    XMM(0), XMM(1), XMM(2), XMM(3), XMM(4), XMM(5), XMM(6), XMM(7),
    XMM(8), XMM(9), XMM(10), XMM(11), XMM(12), XMM(13), XMM(14), XMM(15),
    {"mxcsr", 32, REG_MXCSR, 0, 4, "i386_mxcsr", "vector", NULL, -1},
    {"orig_rax", 64, REG_ORIG_RAX, 0, 8, "int", "system", NULL, -1},
};
enum { REG_COUNT = sizeof(regs) / sizeof(regs[0]), FIRST_SSE = 40, ORIG_RAX = 57 };
_Static_assert(REG_COUNT == 58, "GDB's amd64 Linux registers");

static uint64_t xstate_bv(const GuestContext *r) {
    uint64_t bv = 0;
    if (r->xsave && r->xsave_size >= XSTATE_BV + 8) memcpy(&bv, r->xsave + XSTATE_BV, 8);
    return bv;
}

// The legacy region as the guest sees it: a component in its initial state reads as that state.
static void legacy_read(const GuestContext *r, unsigned char img[LEGACY_BYTES]) {
    memset(img, 0, LEGACY_BYTES);
    uint64_t bv = xstate_bv(r);
    if (r->xsave && (bv & COMPONENT_X87)) memcpy(img, r->xsave, FX_MXCSR);
    if (r->xsave && (bv & COMPONENT_X87)) memcpy(img + FX_ST, r->xsave + FX_ST, FX_XMM - FX_ST);
    else img[FX_FCW] = 0x7f, img[FX_FCW + 1] = 0x03; // FNINIT's control word
    if (r->xsave && (bv & (COMPONENT_SSE | COMPONENT_AVX))) memcpy(img + FX_MXCSR, r->xsave + FX_MXCSR, 4);
    else img[FX_MXCSR] = 0x80, img[FX_MXCSR + 1] = 0x1f; // MXCSR's reset value
    if (r->xsave && (bv & COMPONENT_SSE)) memcpy(img + FX_XMM, r->xsave + FX_XMM, LEGACY_BYTES - FX_XMM);
}

// Writes the region back as the components `bits` name, which are then no longer initial.
static int legacy_write(GuestContext *r, const unsigned char img[LEGACY_BYTES], uint64_t bits) {
    if (!r->xsave || r->xsave_size < XSTATE_BV + 8 || (r->xsave_features & bits) != bits) return -1;
    // A component that was initial gets the whole of its state from the image, not the stale bytes.
    if (bits & COMPONENT_X87) {
        memcpy(r->xsave, img, FX_MXCSR);
        memcpy(r->xsave + FX_ST, img + FX_ST, FX_XMM - FX_ST);
    }
    if (bits & COMPONENT_SSE) {
        memcpy(r->xsave + FX_MXCSR, img + FX_MXCSR, 4);
        memcpy(r->xsave + FX_XMM, img + FX_XMM, LEGACY_BYTES - FX_XMM);
    }
    uint64_t bv = xstate_bv(r) | bits;
    memcpy(r->xsave + XSTATE_BV, &bv, 8);
    return 0;
}

// The full tag word from FXSAVE's abridged one, as FSAVE would store it: each physical register's
// two bits, empty (3), or what its contents are (valid 0, zero 1, special 2).
static uint16_t full_tag(const unsigned char img[LEGACY_BYTES]) {
    unsigned top = (unsigned)(img[FX_FSW + 1] >> 3) & 7;
    uint16_t tag = 0;
    for (unsigned physical = 0; physical < 8; ++physical) {
        unsigned value = 3;
        if (img[FX_FTW] & (1u << physical)) {
            const unsigned char *st = img + FX_ST + 16 * ((physical - top) & 7);
            uint16_t exponent = (uint16_t)((st[8] | st[9] << 8) & 0x7fff);
            uint64_t mantissa;
            memcpy(&mantissa, st, 8);
            if (exponent == 0x7fff) value = 2;
            else if (exponent == 0) value = mantissa ? 2 : 1;
            else value = (mantissa >> 63) ? 0 : 2;
        }
        tag |= (uint16_t)(value << (2 * physical));
    }
    return tag;
}

// Register `regno`'s bytes, little-endian, into `out` (its bits / 8 of them). 0, or -1.
static int get(const GuestContext *r, unsigned regno, unsigned char *out) {
    const Reg *reg = &regs[regno];
    unsigned char img[LEGACY_BYTES];
    memset(out, 0, reg->bits / 8);
    switch (reg->kind) {
    case REG_GPR: memcpy(out, (const unsigned char *)r + reg->field, 8); return 0;
    case REG_RIP: memcpy(out, &r->rip, 8); return 0;
    case REG_FLAGS: memcpy(out, &r->rflags, 4); return 0;
    case REG_SEG: if (reg->field_bytes) memcpy(out, (const unsigned char *)r + reg->field, 2); return 0;
    case REG_ORIG_RAX: memset(out, 0xff, 8); return 0; // no system call under way
    default: break;
    }
    legacy_read(r, img);
    if (reg->kind == REG_ST) memcpy(out, img + FX_ST + 16 * reg->field, 10);
    else if (reg->kind == REG_XMM) memcpy(out, img + FX_XMM + 16 * reg->field, 16);
    else if (reg->kind == REG_MXCSR) memcpy(out, img + FX_MXCSR, 4);
    else if (reg->field == FX_FTW) { uint16_t tag = full_tag(img); memcpy(out, &tag, 2); }
    else memcpy(out, img + reg->field, reg->field_bytes);
    if (reg->field == FX_FOP && reg->kind == REG_FPU) out[1] &= 7; // its 11 bits
    return 0;
}

static int set(GuestContext *r, unsigned regno, const unsigned char *in) {
    const Reg *reg = &regs[regno];
    unsigned char img[LEGACY_BYTES];
    switch (reg->kind) {
    case REG_GPR: memcpy((unsigned char *)r + reg->field, in, 8); return 0;
    case REG_RIP: memcpy(&r->rip, in, 8); return 0;
    case REG_FLAGS: { uint32_t v; memcpy(&v, in, 4); r->rflags = v; return 0; }
    case REG_SEG:
        if (reg->field_bytes) memcpy((unsigned char *)r + reg->field, in, 2);
        return 0; // ds, es: always 0 in 64-bit mode, as Linux keeps them
    case REG_ORIG_RAX: return 0;
    default: break;
    }
    legacy_read(r, img);
    uint64_t component = COMPONENT_X87;
    if (reg->kind == REG_ST) memcpy(img + FX_ST + 16 * reg->field, in, 10);
    else if (reg->kind == REG_XMM) memcpy(img + FX_XMM + 16 * reg->field, in, 16), component = COMPONENT_SSE;
    else if (reg->kind == REG_MXCSR) memcpy(img + FX_MXCSR, in, 4), component = COMPONENT_SSE;
    else if (reg->field == FX_FTW) {
        uint16_t tag;
        memcpy(&tag, in, 2);
        img[FX_FTW] = 0;
        for (unsigned physical = 0; physical < 8; ++physical)
            if (((tag >> (2 * physical)) & 3) != 3) img[FX_FTW] |= (unsigned char)(1u << physical);
    } else memcpy(img + reg->field, in, reg->field_bytes);
    return legacy_write(r, img, component);
}

static void encode(char *hex, const unsigned char *bytes, size_t n) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        hex[2 * i] = digits[bytes[i] >> 4];
        hex[2 * i + 1] = digits[bytes[i] & 15];
    }
    hex[2 * n] = '\0';
}

static int decode(const char *hex, unsigned char *bytes, size_t n) {
    for (size_t i = 0; i < 2 * n; ++i) {
        char c = hex[i];
        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) return -1;
        bytes[i / 2] = (unsigned char)(i % 2 ? (bytes[i / 2] | v) : v << 4);
    }
    return 0;
}

static size_t read_all(void *ctx, char *out, size_t cap) {
    size_t used = 0;
    for (unsigned i = 0; i < REG_COUNT; ++i) {
        unsigned char bytes[16];
        size_t n = regs[i].bits / 8;
        if (used + 2 * n + 1 > cap || get(ctx, i, bytes)) return 0;
        encode(out + used, bytes, n);
        used += 2 * n;
    }
    return used;
}

static int write_all(void *ctx, const char *hex) {
    // Decoded whole first: a malformed packet changes nothing.
    GuestContext *r = ctx;
    unsigned char bytes[REG_COUNT][16];
    size_t at = 0, length = strlen(hex);
    for (unsigned i = 0; i < REG_COUNT; ++i) {
        size_t n = regs[i].bits / 8;
        if (at + 2 * n > length || decode(hex + at, bytes[i], n)) return -1;
        at += 2 * n;
    }
    for (unsigned i = 0; i < REG_COUNT; ++i) {
        // A thread without an XSAVE area takes the general registers alone.
        if (set(r, i, bytes[i]) && i < 24) return -1;
    }
    return 0;
}

static int read_reg(void *ctx, unsigned regno, char *out, size_t cap) {
    unsigned char bytes[16];
    if (regno >= REG_COUNT || cap < 2 * regs[regno].bits / 8 + 1 || get(ctx, regno, bytes)) return -1;
    encode(out, bytes, regs[regno].bits / 8);
    return 0;
}

static int write_reg(void *ctx, unsigned regno, const char *hex) {
    unsigned char bytes[16];
    if (regno >= REG_COUNT || strlen(hex) < 2 * regs[regno].bits / 8 || decode(hex, bytes, regs[regno].bits / 8)) return -1;
    return set(ctx, regno, bytes);
}

static void register_info(unsigned regno, char *out, size_t cap) {
    if (regno >= REG_COUNT) {
        snprintf(out, cap, "E45");
        return;
    }
    unsigned offset = 0;
    for (unsigned i = 0; i < regno; ++i) offset += regs[i].bits / 8;
    const Reg *reg = &regs[regno];
    const char *encoding = reg->kind == REG_XMM ? "vector" : reg->kind == REG_ST ? "ieee754" : "uint";
    const char *format = reg->kind == REG_XMM ? "vector-uint8" : reg->kind == REG_ST ? "float" : "hex";
    const char *set_name = reg->kind == REG_ST || reg->kind == REG_FPU ? "Floating Point Registers"
                         : reg->kind == REG_XMM || reg->kind == REG_MXCSR ? "Vector Registers"
                                                                          : "General Purpose Registers";
    int n = snprintf(out, cap, "name:%s;bitsize:%u;offset:%u;encoding:%s;format:%s;set:%s;", reg->name, reg->bits,
                     offset, encoding, format, set_name);
    if (n > 0 && (size_t)n < cap && reg->dwarf >= 0) n += snprintf(out + n, cap - (size_t)n, "gcc:%d;dwarf:%d;", reg->dwarf, reg->dwarf);
    if (n > 0 && (size_t)n < cap && reg->generic) snprintf(out + n, cap - (size_t)n, "generic:%s;", reg->generic);
}

static void process_info(char *out, size_t cap, int32_t tid) {
    snprintf(out, cap, "pid:%x;cputype:1000007;cpusubtype:3;ostype:linux;vendor:unknown;endian:little;ptrsize:8;",
             (unsigned)tid);
}

static uint64_t get_pc(void *ctx) { return ((GuestContext *)ctx)->rip; }

// GDB's own amd64 Linux description, as its features/i386/64bit-{core,sse,linux}.xml spell it; the
// types it names but does not define (i387_ext, int, code_ptr, data_ptr) are GDB's own.
static const char target_xml[] =
    "<?xml version=\"1.0\"?><!DOCTYPE target SYSTEM \"gdb-target.dtd\"><target version=\"1.0\">"
    "<architecture>i386:x86-64</architecture><osabi>GNU/Linux</osabi>"
    "<feature name=\"org.gnu.gdb.i386.core\">"
    "<flags id=\"i386_eflags\" size=\"4\"><field name=\"CF\" start=\"0\" end=\"0\"/><field name=\"\" start=\"1\" end=\"1\"/>"
    "<field name=\"PF\" start=\"2\" end=\"2\"/><field name=\"AF\" start=\"4\" end=\"4\"/><field name=\"ZF\" start=\"6\" end=\"6\"/>"
    "<field name=\"SF\" start=\"7\" end=\"7\"/><field name=\"TF\" start=\"8\" end=\"8\"/><field name=\"IF\" start=\"9\" end=\"9\"/>"
    "<field name=\"DF\" start=\"10\" end=\"10\"/><field name=\"OF\" start=\"11\" end=\"11\"/><field name=\"NT\" start=\"14\" end=\"14\"/>"
    "<field name=\"RF\" start=\"16\" end=\"16\"/><field name=\"VM\" start=\"17\" end=\"17\"/><field name=\"AC\" start=\"18\" end=\"18\"/>"
    "<field name=\"VIF\" start=\"19\" end=\"19\"/><field name=\"VIP\" start=\"20\" end=\"20\"/><field name=\"ID\" start=\"21\" end=\"21\"/></flags>"
    "%CORE%"
    "</feature>"
    "<feature name=\"org.gnu.gdb.i386.sse\">"
    "<vector id=\"v8bf16\" type=\"bfloat16\" count=\"8\"/><vector id=\"v4f\" type=\"ieee_single\" count=\"4\"/>"
    "<vector id=\"v2d\" type=\"ieee_double\" count=\"2\"/><vector id=\"v16i8\" type=\"int8\" count=\"16\"/>"
    "<vector id=\"v8i16\" type=\"int16\" count=\"8\"/><vector id=\"v4i32\" type=\"int32\" count=\"4\"/>"
    "<vector id=\"v2i64\" type=\"int64\" count=\"2\"/>"
    "<union id=\"vec128\"><field name=\"v8_bfloat16\" type=\"v8bf16\"/><field name=\"v4_float\" type=\"v4f\"/>"
    "<field name=\"v2_double\" type=\"v2d\"/><field name=\"v16_int8\" type=\"v16i8\"/><field name=\"v8_int16\" type=\"v8i16\"/>"
    "<field name=\"v4_int32\" type=\"v4i32\"/><field name=\"v2_int64\" type=\"v2i64\"/><field name=\"uint128\" type=\"uint128\"/></union>"
    "<flags id=\"i386_mxcsr\" size=\"4\"><field name=\"IE\" start=\"0\" end=\"0\"/><field name=\"DE\" start=\"1\" end=\"1\"/>"
    "<field name=\"ZE\" start=\"2\" end=\"2\"/><field name=\"OE\" start=\"3\" end=\"3\"/><field name=\"UE\" start=\"4\" end=\"4\"/>"
    "<field name=\"PE\" start=\"5\" end=\"5\"/><field name=\"DAZ\" start=\"6\" end=\"6\"/><field name=\"IM\" start=\"7\" end=\"7\"/>"
    "<field name=\"DM\" start=\"8\" end=\"8\"/><field name=\"ZM\" start=\"9\" end=\"9\"/><field name=\"OM\" start=\"10\" end=\"10\"/>"
    "<field name=\"UM\" start=\"11\" end=\"11\"/><field name=\"PM\" start=\"12\" end=\"12\"/><field name=\"FZ\" start=\"15\" end=\"15\"/></flags>"
    "%SSE%"
    "</feature>"
    "<feature name=\"org.gnu.gdb.i386.linux\">%LINUX%</feature>"
    "</target>";

// The description with each feature's registers put in for its %NAME%: made once, when the
// engine opens the server (x86_gdb_ops), before any guest thread runs.
static char description[16384];

static void put_regs(char **at, char *end, unsigned first, unsigned last) {
    for (unsigned i = first; i < last; ++i) {
        const Reg *reg = &regs[i];
        int n = snprintf(*at, (size_t)(end - *at), "<reg name=\"%s\" bitsize=\"%u\" type=\"%s\" group=\"%s\" regnum=\"%u\"/>",
                         reg->name, reg->bits, reg->type, reg->group, i);
        if (n > 0 && n < end - *at) *at += n;
    }
}

static void describe(void) {
    if (description[0]) return;
    char *at = description, *end = description + sizeof(description);
    for (const char *p = target_xml; *p && at < end - 1;) {
        if (!strncmp(p, "%CORE%", 6)) put_regs(&at, end, 0, FIRST_SSE), p += 6;
        else if (!strncmp(p, "%SSE%", 5)) put_regs(&at, end, FIRST_SSE, ORIG_RAX), p += 5;
        else if (!strncmp(p, "%LINUX%", 7)) put_regs(&at, end, ORIG_RAX, REG_COUNT), p += 7;
        else *at++ = *p++;
    }
    *at = '\0';
}

static const GdbRspArchOps ops = {
    .target_xml = description,
    .host_info = "cputype:16777223;cpusubtype:3;ostype:linux;vendor:unknown;endian:little;ptrsize:8;",
    .format_process_info = process_info,
    .format_register_info = register_info,
    .read_all_regs = read_all,
    .write_all_regs = write_all,
    .read_reg = read_reg,
    .write_reg = write_reg,
    .get_pc = get_pc,
};

const GdbRspArchOps *x86_gdb_ops(void) {
    describe();
    return &ops;
}
