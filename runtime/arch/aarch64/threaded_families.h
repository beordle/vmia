// The instruction families of the threaded tier's generic gadget library (threaded.c, "Running
// an instruction as it is"; refactor/32-no-jit.md, section 4.4.1), one list for its two readers:
// threaded_exec.S, which writes every member of each family into the library, and threaded.c,
// which finds an instruction's family and its member. No include guard: each reader defines TF and
// includes the list.
//
// A family is a base encoding whose register fields are the library's fixed registers (below),
// and up to four fields that vary (shift and width of each, a width 0 for none): the family has
// one member for each value of those fields together, in order, the first field's bits lowest,
// each member `instruction; ret` (8 bytes) at the family's start + 8 * its index. The kinds say
// what each register field of the guest's instruction is (at bits 0, 5, 16 and 10), and `out`
// which of them the instruction writes.
//
//   TF(name, base, kind0, kind5, kind16, kind10, out, s0, w0, s1, w1, s2, w2, s3, w3)
//
// The library's registers (threaded_exec.S, aarch64_threaded_exec): a general register field is
// x4 (bits 0), x2 (5), x6 (16), x3 (10); a SIMD&FP one is v0 (0), v1 (5; v1..v4 for a TBL's
// table), v5 (16), v6 (10). A load or store has its host address in x2 and its first register (or
// list) at bits 0.

#define TF_G0 (4<<0)
#define TF_G5 (2<<5)
#define TF_G16 (6<<16)
#define TF_G10 (3<<10)
#define TF_V0 (0<<0)
#define TF_V5 (1<<5)
#define TF_V16 (5<<16)
#define TF_V10 (6<<10)

// Kinds of a register field (not used by the assembler).
#define TFK_NONE 0
#define TFK_X 1     // a general register, 31 the zero register
#define TFK_V 2     // a SIMD&FP register
#define TFK_VIDX 3  // the element register of a by-element operation: 4 bits or 5 (with M, bit 20)
#define TFK_VTBL 4  // a TBL's or TBX's table: len + 1 registers (bits 14:13)
#define TFK_VLIST 5 // a structure load's or store's registers
#define TFK_ADDR 6  // the host address of a load or store
#define TFK_XPAIR 7 // a CASP's even register and the next one
// What the instruction writes (not used by the assembler).
#define TFO_0 1
#define TFO_16 2
#define TFO_10 4

// ---- General registers ----------------------------------------------------------------------------
TF(logsr, 0x0a000000|TF_G0|TF_G5|TF_G16, TFK_X, TFK_X, TFK_X, TFK_NONE, TFO_0, 29, 3, 21, 3, 10, 6, 0, 0)
TF(addsr, 0x0b000000|TF_G0|TF_G5|TF_G16, TFK_X, TFK_X, TFK_X, TFK_NONE, TFO_0, 29, 3, 22, 2, 10, 6, 0, 0)
TF(addext, 0x0b200000|TF_G0|TF_G5|TF_G16, TFK_X, TFK_X, TFK_X, TFK_NONE, TFO_0, 29, 3, 10, 6, 0, 0, 0, 0)
TF(adc, 0x1a000000|TF_G0|TF_G5|TF_G16, TFK_X, TFK_X, TFK_X, TFK_NONE, TFO_0, 29, 3, 0, 0, 0, 0, 0, 0)
TF(rmif, 0xba000400|TF_G5, TFK_NONE, TFK_X, TFK_NONE, TFK_NONE, 0, 15, 6, 0, 4, 0, 0, 0, 0)
TF(setf, 0x3a00080d|TF_G5, TFK_NONE, TFK_X, TFK_NONE, TFK_NONE, 0, 14, 1, 0, 0, 0, 0, 0, 0)
TF(dp3, 0x1b000000|TF_G0|TF_G5|TF_G16|TF_G10, TFK_X, TFK_X, TFK_X, TFK_X, TFO_0, 29, 3, 21, 3, 15, 1, 0, 0)
TF(dp2, 0x1ac00000|TF_G0|TF_G5|TF_G16, TFK_X, TFK_X, TFK_X, TFK_NONE, TFO_0, 31, 1, 29, 1, 10, 6, 0, 0)
TF(dp1, 0x5ac00000|TF_G0|TF_G5, TFK_X, TFK_X, TFK_NONE, TFK_NONE, TFO_0, 31, 1, 10, 6, 0, 0, 0, 0)
TF(extr, 0x13800000|TF_G0|TF_G5|TF_G16, TFK_X, TFK_X, TFK_X, TFK_NONE, TFO_0, 31, 1, 22, 1, 10, 6, 0, 0)

