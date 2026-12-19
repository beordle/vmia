// Differential fuzzing of the instruction decoder (runtime/arch/x86_64/decode.h) against GNU
// objdump (as Intel 64 decodes, which the decoder follows where AMD differs, as for 66 jcc): instructions mutated from a seed corpus, by a seeded generator, so a run is the same
// every time. Where objdump decodes an instruction, the decoder must give it the same length or
// refuse it (the translator then raises SIGILL at it, as a CPU without the extension does); a
// different length would translate the wrong bytes. What the decoder refuses that objdump decodes
// is counted, not failed. Each candidate sits in a 32-byte slot padded with NOPs, so objdump
// finds its way back to the next slot whatever it made of this one.
//
//   DECODE_FUZZ_SEED    the generator's seed (default 1)
//   DECODE_FUZZ_COUNT   candidates (default 20000, a second or two)
//   DECODE_FUZZ_SECONDS stop generating after this long (default 20)
//
// The fuzzing is skipped, and said so, without objdump; what it found (`found` below) is checked
// all the same.

#include "check.h"
#include "arch/x86_64/decode.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { SLOT = 32, MAX_INSN = 15, MAX_REPORTS = 20 };

// Seed corpus: an encoding of each kind the decoder tells apart.
static const struct {
    unsigned char len;
    unsigned char bytes[MAX_INSN];
} seeds[] = {
    {1, {0xc3}},                                           // ret
    {3, {0xc2, 0x10, 0x00}},                               // ret imm16
    {5, {0xe8, 1, 2, 3, 4}},                               // call rel32
    {2, {0xeb, 0x10}},                                     // jmp rel8
    {6, {0x0f, 0x84, 1, 2, 3, 4}},                         // jcc rel32
    {3, {0x48, 0x89, 0xe5}},                               // mov rbp, rsp
    {7, {0x48, 0x8b, 0x05, 1, 2, 3, 4}},                   // mov rax, [rip + disp32]
    {8, {0x48, 0x8b, 0x84, 0xc8, 1, 2, 3, 4}},             // mov rax, [rax + rcx*8 + disp32]
    {4, {0x48, 0x8b, 0x04, 0x25}},                         // (truncated SIB disp32)
    {9, {0x64, 0x48, 0x8b, 0x04, 0x25, 0x28, 0, 0, 0}},    // mov rax, fs:[0x28]
    {10, {0x48, 0xb8, 1, 2, 3, 4, 5, 6, 7, 8}},            // movabs rax, imm64
    {9, {0x48, 0xa1, 1, 2, 3, 4, 5, 6, 7}},                // (moffs, truncated)
    {10, {0x48, 0xa1, 1, 2, 3, 4, 5, 6, 7, 8}},            // mov rax, moffs64
    {6, {0x66, 0x67, 0xa1, 1, 2, 3}},                      // addr32 moffs, imm16 data
    {4, {0x66, 0x83, 0xc0, 0x01}},                         // add ax, 1
    {6, {0x66, 0x81, 0xc0, 0x01, 0x02, 0x03}},             // (66 81: imm16, one extra byte)
    {7, {0xc7, 0x44, 0x24, 0x08, 1, 2, 3}},                // (mov dword [rsp+8], imm32, truncated)
    {8, {0xc7, 0x44, 0x24, 0x08, 1, 2, 3, 4}},             // mov dword [rsp+8], imm32
    {4, {0xf6, 0x40, 0x10, 0x01}},                         // test byte [rax+16], 1
    {3, {0xf7, 0x40, 0x10}},                               // not/neg/test by reg field
    {2, {0xff, 0xd0}},                                     // call rax
    {3, {0xff, 0x24, 0xc5}},                               // jmp [rax*8 + disp32] (truncated)
    {4, {0xf3, 0x48, 0xab, 0x90}},                         // rep stosq
    {2, {0x0f, 0x05}},                                     // syscall
    {3, {0x0f, 0x1f, 0x00}},                               // nop dword [rax]
    {4, {0x66, 0x0f, 0x6f, 0xc1}},                         // movdqa xmm0, xmm1
    {5, {0x66, 0x0f, 0x3a, 0x0f, 0xc1}},                   // (palignr, no imm8)
    {6, {0x66, 0x0f, 0x3a, 0x0f, 0xc1, 0x08}},             // palignr xmm0, xmm1, 8
    {5, {0x66, 0x0f, 0x38, 0x00, 0xc1}},                   // pshufb xmm0, xmm1
    {4, {0xf3, 0x0f, 0xb8, 0xc1}},                         // popcnt eax, ecx
    {4, {0xf3, 0x0f, 0xbc, 0xc1}},                         // tzcnt eax, ecx
    {4, {0xc5, 0xfc, 0x28, 0xc1}},                         // vmovaps ymm0, ymm1
    {5, {0xc4, 0xe2, 0x7d, 0x18, 0x00}},                   // vbroadcastss ymm0, [rax]
    {6, {0xc4, 0xe3, 0x7d, 0x18, 0xc1, 0x01}},             // vinsertf128 ymm0, ymm0, xmm1, 1
    {5, {0xc4, 0xe2, 0xf0, 0xf5, 0xc2}},                   // bzhi rax, rdx, rcx
    {7, {0x62, 0xf1, 0x7c, 0x48, 0x10, 0x40, 0x01}},       // vmovups zmm0, [rax+64]
    {7, {0x62, 0xf3, 0x7d, 0x48, 0x1e, 0xc1, 0x05}},       // vpcmpud k0, zmm0, zmm1, 5
    {6, {0x62, 0xf5, 0x7c, 0x48, 0x58, 0xc1}},             // vaddph zmm0, zmm0, zmm1 (map 5)
    {5, {0x8f, 0xe9, 0x78, 0x90, 0xc1}},                   // vprotb xmm0, xmm1, xmm0 (XOP)
    {6, {0x8f, 0xe8, 0x78, 0xc0, 0xc1, 0x03}},             // vprotb xmm0, xmm1, 3 (XOP imm)
    {4, {0x0f, 0x0f, 0xc1, 0xb4}},                         // pfmul mm0, mm1 (3DNow!)
    {3, {0xc6, 0xf8, 0x01}},                               // xabort 1
    {6, {0xc7, 0xf8, 1, 2, 3, 4}},                         // xbegin rel32
    {3, {0x0f, 0x01, 0xd0}},                               // xgetbv
    {2, {0xd9, 0xe8}},                                     // fld1
    {3, {0xdd, 0x44, 0x24}},                               // (fld qword [rsp+disp8], truncated)
    {4, {0xf0, 0x48, 0x0f, 0xb1}},                         // (lock cmpxchg, truncated)
    {5, {0xf0, 0x48, 0x0f, 0xb1, 0x0f}},                   // lock cmpxchg [rdi], rcx
    {4, {0x0f, 0xba, 0xe0, 0x05}},                         // bt eax, 5
    {5, {0x48, 0x69, 0xc0, 0x10, 0x00}},                   // (imul imm32, truncated)
    {7, {0x48, 0x69, 0xc0, 0x10, 0x00, 0x00, 0x00}},       // imul rax, rax, 16
    {3, {0x48, 0x6b, 0xc0}},                               // (imul imm8, truncated)
    {4, {0xc8, 0x10, 0x00, 0x01}},                         // enter 16, 1
    {3, {0x0f, 0xae, 0xf0}},                               // mfence
    {4, {0x48, 0x0f, 0xc7, 0x0e}},                         // cmpxchg16b [rsi]
    {4, {0xf3, 0x0f, 0x1e, 0xfa}},                         // endbr64
    {6, {0x2e, 0x3e, 0x26, 0x36, 0x65, 0x90}},             // segment prefixes, nop
    {6, {0x66, 0x0f, 0x78, 0xc1, 0x04, 0x08}},             // extrq xmm1, 4, 8 (SSE4a)
    {3, {0x0f, 0x22, 0xd8}},                               // mov cr3, rax
};

