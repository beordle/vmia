#ifndef ELF_RUNTIME_ENGINE_AOT_AOT_H
#define ELF_RUNTIME_ENGINE_AOT_AOT_H

// The translators of translations made ahead of time, as the build tool sees them
// (refactor/39-aot.md, section 4): there is one AOT, one store (engine/shadow/share_aot.h: an index
// by the key of engine/shadow/share.h, with code that runs where it lies or with modules of its
// own), and several translators, which the tool (tools/aot_build.c) picks by the guest's instruction
// set and the target's. A translator turns the units of code a profile says ran, of the regions
// of an image's files it was given, into the store's files; everything else (reading profiles,
// finding the files by their content, writing what it made) is the tool's.
//
// Translators: aarch64_shadow_aot (engine/shadow/aarch64_aot.h: AArch64 on AArch64, the shadow
// translator's code, which runs where it lies) and x86_64_wasm_aot (engine/aot/ir_wasm.h: x86-64
// through the IR to WebAssembly modules).

#include "../shadow/share.h"
#include "../shadow/share_aot.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

// A region of a file to build from: its key (SHADOW_SHARE_CONTENT) and its bytes as the guest has
// them, key.end - key.start of them (zero past the file's end, as a mapping has them).
typedef struct {
    ShadowShareRegionKey key;
    const unsigned char *bytes;
    uint8_t read_only; // 1 when strictly verified PROT_READ && !PROT_WRITE (safe for constant folding)
} AotRegion;

// What the code is made for, beyond its bytes and their place: the CPU baseline the guest is held
// to (a name the guest's architecture knows, NULL for the translator's default), and the guest
// window's kind (a name the translator knows, NULL for its default). Each translator says what it
// takes.
typedef struct {
    const char *cpu;
    const char *window;
    int aggressive;   // opt-in offline aggressive optimization (--opt=aggressive|max)
    int keep_all;     // every unit of the profiles: no MAX_HOT_SUPER_MODULES (--keep-all, --elf)
    int discover_cfg; // statically follow intra-function direct branches into the same module (--elf)
    size_t shard_blocks; // optional per-module block cap (0 = translator default, e.g. 4096)
    // Optional host-supplied post-emitter module optimizer (e.g. Binaryen wasm-opt -O3
    // in --opt=max), invoked before the module's SHA-256 is recorded in the AOT index.
    int (*optimize_module)(unsigned char **bytes, size_t *size, void *ctx);
    void *optimize_ctx;
} AotOptions;

// A module of an image of modules: its bytes and their SHA-256, the file's name.
typedef struct {
    unsigned char sha256[32];
    unsigned char *bytes;
    size_t size;
} AotModule;

// What a translator made: the store's index (with the code, for code that runs where it lies), and
// the modules, files of their own, for an image of modules. All malloc'ed.
typedef struct {
    unsigned char *image;
    size_t image_size;
    AotModule *modules;
    size_t module_count;
} AotOutput;

static inline void aot_output_destroy(AotOutput *out) {
    for (size_t m = 0; m < out->module_count; ++m) free(out->modules[m].bytes);
    free(out->modules);
    free(out->image);
    out->image = NULL, out->modules = NULL, out->image_size = out->module_count = 0;
}

typedef struct {
    size_t units;      // distinct units of the profile in the regions given
    size_t missing;    // units of the profile of no region given (another file, or a changed one)
    size_t translated; // units in the image
    size_t left_out;   // units past the budget of modules (AotOptions.keep_all: none)
    size_t refused;    // units the translator could not translate, or too large for an entry
    size_t exits, linked; // direct branches out of a unit, and those linked within the image
    size_t code_bytes;    // of the code (in an image of modules: of its modules)
} AotStats;

enum {
    AOT_BUILT = 0,
    AOT_FAILED = -1,    // nothing built (*why says why)
    AOT_BAD_OPTION = -2, // an option the translator does not take (*why says which)
};

typedef struct AotTranslator {
    const char *name;
    uint32_t id; // shadow_translator_id (share.h): its kind, guest and target
    // The translations for `options` of the profile's units (`units`) in `regions`, into *out:
    // AOT_BUILT, or another of the above.
    int (*build)(const AotOptions *options, const AotRegion *regions, size_t region_count,
                 const ShadowAotProfileUnit *units, size_t unit_count, AotOutput *out, AotStats *stats,
                 const char **why);
} AotTranslator;

#endif