// ---- Scalar floating point --------------------------------------------------------------------------
TF(fp_dp1, 0x1e204000|TF_V0|TF_V5, TFK_V, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 22, 2, 15, 6, 0, 0, 0, 0)
TF(fp_cmp, 0x1e202000|TF_V5|TF_V16, TFK_NONE, TFK_V, TFK_V, TFK_NONE, 0, 22, 2, 14, 2, 4, 1, 0, 0)
TF(fp_cmpz, 0x1e202008|TF_V5, TFK_NONE, TFK_V, TFK_NONE, TFK_NONE, 0, 22, 2, 14, 2, 4, 1, 0, 0)
TF(fp_imm, 0x1e201000|TF_V0, TFK_V, TFK_NONE, TFK_NONE, TFK_NONE, TFO_0, 22, 2, 13, 8, 0, 0, 0, 0)
TF(fp_dp2, 0x1e200800|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 22, 2, 12, 4, 0, 0, 0, 0)
TF(fp_csel, 0x1e200c00|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 22, 2, 12, 4, 0, 0, 0, 0)
TF(fp_dp3, 0x1f000000|TF_V0|TF_V5|TF_V16|TF_V10, TFK_V, TFK_V, TFK_V, TFK_V, TFO_0, 21, 3, 15, 1, 0, 0, 0, 0)
TF(fp_togpr, 0x1e200000|TF_G0|TF_V5, TFK_X, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 31, 1, 22, 2, 16, 5, 0, 0)
TF(fp_fromgpr, 0x1e200000|TF_V0|TF_G5, TFK_V, TFK_X, TFK_NONE, TFK_NONE, TFO_0, 31, 1, 22, 2, 16, 5, 0, 0)
TF(fix_fromgpr, 0x1e020000|TF_V0|TF_G5, TFK_V, TFK_X, TFK_NONE, TFK_NONE, TFO_0, 31, 1, 22, 2, 16, 1, 10, 6)
TF(fix_togpr, 0x1e180000|TF_G0|TF_V5, TFK_X, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 31, 1, 22, 2, 16, 1, 10, 6)