// What the fuzzing found, with the lengths a CPU gives them (-1: #UD, which the decoder refuses so
// the translator raises SIGILL there): checked without objdump.
static const struct {
    int len;
    unsigned char bytes[MAX_INSN];
} found[] = {
    {6, {0x66, 0x0f, 0x78, 0xc1, 0x04, 0x08}},                         // extrq xmm1, 4, 8
    {6, {0xf2, 0x0f, 0x78, 0xc1, 0x04, 0x08}},                         // insertq xmm0, xmm1, 4, 8
    {4, {0x66, 0x0f, 0x79, 0xc1}},                                     // extrq xmm0, xmm1
    {3, {0x0f, 0x78, 0xc8}},                                           // vmread rax, rcx
    {3, {0x0f, 0x22, 0x44}},                                           // mov cr0, rsp (mod ignored)
    {3, {0x0f, 0x21, 0x84}},                                           // mov rsp, dr0 (mod ignored)
    {-1, {0xd5, 0x10, 0x8b, 0x00}},                                    // APX: mov eax, [r16]
    {-1, {0xd4, 0x0a}},                                                // aam: #UD in 64-bit mode
    {-1, {0x0f, 0xa7, 0xc0}},                                          // xstore-rng (VIA)
    {9, {0x66, 0x48, 0x9a, 0, 0, 0, 0, 0, 0}},                         // call ptr16:32: REX.W over 66
};

