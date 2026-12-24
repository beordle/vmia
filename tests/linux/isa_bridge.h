// What the two halves of the native bridge's test share (isa_bridge.c, x86-64; isa_bridge_arm.c,
// AArch64; runtime/refactor/60-native-bridge.md, section 12, step 1): JNI's types as far as they are
// used, and what each native method computes, which both compile.
#ifndef TESTS_LINUX_ISA_BRIDGE_H
#define TESTS_LINUX_ISA_BRIDGE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "gen/jni_index.h"

typedef void *const *const Table;
typedef Table *Env; // JNIEnv *
typedef Table *Vm;  // JavaVM *
typedef void *Object;
typedef union {
    uint8_t z;
    int8_t b;
    uint16_t c;
    int16_t s;
    int32_t i;
    int64_t j;
    float f;
    double d;
    void *l;
} Value;
typedef struct {
    const char *name, *signature;
    void *function;
} NativeMethod;

// Every type of a native method's arguments, more of them than either architecture has registers.
// The shorty is MIX_SHORTY.
#define MIX_SHORTY "JZBCSIJFDLIJFFFFFFFDDZBCSI"
#define MIX_PARAMETERS                                                                                     \
    uint8_t z, int8_t b, uint16_t c, int16_t s, int32_t i, int64_t j, float f, double d, void *l, int32_t i2, \
        int64_t j2, float f1, float f2, float f3, float f4, float f5, float f6, float f7, double d1, double d2, \
        uint8_t z2, int8_t b2, uint16_t c2, int16_t s2, int32_t i3
#define MIX_NAMES z, b, c, s, i, j, f, d, l, i2, j2, f1, f2, f3, f4, f5, f6, f7, d1, d2, z2, b2, c2, s2, i3
#define MIX_VALUES                                                                                       \
    1, -5, 0xfffe, -30000, -2000000000, INT64_C(-0x123456789abcdef), 1.5f, -2.25, (void *)0x7f0012345678, 77, \
        INT64_C(0x1122334455667788), 0.5f, 1.25f, 2.125f, 3.0625f, -4.5f, 5.75f, 6.875f, 1e100, -3e-100, 0, 127,  \
        0x8001, 32767, INT32_MIN

static inline uint64_t fold(uint64_t sum, const void *bytes, size_t size) {
    uint64_t value = 0;
    memcpy(&value, bytes, size);
    return (sum ^ value) * 0x100000001b3ull + size;
}
#define FOLD(value) sum = fold(sum, &(value), sizeof(value))
static inline int64_t mix(MIX_PARAMETERS) {
    uint64_t sum = 0xcbf29ce484222325ull;
    FOLD(z); FOLD(b); FOLD(c); FOLD(s); FOLD(i); FOLD(j); FOLD(f); FOLD(d); FOLD(l); FOLD(i2); FOLD(j2); FOLD(f1);
    FOLD(f2); FOLD(f3); FOLD(f4); FOLD(f5); FOLD(f6); FOLD(f7); FOLD(d1); FOLD(d2); FOLD(z2); FOLD(b2); FOLD(c2);
    FOLD(s2); FOLD(i3);
    return (int64_t)sum;
}
// The same of an array of jvalue.
static inline int64_t mix_values(const Value *v) {
    return mix(v[0].z, v[1].b, v[2].c, v[3].s, v[4].i, v[5].j, v[6].f, v[7].d, v[8].l, v[9].i, v[10].j, v[11].f, v[12].f,
               v[13].f, v[14].f, v[15].f, v[16].f, v[17].f, v[18].d, v[19].d, v[20].z, v[21].b, v[22].c, v[23].s, v[24].i);
}

// The registers an AArch64 call of one function of the JNI table starts from and ends with.
typedef struct {
    uint64_t x[8], v[8], result, vector_result;
} SlotCall;

// Method IDs of the fake runtime.
enum { METHOD_MIX = 1, METHOD_DOWN, METHOD_FLOAT, METHOD_DOUBLE, METHOD_NARROW, METHOD_VOID, METHOD_OBJECT, METHOD_COUNT };

#endif