// ---- AdvSIMD vector ---------------------------------------------------------------------------------
TF(s3same, 0x0e200400|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 29, 2, 22, 2, 11, 5, 0, 0)
TF(s3same_h, 0x0e400400|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 29, 2, 23, 1, 11, 3, 0, 0)
TF(s3extra, 0x0e008400|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 29, 2, 22, 2, 11, 4, 0, 0)
TF(s2misc, 0x0e200800|TF_V0|TF_V5, TFK_V, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 29, 2, 22, 2, 12, 5, 0, 0)
TF(s2misc_h, 0x0e780800|TF_V0|TF_V5, TFK_V, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 29, 2, 23, 1, 12, 5, 0, 0)
TF(sacross, 0x0e300800|TF_V0|TF_V5, TFK_V, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 29, 2, 22, 2, 12, 5, 0, 0)
TF(s3diff, 0x0e200000|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 29, 2, 22, 2, 12, 4, 0, 0)
TF(copy_vv, 0x0e000400|TF_V0|TF_V5, TFK_V, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 29, 2, 16, 5, 11, 4, 0, 0)
TF(copy_vg, 0x0e000400|TF_V0|TF_G5, TFK_V, TFK_X, TFK_NONE, TFK_NONE, TFO_0, 30, 1, 16, 5, 11, 4, 0, 0)
TF(copy_gv, 0x0e000400|TF_G0|TF_V5, TFK_X, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 30, 1, 16, 5, 11, 4, 0, 0)
TF(sshift, 0x0f000400|TF_V0|TF_V5, TFK_V, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 29, 2, 16, 7, 11, 5, 0, 0)
TF(sindex, 0x0f000000|TF_V0|TF_V5|(5<<16), TFK_V, TFK_V, TFK_VIDX, TFK_NONE, TFO_0, 29, 2, 20, 4, 12, 4, 11, 1)
TF(sperm, 0x0e000800|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 30, 1, 22, 2, 12, 3, 0, 0)
TF(sext, 0x2e000000|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 30, 1, 22, 2, 11, 4, 0, 0)
TF(stbl, 0x0e000000|TF_V0|TF_V5|TF_V16, TFK_V, TFK_VTBL, TFK_V, TFK_NONE, TFO_0, 30, 1, 22, 2, 12, 3, 0, 0)

// ---- AdvSIMD scalar ---------------------------------------------------------------------------------
TF(c3same, 0x5e200400|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 29, 1, 22, 2, 11, 5, 0, 0)
TF(c3same_h, 0x5e400400|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 29, 1, 23, 1, 11, 3, 0, 0)
TF(c3extra, 0x5e008400|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 29, 1, 22, 2, 11, 4, 0, 0)
TF(c2misc, 0x5e200800|TF_V0|TF_V5, TFK_V, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 29, 1, 22, 2, 12, 5, 0, 0)
TF(c2misc_h, 0x5e780800|TF_V0|TF_V5, TFK_V, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 29, 1, 23, 1, 12, 5, 0, 0)
TF(cpair, 0x5e300800|TF_V0|TF_V5, TFK_V, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 29, 1, 22, 2, 12, 5, 0, 0)
TF(c3diff, 0x5e200000|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 29, 1, 22, 2, 12, 4, 0, 0)
TF(ccopy, 0x5e000400|TF_V0|TF_V5, TFK_V, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 16, 5, 0, 0, 0, 0, 0, 0)
TF(cshift, 0x5f000400|TF_V0|TF_V5, TFK_V, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 29, 1, 16, 7, 11, 5, 0, 0)
TF(cindex, 0x5f000000|TF_V0|TF_V5|(5<<16), TFK_V, TFK_V, TFK_VIDX, TFK_NONE, TFO_0, 29, 1, 20, 4, 12, 4, 11, 1)

// ---- Cryptography -----------------------------------------------------------------------------------
TF(aes, 0x4e280800|TF_V0|TF_V5, TFK_V, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 22, 2, 12, 5, 0, 0, 0, 0)
TF(sha3, 0x5e000000|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 22, 2, 12, 3, 0, 0, 0, 0)
TF(sha2, 0x5e280800|TF_V0|TF_V5, TFK_V, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 22, 2, 12, 5, 0, 0, 0, 0)
TF(sha512_3, 0xce608000|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 14, 1, 10, 2, 0, 0, 0, 0)
TF(crypto4, 0xce000000|TF_V0|TF_V5|TF_V16|TF_V10, TFK_V, TFK_V, TFK_V, TFK_V, TFO_0, 21, 2, 0, 0, 0, 0, 0, 0)
TF(xar, 0xce800000|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 10, 6, 0, 0, 0, 0, 0, 0)
TF(sha512_2, 0xcec08000|TF_V0|TF_V5, TFK_V, TFK_V, TFK_NONE, TFK_NONE, TFO_0, 10, 2, 0, 0, 0, 0, 0, 0)
TF(sm3tt, 0xce408000|TF_V0|TF_V5|TF_V16, TFK_V, TFK_V, TFK_V, TFK_NONE, TFO_0, 12, 2, 10, 2, 0, 0, 0, 0)

