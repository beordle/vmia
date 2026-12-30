#ifndef ELF_RUNTIME_RECOMPILER_PROGRAM_H
#define ELF_RUNTIME_RECOMPILER_PROGRAM_H

// A program as the recompiler sees it (refactor/63-recompiler.md, section 0.3): its functions
// (func.h), who calls whom, and what each function does to the guest's state. Everything above one
// function starts here: calls between compiled functions, what a call takes and gives back, types.
//
// The functions are those of the entries given and every function a direct call of one of them
// names, and so on (and what RcSource.call_targets says indirect calls were seen to call). A
// call whose callee is not among them (it did not lift, or the limit was reached) has none.
//
// The call graph's strongly connected components are numbered bottom-up: a function's component
// is never below a component it calls into, so that going through the components in order meets
// every callee before its callers, but for the functions of one component, which call each other.

#include "func.h"

#include <stdio.h>

#define RC_NO_FUNC UINT32_MAX

// A call of the program: `site` of the caller's calls[], to the function `callee`.
typedef struct RcCallEdge {
    uint32_t caller, site, callee;
    uint8_t seen; // 1: an indirect call's callee, as a run saw it; 0: a direct call's
} RcCallEdge;

// What running a function from its entry until it returns may do to the guest's state, its callees
// included: bit i of reads[] and writes[] is the state's 8 bytes at 8 * i, read by a GET or written
// by a PUT. `whole`: all of it may be read and written, for one of the reasons RC_WHOLE_*.
// It is an upper bound that holds on every path, not what a run saw.
enum {
    RC_WHOLE_HELPER = 1,   // a helper of the front end's, or a span of the state moved whole
    RC_WHOLE_SYSCALL = 2,  // a system call
    RC_WHOLE_INDIRECT = 4, // an indirect call (what it was seen to call is not all it may call)
    RC_WHOLE_OPEN = 8,     // an indirect jump (RcFunc.open), or the function is not whole (truncated)
    RC_WHOLE_UNKNOWN = 16, // a direct call to code that is not a function of the program
    RC_WHOLE_CALLEE = 32,  // a callee is one of these
};

typedef struct RcSummary {
    uint64_t *reads, *writes; // words of RcProgram.state_words each
    uint8_t whole;            // RC_WHOLE_*, 0: reads and writes say all
} RcSummary;

typedef struct RcProgram {
    const IrGuest *guest;
    RcFunc **funcs; // sorted by entry
    size_t nfuncs;
    RcCallEdge *calls; // sorted by caller, then site; calls_of[i] to calls_of[i + 1] are function i's
    uint32_t *calls_of;
    size_t ncalls;
    uint32_t *scc; // of each function, bottom-up
    uint32_t nsccs;
    uint32_t *order; // the functions by scc, ascending
    RcSummary *summary;
    size_t state_words;
    size_t refused; // entries and callees that did not lift
    int truncated;  // max_funcs was reached
} RcProgram;

// Builds the program of `entries`: at most max_funcs functions of at most max_blocks blocks. 0, or
// -1 without memory (the program is then empty and needs no rc_program_destroy).
int rc_program_build(RcProgram *p, const IrGuest *guest, const uint64_t *entries, size_t nentries, const RcSource *source,
                     size_t max_funcs, size_t max_blocks);
void rc_program_destroy(RcProgram *p);

// The function entered at pc, or RC_NO_FUNC.
uint32_t rc_program_func(const RcProgram *p, uint64_t entry);

// The program as text: a function a paragraph, its callees and its summary.
void rc_program_print(const RcProgram *p, FILE *out);

#endif
