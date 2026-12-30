#ifndef ELF_RUNTIME_ENGINE_SHADOW_AARCH64_AOT_H
#define ELF_RUNTIME_ENGINE_SHADOW_AARCH64_AOT_H

// The AArch64 engine's units as a source of shared translations keeps them (aarch64.c, "Shared
// translations"; share.h, share_aot.h), and the images of them made ahead of time
// (refactor/32-no-jit.md, M5): what the engine and the build tool (tools/aot_build.c) must agree
// on, the layout of a unit in a bank, the translator's fingerprint and its digest, and the build.
// No guest memory and no host: it links with the translator alone (arch/aarch64).

#include "../../abi/cpu_model.h"
#include "../../abi/isa_policy.h"
#include "../../arch/aarch64/shadow_emit.h"
#include "../aot/aot.h"
#include "share.h"
#include "share_aot.h"

#include <stddef.h>
#include <stdint.h>

// ---- A unit in a bank ---------------------------------------------------------------------------
//
// A unit's code is followed, at its next 16 bytes, by AArch64UnitMeta, then its offsets
// (AArch64OffsetMap, of the kind `offsets` says), then its stubs' guest pcs: what an engine keeps
// of a unit it adopts, and finds a host pc in one it keeps no record of by.
enum { AARCH64_UNIT_COMPACT = 1, AARCH64_UNIT_WORDS16 = 2, AARCH64_UNIT_WORDS32 = 3 };
typedef struct {
    uint32_t total_bytes; // the unit's bytes in the bank: its code, this and what follows, 16-aligned
    uint32_t main_code_bytes;
    uint32_t stub_pc_count;
    uint32_t offsets;
    unsigned char digest[32]; // SHA-256 of the unit's guest bytes
} AArch64UnitMeta;
_Static_assert(sizeof(AArch64UnitMeta) == 48, "a unit's meta");

// The most bytes of what follows a unit's code.
enum { AARCH64_UNIT_META_MAX = 64 + FN_CODE_WORDS * 4 + FN_CODE_WORDS * 8 };

static inline size_t aarch64_unit_offset_bytes(uint32_t kind) {
    return kind == AARCH64_UNIT_COMPACT   ? sizeof(AArch64CompactOffsets)
           : kind == AARCH64_UNIT_WORDS16 ? FN_CODE_WORDS * sizeof(uint16_t)
                                          : FN_CODE_WORDS * sizeof(uint32_t);
}

// The meta of the unit whose code, `code_bytes` of it, starts at `code`.
static inline const AArch64UnitMeta *aarch64_unit_meta(uintptr_t code, size_t code_bytes) {
    return (const AArch64UnitMeta *)(code + ((code_bytes + 15u) & ~(size_t)15u));
}

// The offset map whose bytes are `table`, of kind `kind`.
static inline AArch64OffsetMap aarch64_unit_offsets(uint32_t kind, void *table) {
    AArch64OffsetMap map = {0};
    if (kind == AARCH64_UNIT_COMPACT) map.compact = table;
    else if (kind == AARCH64_UNIT_WORDS16) map.words16 = table;
    else map.words32 = table;
    return map;
}

// The bytes of the unit `res` translated, whose guest bytes have SHA-256 `digest`, as it lies in a
// bank (malloc'ed, *total of them); NULL without memory.
unsigned char *aarch64_unit_bytes(const AArch64TranslateResult *res, const unsigned char digest[32], size_t *total);
// Writes the unit bytes into `buf` when they fit in `cap` and returns the total size; returns 0
// when `cap` is too small (caller falls back to aarch64_unit_bytes).
size_t aarch64_unit_bytes_into(const AArch64TranslateResult *res, const unsigned char digest[32],
                               unsigned char *buf, size_t cap);

// ---- What the code depends on -------------------------------------------------------------------

// What an engine translates for, beyond a unit's bytes and address.
typedef struct {
    int window;                 // AARCH64_WINDOW_*
    unsigned window_shift;      // a chunked window's chunk (the others' is not part of it)
    const GuestCpuModel *cpu;   // what MRS of the ID registers reads; NULL: the armv8 baseline
    const GuestIsaPolicy *isa;  // the instruction set the guest is held to; NULL: none
    uint8_t darwin_syscalls;
    uint8_t redirect_low_window;
    uint8_t fixed_window_bits;
    uint8_t fixed_window_tail_bits;
} AArch64AotTarget;

// The translator's fingerprint for `target` (share.h, ShadowShareFingerprint): what an engine
// numbers its shared units by, and, with `ahead_of_time`, an image's.
void aarch64_share_fingerprint(const AArch64AotTarget *target, int ahead_of_time, ShadowShareFingerprint *out);

// The digest of this build's translator: SHA-256 of what it makes ahead of time of a fixed set of
// units in every kind of guest window. Two builds that translate alike have the same; an image goes
// only with the translator that made it.
void aarch64_aot_translator(unsigned char digest[32]);

// Whether `image` is one an engine of this build takes: made for AArch64 by its translator.
int aarch64_aot_accepts(const ShadowAotImage *image);

// ---- The build ----------------------------------------------------------------------------------

// The image of the translations for `target` of the profile's units (`units`) in `regions` (of
// AotRegion, engine/aot/aot.h): 0 with it in *image (malloc'ed, *size bytes), or -1 (*why says why).
int aarch64_aot_build(const AArch64AotTarget *target, const AotRegion *regions, size_t region_count,
                      const ShadowAotProfileUnit *units, size_t unit_count, unsigned char **image, size_t *size,
                      AotStats *stats, const char **why);

// The same as the build tool's translator of AArch64 for AArch64 (engine/aot/aot.h): options.cpu a
// baseline (armv8, armv8-crypto, ...), on a device that has all of it (default: none held, as an
// engine without a CPU model translates); options.window none, linear, linear4g (the default, a
// guest process's window on a device) or chunked:SHIFT. An image of code that runs where it lies.
extern const AotTranslator aarch64_shadow_aot;

#endif