// ---- Loads and stores, at the host address in x2 (no offset, no writeback) --------------------------
TF(m1g, 0x39000000|TF_G0|TF_G5, TFK_X, TFK_ADDR, TFK_NONE, TFK_NONE, TFO_0, 30, 2, 22, 2, 0, 0, 0, 0)
TF(m1v, 0x3d000000|TF_V0|TF_G5, TFK_V, TFK_ADDR, TFK_NONE, TFK_NONE, TFO_0, 30, 2, 22, 2, 0, 0, 0, 0)
TF(mpg, 0x29000000|TF_G0|TF_G5|TF_G10, TFK_X, TFK_ADDR, TFK_NONE, TFK_X, TFO_0|TFO_10, 30, 2, 22, 1, 0, 0, 0, 0)
TF(mpv, 0x2d000000|TF_V0|TF_G5|TF_V10, TFK_V, TFK_ADDR, TFK_NONE, TFK_V, TFO_0|TFO_10, 30, 2, 22, 1, 0, 0, 0, 0)
TF(macq, 0x089f7c00|TF_G0|TF_G5, TFK_X, TFK_ADDR, TFK_NONE, TFK_NONE, TFO_0, 30, 2, 22, 1, 15, 1, 0, 0)
TF(mldapr, 0x38bfc000|TF_G0|TF_G5, TFK_X, TFK_ADDR, TFK_NONE, TFK_NONE, TFO_0, 30, 2, 0, 0, 0, 0, 0, 0)
TF(mrcpc, 0x19000000|TF_G0|TF_G5, TFK_X, TFK_ADDR, TFK_NONE, TFK_NONE, TFO_0, 30, 2, 22, 2, 0, 0, 0, 0)
TF(mlse, 0x38200000|TF_G0|TF_G5|TF_G16, TFK_X, TFK_ADDR, TFK_X, TFK_NONE, TFO_0, 30, 2, 22, 2, 12, 4, 0, 0)
TF(mcas, 0x08a07c00|TF_G0|TF_G5|TF_G16, TFK_X, TFK_ADDR, TFK_X, TFK_NONE, TFO_16, 30, 2, 22, 1, 15, 1, 0, 0)
TF(mcasp, 0x08207c00|TF_G0|TF_G5|TF_G16, TFK_XPAIR, TFK_ADDR, TFK_XPAIR, TFK_NONE, TFO_16, 30, 1, 22, 1, 15, 1, 0, 0)
TF(mmult, 0x0c000000|TF_V0|TF_G5, TFK_VLIST, TFK_ADDR, TFK_NONE, TFK_NONE, TFO_0, 30, 1, 22, 1, 10, 6, 0, 0)
TF(msingle, 0x0d000000|TF_V0|TF_G5, TFK_VLIST, TFK_ADDR, TFK_NONE, TFK_NONE, TFO_0, 30, 1, 21, 2, 10, 6, 0, 0)
TF(mzva, 0xd50b7420|2, TFK_NONE, TFK_NONE, TFK_NONE, TFK_NONE, 0, 0, 0, 0, 0, 0, 0, 0, 0)

// ---- System registers and PSTATE --------------------------------------------------------------------
TF(msrimm, 0xd500401f, TFK_NONE, TFK_NONE, TFK_NONE, TFK_NONE, 0, 16, 3, 5, 7, 0, 0, 0, 0)
TF(mrs3, 0xd53b0000|TF_G0, TFK_X, TFK_NONE, TFK_NONE, TFK_NONE, TFO_0, 5, 11, 0, 0, 0, 0, 0, 0)
TF(msr3, 0xd51b0000|TF_G0, TFK_X, TFK_NONE, TFK_NONE, TFK_NONE, 0, 5, 11, 0, 0, 0, 0, 0, 0)
