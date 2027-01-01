#ifndef ELF_RUNTIME_RECOMPILER_ENTRIES_H
#define ELF_RUNTIME_RECOMPILER_ENTRIES_H

// The functions of a program that no run called (refactor/63-recompiler.md, section 0.73): found in
// its code and its data, each with what says it is one. What a run called, what the file's own
// tables say and what a direct call names are functions; an address that only stands in the code or
// in the data is a guess. A wrong guess costs its text and nothing else: nobody goes there. So it
// must not change what is known: an address inside a function that is known is none.

#include "func.h"

enum {
    RC_FOUND_RUN = 1,    // given: a run called it, or the program starts there
    RC_FOUND_EXTENT = 2, // the file's tables say where it begins and ends (unwind.h)
    RC_FOUND_CALL = 4,   // a direct call of one that was found names it
    RC_FOUND_JUMP = 8,   // one that was found jumps there, out of itself
    RC_FOUND_CODE = 16,  // a guess: the code of one that was found holds the address
    RC_FOUND_DATA = 32,  // a guess: a word of the data, as loaded, is the address
    RC_FOUND_ASIDE = 64, // a guess: one that is a guess calls it
};
#define RC_FOUND_GUESS(how) (!((how) & (RC_FOUND_RUN | RC_FOUND_EXTENT | RC_FOUND_CALL | RC_FOUND_JUMP)))

typedef struct RcWhere {
    void *ctx;
    const RcRange *code; // where the code lies, sorted
    size_t ncode;
    const RcRange *data; // and the data: its bytes as the program is loaded, before anything ran
    size_t ndata;
    size_t (*read)(void *ctx, uint64_t addr, unsigned char *buf, size_t n); // those bytes; how many there are
    const RcRange *extents; // what the file's tables say, sorted; none: nobody says
    size_t nextents;
} RcWhere;

typedef struct RcEntry {
    uint64_t at;
    uint8_t how; // RC_FOUND_*, each that says so
} RcEntry;

typedef struct RcEntries {
    RcEntry *at; // sorted
    size_t n;
    unsigned rounds;
} RcEntries;

// 0, or -1 without memory (*e is then empty). `given`: the entries a run knows.
int rc_entries_find(RcEntries *e, const IrGuest *guest, const RcSource *source, const RcWhere *where, const uint64_t *given, size_t ngiven,
                    size_t max_blocks);
void rc_entries_destroy(RcEntries *e);
// What says that there is a function at pc (RC_FOUND_*), or 0.
uint8_t rc_entries_how(const RcEntries *e, uint64_t pc);
// The strongest of them, in words.
static inline const char *rc_found_by(uint8_t how) {
    return how & RC_FOUND_RUN ? "a run called it" : how & RC_FOUND_EXTENT ? "the file's unwind table" : how & RC_FOUND_CALL ? "a call"
         : how & RC_FOUND_JUMP ? "a jump of another function" : how & RC_FOUND_CODE ? "a guess: its address is in the code"
         : how & RC_FOUND_DATA ? "a guess: its address is in the data"
         : how & RC_FOUND_ASIDE ? "a guess: one that is a guess calls it" : "nothing";
}

#endif