static uint64_t rng;

static uint64_t next(void) { // xorshift64*
    rng ^= rng >> 12;
    rng ^= rng << 25;
    rng ^= rng >> 27;
    return rng * 0x2545f4914f6cdd1dull;
}

static unsigned below(unsigned n) { return (unsigned)(next() % n); }

static const unsigned char prefixes[] = {0x66, 0x67, 0xf0, 0xf2, 0xf3, 0x2e, 0x3e, 0x26, 0x36, 0x64, 0x65,
                                         0x40, 0x41, 0x44, 0x48, 0x4c, 0x4f};

// A mutation of a seed, as `len` bytes of `out` (the rest is NOP padding).
static size_t mutate(unsigned char *out) {
    unsigned seed = below(sizeof seeds / sizeof seeds[0]);
    size_t len = seeds[seed].len;
    memcpy(out, seeds[seed].bytes, len);
    unsigned rounds = 1 + below(3);
    for (unsigned r = 0; r < rounds; ++r) {
        switch (below(6)) {
        case 0: // a random byte
            out[below((unsigned)len)] = (unsigned char)next();
            break;
        case 1: // a bit
            out[below((unsigned)len)] ^= (unsigned char)(1u << below(8));
            break;
        case 2: // a prefix in front
            if (len < MAX_INSN) {
                memmove(out + 1, out, len++);
                out[0] = prefixes[below(sizeof prefixes)];
            }
            break;
        case 3: // a random byte at the end (a longer immediate or displacement)
            if (len < MAX_INSN) out[len++] = (unsigned char)next();
            break;
        case 4: // one byte fewer
            if (len > 1) --len;
            break;
        default: // the byte after the prefixes: another opcode of the same map
            for (size_t i = 0; i < len; ++i) {
                if (memchr(prefixes, out[i], sizeof prefixes)) continue;
                out[i + (out[i] == 0x0f && i + 1 < len)] = (unsigned char)next();
                break;
            }
            break;
        }
    }
    return len;
}

typedef struct {
    int ref_len; // objdump's length, or 0 for (bad)
} Reference;

