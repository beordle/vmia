#ifndef VMIA_TESTS_RECOMPILER_RC_READING_H
#define VMIA_TESTS_RECOMPILER_RC_READING_H

// What a function of the reading form (runtime/recompiler/reading.h) is linked against when it is
// run by itself: the state it was entered with, for the registers it reads as entered, and a way
// out for what it names of the machine that is not there (a call by address, a helper, ...).

#include <stddef.h>
#include <stdint.h>

// Before a function is run: the state at its entry (`size` bytes, the stack pointer's value in
// it `sp`), and where to go when the function names what is not there (`needs` is called with
// what; it does not return).
void rc_reading_enter(const unsigned char *state, size_t size, uint64_t sp, void (*needs)(const char *what));

#endif
