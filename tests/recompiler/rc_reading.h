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
// The stacks of called functions are `lower` bytes below their usual place from now on (less than
// a page): a function that gives the same wherever its frames are does not use an address of one
// as a number.
void rc_reading_place(size_t lower);
int rc_reading_poisoned(void);
// A function that asks for a system call (values[0] its number, then the n - 1 arguments it gives)
// is given what `of` returns: the call is not made. Without one, it needs what is not there.
void rc_reading_syscalls(uint64_t (*of)(unsigned n, const uint64_t *values));
// The helpers the reading form calls by name: the guest's (IrGuest.helpers). One that touches the
// state runs on the state the function was entered with, where the text put what it reads; one
// that does not say what of the state it touches (IrHelper.reads, writes) is not run: the text
// cannot have put it there. Without the table, a helper is something that is not there.
struct IrHelper;
void rc_reading_helpers(const struct IrHelper *const *table, uint32_t n);
void *rc_reading_last(void); // the function of the reading form entered last: where a run failed, or near it
const char *rc_reading_first(void); // the first such read of the last run, in words

// Where the stacks of called functions are (rc_reading.c): an address in them that the reading
// form stores outside a frame is an address of a frame.
void rc_reading_stacks(uint64_t *from, uint64_t *to);

// The functions of the reading form (its table), so that a call by address finds the one called,
// and where in a state the registers arguments are passed in are, in their order.
struct RcReadingRun;
// `unwritten`: where the registers no function of the program writes are.
void rc_reading_functions(const struct RcReadingRun *table, size_t n, const uint32_t *passing, size_t count, const uint32_t *unwritten,
                          size_t nunwritten);

#endif