static int run_objdump(const char *bin, size_t count, Reference *ref) {
    char command[1024];
    snprintf(command, sizeof command,
             "objdump -D -b binary -m i386:x86-64 -M intel64 --insn-width=%d '%s' 2>/dev/null", MAX_INSN + 1, bin);
    FILE *p = popen(command, "r");
    if (!p) return -1;
    char line[512];
    size_t found = 0;
    while (fgets(line, sizeof line, p)) {
        char *end;
        unsigned long address = strtoul(line, &end, 16);
        if (end == line || *end != ':' || address % SLOT) continue;
        size_t slot = address / SLOT;
        if (slot >= count) continue;
        char *bytes = strchr(end, '\t');
        if (!bytes) continue;
        char *mnemonic = strchr(bytes + 1, '\t');
        if (mnemonic) *mnemonic++ = 0;
        int n = 0; // the bytes: two hex digits each, separated by spaces
        for (char *t = strtok(bytes + 1, " \n"); t; t = strtok(NULL, " \n")) ++n;
        // objdump shows the prefixes up to a REX that a legacy prefix follows as an instruction of
        // their own ("gs rex.B"), while the CPU ignores that REX and runs them as part of the
        // instruction: not compared.
        int split = 0;
        if (mnemonic) {
            size_t m = strcspn(mnemonic, "\n");
            while (m && mnemonic[m - 1] == ' ') --m;
            size_t word = m;
            while (word && mnemonic[word - 1] != ' ') --word;
            split = !strncmp(mnemonic + word, "rex", 3);
        }
        ref[slot].ref_len = mnemonic && !strstr(mnemonic, "(bad)") && !split ? n : 0;
        ++found;
    }
    int status = pclose(p);
    return status == 0 && found ? 0 : -1;
}

