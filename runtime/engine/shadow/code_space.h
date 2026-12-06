#ifndef ELF_RUNTIME_ENGINE_SHADOW_CODE_SPACE_H
#define ELF_RUNTIME_ENGINE_SHADOW_CODE_SPACE_H

// Code spaces: the parts of the engine's banks of code memory that threads translate into, each
// thread into its own, so that threads that translate at once (translation.h) do not wait for
// each other's room; the part both shadow engines share (refactor/perf-shadow.md, step 15 and its
// AArch64 port).
//
// A bank (ShadowCodeBank) hands out code upward from its start and, for an engine that keeps cells
// next to its code (x86), cells downward from its end. A thread's code space (ShadowCodeSpace) is
// a piece of each, cut from what the bank has not handed out (shadow_code_space_take), which the
// thread fills translation after translation (shadow_code_space_fill). It takes another when it has
// too little room left, or needs a space of another bank, and gives back the one it has
// (shadow_code_space_give_back): each part rejoins its bank's free room when nothing was cut after
// it, and what is left of it otherwise is kept, with room enough, for the bank's next code space
// (the spare ones). A thread that translates alone so fills its banks translation after
// translation, as one translation at a time did.
//
// A code space is good for as long as its bank's serial is the one it was cut with
// (shadow_code_space_good): the engine takes back every space of a bank, by changing the serial,
// when it retires, empties or removes the bank, and a translation into a space that is no longer
// good is made again (translation.h, shadow_translation_end's `current`).
//
// Which bank a thread's next code space comes from is the engine's choice; banks are named by
// their index here, which stays the bank's while it is added. Every function is called with the
// engine's lock held.

#include "../../arch/code_space.h"

#include <stddef.h>
#include <stdint.h>

// Spare code spaces kept at most (above).
enum { SHADOW_SPARE_SPACES = 32 };

typedef struct {
    uintptr_t base; // 0: a free record
    size_t size;
    size_t used;  // bytes from base handed out, the bank's header included
    size_t cells; // bytes before base + size handed out
    uint64_t serial;
    void *owner; // the engine's record of the bank
} ShadowCodeBank;

typedef struct {
    // Optional: bank `index` is to hold `code` bytes from its start and `cells` bytes before its
    // end (a host that commits memory as it is used). 0, or -1 when it cannot.
    int (*commit)(void *engine, size_t index, size_t code, size_t cells);
    // A code space is cut with at most space_code bytes of code and with space_cells of cells.
    size_t space_code, space_cells;
    // Bytes between a bank's code and its cells that stay unused, and how far from a bank's start
    // its code may end at most (0: no limit but the bank's size).
    size_t gap, code_limit;
    // A code space starts at a multiple of `align`, a power of two.
    size_t align;
} ShadowCodeSpaceConfig;

typedef struct {
    ShadowCodeSpaceConfig config;
    void *engine; // the first argument of commit
    ShadowCodeBank *banks;
    size_t bank_count, bank_capacity;
    uint64_t serial; // the last serial given to a bank
    ShadowCodeSpace spare[SHADOW_SPARE_SPACES];
    size_t spare_count;
} ShadowCodeSpaces;

void shadow_code_spaces_init(ShadowCodeSpaces *s, const ShadowCodeSpaceConfig *config, void *engine);

// Adds the bank [base, base + size), of which the first `header` bytes are used, as the engine's
// record `owner`. Its index, or -1 when there is no memory for its record.
long shadow_code_bank_add(ShadowCodeSpaces *s, uintptr_t base, size_t size, size_t header, void *owner);
// The bank's code spaces are taken back: it is retired, and takes no more code.
void shadow_code_bank_retire(ShadowCodeSpaces *s, size_t index);
// All of the bank but its header is free again, and its code spaces are taken back: it is reused.
void shadow_code_bank_empty(ShadowCodeSpaces *s, size_t index, size_t header);
// The bank is gone, and its index free for another one.
void shadow_code_bank_remove(ShadowCodeSpaces *s, size_t index);
// Every bank is forgotten (a new program whose banks are all retired, or a fork child whose banks
// did not survive): no code space is good any more.
void shadow_code_spaces_reset(ShadowCodeSpaces *s);
// Whether bank `index` has `code` more bytes of code and `cells` more bytes of cells not handed out.
int shadow_code_bank_fits(const ShadowCodeSpaces *s, size_t index, size_t code, size_t cells);

// Whether the code space is still what it was cut as.
int shadow_code_space_good(const ShadowCodeSpaces *s, const ShadowCodeSpace *space);
// Whether the code space is good and has room for `code` bytes of code and `cells` of cells.
int shadow_code_space_fits(const ShadowCodeSpaces *s, const ShadowCodeSpace *space, size_t code, size_t cells);
// Makes `space` a code space of bank `index` with room for `code` bytes of code and `cells` of
// cells: one of its spare ones, or one cut from what it has not handed out. 0; 1 when the bank
// has no such room; -1 when ShadowCodeSpaceConfig.commit failed. `space` is no code space before
// (shadow_code_space_give_back).
int shadow_code_space_take(ShadowCodeSpaces *s, ShadowCodeSpace *space, size_t index, size_t code, size_t cells);
// The code space goes back (above), with room for `code` bytes of code and `cells` of cells at
// least to be kept as a spare one; `space` is no code space after.
void shadow_code_space_give_back(ShadowCodeSpaces *s, ShadowCodeSpace *space, size_t code, size_t cells);

// A translation of `code_bytes` of code and `cell_bytes` of cells fills the start of the code
// space, which has room for it: the address of its code.
static inline uintptr_t shadow_code_space_fill(ShadowCodeSpace *space, size_t code_bytes, size_t cell_bytes) {
    uintptr_t at = space->code;
    space->code += code_bytes;
    space->cells -= cell_bytes;
    return at;
}

#endif
