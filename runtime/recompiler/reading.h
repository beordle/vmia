#ifndef ELF_RUNTIME_RECOMPILER_READING_H
#define ELF_RUNTIME_RECOMPILER_READING_H

// What the reading form of the recompiler's C (emit_c.h, RcEmitC.reading) is written against: the
// guest's memory at its own addresses, and by name what the function does not hold in C yet.

#include <setjmp.h>
#include <stdarg.h>

#include "recompiler/emitted.h"

// A register the program uses as an address (types.h): the guest's own address, 64 bits.
typedef uint64_t ptr_t;

#define mem8(a) (*(uint8_t *)(uintptr_t)(a))
#define mem16(a) (*(uint16_t *)(uintptr_t)(a))
#define mem32(a) (*(uint32_t *)(uintptr_t)(a))
#define mem64(a) (*(uint64_t *)(uintptr_t)(a))
#define mem128(a) (*(IrV128 *)(uintptr_t)(a))
// An address as an array's, by the size of what is read or written through it times a value:
// u32s(p)[i] is mem32(p + (i << 2)).
#define u16s(a) ((uint16_t *)(uintptr_t)(a))
#define u32s(a) ((uint32_t *)(uintptr_t)(a))
#define u64s(a) ((uint64_t *)(uintptr_t)(a))
#define v128s(a) ((IrV128 *)(uintptr_t)(a))
// Of a function whose frame is known whole there is no stack pointer: what was in the frame is
// the function's own objects (frame_N: N bytes below the return address), and an address in it is
// addr(frame_N) plus a distance. rc_frame(k) is an address k from where the stack pointer was at
// entry that is in none of them: the return address at 0, what the caller left above.
#define addr(x) ((uint64_t)(uintptr_t)&(x))
uint64_t rc_frame(int64_t plus);
static inline unsigned char *rc_at(uint64_t a) { return (unsigned char *)(uintptr_t)a; }

// The rest of the machine: the state's bytes for what is not a variable, and the environment the
// helpers are given.
extern unsigned char *const st;
extern RcEnv *const env;

// A register the function reads as it was entered without it being one of its parameters: the
// stack pointer, a register it saves in a cell somebody else can see, one no function writes.
uint64_t rc_entry_u64(uint32_t offset);
IrV128 rc_entry_v128(uint32_t offset);
#define rc_entry(name, offset) rc_entry_u64(offset)
#define rc_entry_vector(name, offset) rc_entry_v128(offset)
// The stack pointer, of a function whose frame is not known whole: it works below it. Where the
// text is a program of its own there is no stack but C's, and the function has room there.
#ifdef RC_ALONE
#include <alloca.h>
uint64_t rc_alone_stack(void); // the first stack, for the program's entry; 0 from then on
enum { RC_ALONE_ROOM = 1 << 16 };
static inline uint64_t rc_alone_top(uint64_t room) { return (room + RC_ALONE_ROOM - 1024) & ~(uint64_t)15; }
#define rc_entry_stack(name, offset) \
    __extension__({ uint64_t first = rc_alone_stack(); first ? first : rc_alone_top((uint64_t)(uintptr_t)alloca(RC_ALONE_ROOM)) - 8; })
#else
#define rc_entry_stack(name, offset) rc_entry_u64(offset)
#endif
// The number in the low half of a vector register, as it is passed among a variable number of
// arguments, and a register that holds one.
static inline double rc_double(IrV128 x) {
    double d;
    memcpy(&d, &x.lo, sizeof d);
    return d;
}
static inline IrV128 rc_of_double(double d) {
    IrV128 x = {0, 0};
    memcpy(&x.lo, &d, sizeof d);
    return x;
}

// What the call or the system call just made left in a register that is not its result and that
// it is not known to keep.
uint64_t rc_left_u64(const char *name);
IrV128 rc_left_v128(const char *name);
#define rc_left(name) rc_left_u64(#name)
#define rc_left_vector(name) rc_left_v128(#name)
// What a function gives its caller beside its result, in a register: said by the function before
// it returns (or by the one it left through, with a jump in place of a return), and read by the
// caller right after the call. What was said before the called function was entered is not given.
void rc_give_u64(const char *name, uint64_t value);
uint64_t rc_given_u64(const char *name);
#define rc_give(name, value) rc_give_u64(#name, value)
#define rc_given(name) rc_given_u64(#name)
void rc_give_v128(const char *name, IrV128 value);
IrV128 rc_given_v128(const char *name);
#define rc_give_vector(name, value) rc_give_v128(#name, value)
#define rc_given_vector(name) rc_given_v128(#name)