int main(void) {
    // As an AMD CPU decodes them, which differs from an Intel one only in XOP (decode.h), as objdump
    // takes it; an Intel CPU's is POP r/m, refused (below).
    for (size_t i = 0; i < sizeof found / sizeof found[0]; ++i) {
        X86Decoded d;
        int status = x86_decode_as(found[i].bytes, MAX_INSN, &d, X86_DECODE_AS_AMD);
        CHECK_EQ(status ? -1 : (int)d.len, found[i].len);
    }
    // An instruction cut short by max_len is X86_DECODE_CUT, whatever its first bytes would be alone
    // (C4 and C5 were LES and LDS outside 64-bit mode).
    static const struct {
        unsigned char len;
        unsigned char bytes[MAX_INSN];
    } whole[] = {
        {5, {0xc4, 0x62, 0x45, 0x02, 0xcf}},             // vphaddd ymm9, ymm7, ymm7
        {4, {0xc5, 0xf8, 0x28, 0xc1}},                   // vmovaps xmm0, xmm1
        {6, {0x62, 0xf1, 0x7c, 0x48, 0x28, 0xc1}},       // vmovaps zmm0, zmm1
        {5, {0x66, 0xc4, 0xc1, 0x79, 0x6e}},             // (vmovd, no ModRM)
    };
    for (size_t i = 0; i < sizeof whole / sizeof whole[0]; ++i)
        for (size_t cut = 1; cut < whole[i].len; ++cut) {
            X86Decoded d;
            CHECK_EQ(x86_decode(whole[i].bytes, cut, &d), X86_DECODE_CUT);
        }
    // Prefixes the CPU ignores count toward the 15 bytes: 14 REX then INT3 is INT3, 15 bytes long (a
    // REX followed by another is not right before the opcode); 15 66 then INT3, or 14 then INT n,
    // are longer than 15 bytes, which the CPU refuses with #GP(0) (tests/linux/int_gates.c).
    {
        unsigned char b[32];
        X86Decoded d;
        memset(b, 0x48, 14);
        b[14] = 0xcc;
        CHECK_EQ(x86_decode(b, 15, &d), 0);
        CHECK_EQ((int)d.len, 15);
        CHECK_EQ((int)d.opcode, 0xcc);
        CHECK_EQ((int)d.prefix_end, 13); // the last REX is the instruction's
        memset(b, 0x66, 15);
        b[15] = 0xcc;
        CHECK_EQ(x86_decode(b, 15, &d), X86_DECODE_TOO_LONG);
        CHECK_EQ(x86_decode(b, 16, &d), X86_DECODE_TOO_LONG);
        CHECK_EQ(x86_decode(b, 14, &d), X86_DECODE_CUT); // cut short: not known to be too long
        memset(b, 0x66, 14);
        b[14] = 0xcd;
        b[15] = 0x2e;
        CHECK_EQ(x86_decode(b, 15, &d), X86_DECODE_TOO_LONG);
        CHECK_EQ(x86_decode(b, 32, &d), X86_DECODE_TOO_LONG);
        CHECK_EQ(x86_decode_compat(b, 32, &d), X86_DECODE_TOO_LONG);
        CHECK_EQ(x86_decode(b + 1, 15, &d), 0); // 13 of them: 15 bytes
        CHECK_EQ((int)d.len, 15);
    }
    // What a CPU refuses has a length all the same, which it decides first: as many prefixes as
    // make it 15 bytes, #UD (-1); one more, #GP(0) (X86_DECODE_TOO_LONG). The lengths an Intel
    // CPU gives them (tests/linux/insn_fetch.c; decode.c).
    static const struct {
        unsigned char len;
        unsigned char bytes[8];
    } refused_lengths[] = {
        {2, {0xd4, 0x0a}},                               // aam
        {2, {0xd5, 0x0a}},                               // aad
        {3, {0x0f, 0xa6, 0xc0}},                         // PadLock: a ModRM
        {7, {0x0f, 0xa7, 0x05, 0, 0, 0, 0}},             // ... and its displacement
        {4, {0x0f, 0x39, 0xc0, 0xc0}},                   // reserved escapes
        {5, {0x0f, 0x3b, 0xc0, 0xc0, 0xc0}},
        {2, {0x8f, 0xff}},                               // pop r/m is /0
        {2, {0xc4, 0xe0, 0x78, 0x00, 0xc0}},             // VEX map 0
        {5, {0xc4, 0xe5, 0x78, 0x00, 0xc0}},             // VEX map 5: a ModRM
        {6, {0xc4, 0xe7, 0x78, 0x00, 0xc0, 0x00}},       // VEX map 7: a ModRM and an imm8
        {2, {0x62, 0xf4, 0x7c, 0x48, 0x10, 0xc0}},       // EVEX map 4
        {6, {0x62, 0xf9, 0x7c, 0x48, 0x10, 0xc0}},       // EVEX with P0 bit 3 set
        {4, {0x48, 0xc5, 0xf8, 0x77}},                   // REX before VEX
        {3, {0x48, 0x8f, 0xe8, 0x78, 0x00, 0xc0, 0x00}}, // REX before XOP: pop r/m
        {2, {0x8f, 0xe8, 0x78, 0x00, 0xc0, 0x00}},       // XOP map 8 on AMD's CPUs: pop r/m /5
        {2, {0x8f, 0xc9, 0x78, 0x00, 0xc0}},             // map 9: /1
        {2, {0x8f, 0x0a, 0x78, 0x00, 0xc0, 0, 0, 0}},    // map 10: /1, a memory operand
    };
    for (size_t i = 0; i < sizeof refused_lengths / sizeof refused_lengths[0]; ++i) {
        unsigned char b[32];
        X86Decoded d;
        for (size_t extra = 0; extra < 2; ++extra) {
            size_t prefixes = 15 - refused_lengths[i].len + extra;
            memset(b, 0x2e, prefixes);
            memcpy(b + prefixes, refused_lengths[i].bytes, sizeof refused_lengths[i].bytes);
            CHECK_EQ(x86_decode(b, sizeof b, &d), extra ? X86_DECODE_TOO_LONG : -1);
            CHECK_EQ(x86_decode(b, 15, &d), extra ? X86_DECODE_TOO_LONG : -1);
        }
        // Cut short before its end, with fewer than 15 bytes: X86_DECODE_CUT.
        if (refused_lengths[i].len > 1)
            CHECK_EQ(x86_decode(refused_lengths[i].bytes, refused_lengths[i].len - 1u, &d), X86_DECODE_CUT);
    }
    // 8F and an XOP map: on an Intel CPU POP r/m, #UD with POP's length also where the bytes end
    // there (at the end of a page: SIGILL, not a page fault after it); on an AMD one XOP, cut short.
    {
        static const unsigned char xop[][6] = {
            {0x8f, 0xe8, 0x78, 0xc0, 0xc1, 0x03}, // vprotb xmm0, xmm1, 3: 6 bytes on AMD's
            {0x8f, 0xc9, 0x78, 0x90, 0xc1, 0x00}, // map 9: 5
            {0x8f, 0x0a, 0x78, 0x10, 0xc0, 0x00}, // map 10, an imm32: 9
        };
        static const unsigned char amd_len[] = {6, 5, 9};
        for (size_t i = 0; i < sizeof xop / sizeof xop[0]; ++i) {
            unsigned char b[16] = {0};
            memcpy(b, xop[i], sizeof xop[i]);
            X86Decoded d;
            for (size_t n = 2; n <= sizeof b; ++n) {
                CHECK_EQ(x86_decode(b, n, &d), -1);
                CHECK_EQ(x86_decode_compat(b, n, &d), -1);
                int amd = x86_decode_as(b, n, &d, X86_DECODE_AS_AMD);
                CHECK_EQ(amd, n < amd_len[i] ? X86_DECODE_CUT : 0);
                if (!amd) CHECK_EQ(d.len, amd_len[i]);
                CHECK_EQ(x86_decode_as(b, n, &d, X86_DECODE_AS_AMD | X86_DECODE_AS_COMPAT),
                         n < amd_len[i] ? X86_DECODE_CUT : 0);
            }
            // Decoded again as it was: the mode goes with it.
            CHECK_EQ(x86_decode_as(b, sizeof b, &d, X86_DECODE_AS_AMD), 0);
            CHECK_EQ(x86_decode_mode(&d), X86_DECODE_AS_AMD);
            CHECK_EQ(x86_decode_like(b, sizeof b, &d, &d), 0);
            CHECK_EQ(d.len, amd_len[i]);
        }
    }
    // A decode does not depend on the bytes after the instruction (decode.h): with fewer bytes than
    // it has it is cut short (too long from 15 on), with any more the same. The shadow engine decodes
    // a first instruction from its block's bytes and again from 15 (X86_SYSTEM_FETCH), and two
    // answers translated it again for ever: 8F with an XOP map then fewer than 3 bytes was POP's
    // ModRM and #UD, with them XOP and too long. Prefixes before mutated seeds (and before XOP with
    // each map), and random bytes after them, in 64-bit and 32-bit code, as Intel's and AMD's CPUs.
    rng = 0x2545f4914f6cdd1dull;
    size_t windows_bad = 0;
    for (size_t i = 0; i < 200000; ++i) {
        unsigned char b[SLOT];
        for (size_t k = 0; k < SLOT; ++k) b[k] = (unsigned char)next();
        size_t prefix_count = below(15);
        for (size_t k = 0; k < prefix_count; ++k) b[k] = below(2) ? 0x2eu : prefixes[below(sizeof prefixes)];
        if (below(8)) {
            unsigned char insn[MAX_INSN];
            memset(insn, 0x90, sizeof insn);
            size_t len = mutate(insn);
            memcpy(b + prefix_count, insn, len < SLOT - prefix_count ? len : SLOT - prefix_count);
        } else {
            b[prefix_count] = 0x8fu; // XOP, or POP r/m
            if (prefix_count + 1 < SLOT) b[prefix_count + 1] = (unsigned char)((next() & 0xe0u) | (8u + below(3)));
        }
        for (unsigned mode = 0; mode < 4; ++mode) {
            int compat = (mode & X86_DECODE_AS_COMPAT) != 0;
            X86Decoded whole, part;
            int status = x86_decode_as(b, SLOT, &whole, mode);
            int settled = 0;
            for (size_t n = 1; n <= SLOT; ++n) {
                int got = x86_decode_as(b, n, &part, mode);
                int same = got == status && (status || part.len == whole.len);
                // Cut short until it is the whole one's, then the whole one's.
                int ok = settled ? same : same || (got == X86_DECODE_CUT && n < MAX_INSN);
                settled |= same;
                if (!ok && ++windows_bad <= MAX_REPORTS) {
                    fprintf(stderr, "%s%s: %d with %zu bytes, %d with %d:", compat ? "compat" : "64-bit",
                            mode & X86_DECODE_AS_AMD ? ", AMD" : "", got, n, status, SLOT);
                    for (int k = 0; k < MAX_INSN + 2; ++k) fprintf(stderr, " %02x", b[k]);
                    fprintf(stderr, "\n");
                }
                if (!ok) break;
            }
        }
    }
    CHECK_EQ(windows_bad, 0);
    if (system("objdump --version >/dev/null 2>&1") != 0) {
        printf("decoder fuzzing skipped: no objdump\n");
        return 0;
    }
    const char *v = getenv("DECODE_FUZZ_SEED");
    uint64_t seed = v ? strtoull(v, NULL, 0) : 1;
    v = getenv("DECODE_FUZZ_COUNT");
    size_t count = v ? strtoull(v, NULL, 0) : 20000;
    v = getenv("DECODE_FUZZ_SECONDS");
    double seconds = v ? strtod(v, NULL) : 20;
    rng = seed * 0x9e3779b97f4a7c15ull | 1;

    unsigned char *image = malloc(count * SLOT);
    Reference *ref = calloc(count, sizeof *ref);
    if (!image || !ref) return 1;
    memset(image, 0x90, count * SLOT);
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    size_t made = 0;
    for (; made < count; ++made) {
        // Every 32 bytes of image is a candidate, then NOPs: what the decoder and objdump both see.
        mutate(image + made * SLOT);
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - start.tv_sec) + (now.tv_nsec - start.tv_nsec) / 1e9 > seconds) break;
    }

    const char *tmp = getenv("TMPDIR");
    char bin[512];
    snprintf(bin, sizeof bin, "%s/decode_fuzz_XXXXXX", tmp && *tmp ? tmp : "/tmp");
    int fd = mkstemp(bin);
    if (fd < 0) return 1;
    int wrote = write(fd, image, made * SLOT) == (ssize_t)(made * SLOT);
    close(fd);
    int ran = wrote && run_objdump(bin, made, ref) == 0;
    unlink(bin);
    if (!ran) {
        fprintf(stderr, "objdump did not run\n");
        return 1;
    }

    size_t compared = 0, refused = 0, mismatches = 0;
    for (size_t i = 0; i < made; ++i) {
        if (!ref[i].ref_len) continue;
        ++compared;
        X86Decoded d;
        const unsigned char *insn = image + i * SLOT;
        // objdump shows FWAIT and the x87 instruction after it as one ("fstsw"); the CPU runs two.
        size_t first = 0;
        while (first < MAX_INSN && (x86_is_legacy_prefix(insn[first]) || (insn[first] & 0xf0u) == 0x40u)) ++first;
        if (first < MAX_INSN && insn[first] == 0x9bu) continue;
        if (x86_decode_as(insn, MAX_INSN, &d, X86_DECODE_AS_AMD) != 0) { // objdump's XOP
            ++refused;
            continue;
        }
        if ((int)d.len == ref[i].ref_len) continue;
        if (++mismatches <= MAX_REPORTS) {
            fprintf(stderr, "length %zu, objdump %d:", d.len, ref[i].ref_len);
            for (int b = 0; b < MAX_INSN; ++b) fprintf(stderr, " %02x", insn[b]);
            fprintf(stderr, "\n");
        }
    }
    printf("    seed %llu: %zu candidates, %zu objdump decodes, %zu the decoder refuses, %zu of another length\n",
           (unsigned long long)seed, made, compared, refused, mismatches);
    CHECK_EQ(mismatches, 0);
    return check_result();
}
