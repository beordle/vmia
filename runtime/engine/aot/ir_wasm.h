#ifndef ELF_RUNTIME_ENGINE_AOT_IR_WASM_H
#define ELF_RUNTIME_ENGINE_AOT_IR_WASM_H

// x86-64 made ahead of time into WebAssembly (refactor/39-aot.md, sections 4 to 6): the x86-64
// front end of the IR (arch/x86_64/lift.h) and the IR's WebAssembly back end (arch/ir/wasm.h), as
// the build tool runs them (x86_64_wasm_aot) and as the WebAssembly worker that runs their modules
// checks what an image was made for (the fingerprint and the translator's digest).
//
// An image of modules: per region, its units' blocks in modules of at most IR_WASM_MODULE_BLOCKS,
// in the order of their addresses, a block's function its entry's. The code is the code of where
// the region was mapped when the profile was recorded (the IR's addresses are the guest's): its
// key's place is part of the key, and the fingerprint says the code is not position independent.

#include "aot.h"
#include "../../abi/isa_policy.h"

#include <stdint.h>

// The translator's id (share.h): the IR, x86-64 to wasm32.
#define X86_64_WASM_AOT_ID (SHADOW_ARCH_X86_64 | SHADOW_ARCH_WASM32 << 8 | SHADOW_TRANSLATOR_IR << 16)
_Static_assert(X86_64_WASM_AOT_ID == (SHADOW_ARCH_X86_64 | SHADOW_ARCH_WASM32 << 8 | SHADOW_TRANSLATOR_IR << 16),
               "the id is shadow_translator_id's");

// The fingerprint of code made for a guest held to `isa` (the worker's GuestIsaPolicy).
void x86_64_wasm_fingerprint(const GuestIsaPolicy *isa, ShadowShareFingerprint *fingerprint);

// The translator's digest: of the modules it makes of a fixed set of x86-64 code, the back end's
// contract and the helpers' numbers and versions, so that an image goes with the build that made it.
void x86_64_wasm_translator(unsigned char digest[32]);

// Whether `image` was made by this build's translator.
int x86_64_wasm_accepts(const ShadowAotImage *image);

// The build tool's translator: --cpu a baseline of x86-64 (default x86-64-v2, the WebAssembly
// worker's), --window linear (the only one).
extern const AotTranslator x86_64_wasm_aot;

#endif