// Leaving for code that is not a function of the program, by address: a call, and a jump (which
// does not come back; its value is for `return`).
// A call by address: its arguments by position, in the registers arguments are passed in, and its
// result. (rc_call_n is the same with their count, so that it can be run.)
uint64_t rc_call_n(uint64_t pc, unsigned n, ...);
#define RC_COUNT_(zero, a, b, c, d, e, f, g, h, n, ...) n
#define rc_call(pc, ...) rc_call_n(pc, RC_COUNT_(0, ##__VA_ARGS__, 8, 7, 6, 5, 4, 3, 2, 1, 0), ##__VA_ARGS__)
// The same with arguments in vector registers, which are said first: rc_call_vectors(pc,
// rc_vectors(x, y), ...). A result in a vector register is rc_given_vector's after the call.
void rc_hand_vectors(unsigned n, const IrV128 *vectors);
#define rc_vectors(...) sizeof((IrV128[]){__VA_ARGS__}) / sizeof(IrV128), (IrV128[]){__VA_ARGS__}
#define rc_call_vectors(pc, vectors, ...) (rc_hand_vectors(vectors), rc_call(pc, ##__VA_ARGS__))
uint64_t rc_stack(unsigned n);     // the n-th word on the stack at a call, where the frame is not known
uint64_t rc_jump(uint64_t pc);
// Where a call that does not return would return to: nothing is written from there on.
_Noreturn void rc_never(void);
IrV128 rc_jump_vector(uint64_t pc);
// A function that may be gone back to (RcFuncStack.again) keeps where it returns to, `back`: a mark
// of its caller's, which going back there finds again with the value the call then has. What the
// caller's variables hold then is what they held at the call, or what was put in them since.
typedef struct rc_mark {
    jmp_buf there;
    uint64_t value;
    uint64_t depth; // for who runs the text: what it has to find again there
} rc_mark;
#define rc_again(mark, call) (setjmp((mark)->there) ? (mark)->value : (rc_back_is(addr(*(mark))), (call)))
void rc_back_is(uint64_t back);
uint64_t rc_back(void);
_Noreturn void rc_go_back(uint64_t back, uint64_t value);
// A system call: its number, then the arguments the function gave it, and its result.
// (rc_syscall_n is the same with their count, so that it can be run.)
uint64_t rc_syscall_n(unsigned n, ...);
#define rc_syscall(...) rc_syscall_n(RC_COUNT_(0, ##__VA_ARGS__, 8, 7, 6, 5, 4, 3, 2, 1, 0), ##__VA_ARGS__)
// A helper of the guest's front end, by its name, and its three operands (what it reads and
// writes of the state besides is the helper's own).
uint64_t rc_helper(const char *name, uint64_t a, uint64_t b, uint64_t c);
// One that is a function of two vector registers is written as that function (its definition, at
// the top of the text, calls these): `into` and `from` are put where the helper reads them, and
// what is there otherwise is put back. The first gives the vector it leaves in the first.
static inline uint64_t rc_helper_of(const char *name, uint64_t a, uint64_t b, uint64_t c, uint32_t at_into, IrV128 *into, uint32_t at_from, IrV128 from) {
    IrV128 was_into, was_from;
    __builtin_memcpy(&was_into, st + at_into, 16), __builtin_memcpy(&was_from, st + at_from, 16);
    __builtin_memcpy(st + at_into, into, 16), __builtin_memcpy(st + at_from, &from, 16);
    uint64_t r = rc_helper(name, a, b, c);
    __builtin_memcpy(into, st + at_into, 16);
    __builtin_memcpy(st + at_into, &was_into, 16), __builtin_memcpy(st + at_from, &was_from, 16);
    return r;
}
_Noreturn void rc_trap(unsigned trap, uint64_t pc); // the guest stops there

// What the calls of the reading form's functions from a state (RcReadingRun, emitted.h) read it with.
static inline uint64_t rc_run_u64(const unsigned char *state, uint32_t offset) {
    uint64_t x;
    __builtin_memcpy(&x, state + offset, sizeof x);
    return x;
}
static inline IrV128 rc_run_v128(const unsigned char *state, uint32_t offset) {
    IrV128 x;
    __builtin_memcpy(&x, state + offset, sizeof x);
    return x;
}

#endif
