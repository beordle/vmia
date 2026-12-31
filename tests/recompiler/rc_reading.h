#ifndef VMIA_TESTS_RECOMPILER_RC_READING_H
#define VMIA_TESTS_RECOMPILER_RC_READING_H

// What a function of the reading form (runtime/recompiler/reading.h) is linked against when it is
// run by itself: the state it was entered with, for the registers it reads as entered, and a way
// out for what it names of the machine that is not there (a call by address, a helper, ...).

#include <stddef.h>
#include <stdint.h>

// Before a function is run: the state at its entry (`size` bytes, the stack pointer at
// `sp_offset` of it), and where to go when the function names what is not there (`needs` is
// called with what; it does not return). `other` is what a register reads as in a function the
// first one calls, where it is read as that function was entered with it and is no parameter:
// nobody keeps that, so the caller runs the call twice with two values, and rc_reading_poisoned
// says after a run whether any was read.
void rc_reading_enter(const unsigned char *state, size_t size, uint32_t sp_offset, uint64_t other, void (*needs)(const char *what));
int rc_reading_poisoned(void);

// The functions of the reading form (its table), so that a call by address finds the one called,
// and where in a state the registers arguments are passed in are, in their order.
struct RcReadingRun;
void rc_reading_functions(const struct RcReadingRun *table, size_t n, const uint32_t *passing, size_t count);

#endif
