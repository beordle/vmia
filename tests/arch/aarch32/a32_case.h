#ifndef VMIA_TESTS_AARCH32_A32_CASE_H
#define VMIA_TESTS_AARCH32_A32_CASE_H

// What test_a32_diff.c (on the host) and a32_oracle.c (an ARM Linux program, run by qemu-arm) say
// to each other, in this byte order on both sides (little-endian): a case is code for a page at
// A32_CODE_BASE, a data page at A32_DATA_BASE and the registers; its outcome the registers after
// it, or the signal that stopped it, and the data page.

#include <stdint.h>

enum {
    // Far from where qemu-arm puts what it maps itself (from 0x40000000 up), so that an address a
    // case makes up faults in both.
    A32_CODE_BASE = 0x20000000u,
    A32_CODE_SIZE = 0x400u,
    A32_DATA_BASE = 0x21000000u,
    A32_DATA_SIZE = 0x400u,
    A32_CTX_BASE = 0x22000000u,
    A32_PAGE = 0x1000u, // each is a page: what is past its size is zeros as a case starts
    A32_MAGIC = 0x41333243u, // "C23A"
};

// The context page the stubs use (a32_oracle.c runs the case's code page from its first byte):
// r0..r14 at 0, the APSR at 64, the oracle's SP at 68.
typedef struct A32Context {
    uint32_t r[16];
    uint32_t apsr;
    uint32_t host_sp;
} A32Context;

typedef struct A32CaseIn {
    uint32_t magic;
    uint32_t r[15];
    uint32_t apsr; // NZCV, Q, GE as the APSR has them
    unsigned char code[A32_CODE_SIZE];
    unsigned char data[A32_DATA_SIZE];
} A32CaseIn;

typedef struct A32CaseOut {
    uint32_t magic;
    uint32_t signo; // 0: the code reached its end
    uint32_t pc;    // with a signal: where (the address), and cpsr its CPSR
    uint32_t cpsr;
    uint32_t r[15];
    uint32_t tls, tls_ro; // TPIDRURW and TPIDRURO (the thread pointer) as the case started
    unsigned char data[A32_DATA_SIZE];
} A32CaseOut;

#endif
