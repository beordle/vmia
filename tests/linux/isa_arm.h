// The AArch64 functions isa_call.c runs through /dev/vmia-isa (isa_arm.c): their places in the
// table the blob starts with, each entry the function's offset from the blob's start.
#ifndef TESTS_LINUX_ISA_ARM_H
#define TESTS_LINUX_ISA_ARM_H

enum {
    ARM_RETURN, // hvc #0: where a called function's x30 points
    ARM_EMPTY,
    ARM_MIX,
    ARM_COLLATZ,
    ARM_POLY,
    ARM_FSUM,
    ARM_BYTES,
    ARM_SVC,
    ARM_SYSTEM,
    ARM_FSTAT,
    ARM_NEST,
    ARM_NEST_AFTER, // the instruction after ARM_NEST's hvc #1
    ARM_FLAGS,
    ARM_TLS,
    ARM_LOAD,
    ARM_SPIN,
    ARM_STORE,
    ARM_COUNT,
};

#endif
