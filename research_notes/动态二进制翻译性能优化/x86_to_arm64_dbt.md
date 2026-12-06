# Performance techniques in x86/x86-64 → ARM64 dynamic binary translators (Box64, FEX-Emu, Rosetta 2, QEMU TCG, ExaGear, Prism)

Source snapshots read for these notes:
- Box64 at commit `76a690cf67cc` (2026-12-03). Links below use `B/` for https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/
- FEX at commit `18f5d523395020de` (2026-12-04). Links use `F/` for https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/
- QEMU `master`, read on 2026-12-05.

Code facts come from reading those files directly. Anything not read directly from code or a primary document is marked as an inference.

---

## 1. Return and indirect-branch handling

### Takeaway
All three open translators now use a **private shadow stack of (guest return RIP, host return PC) pairs**:
- A guest CALL becomes a host `BL`/`BLR`.
- A guest RET pops a pair, compares it with the real guest return address, and on a match executes a host `RET`. The hardware return-address predictor (RAS) then predicts it.
- On a mismatch it falls back to the normal indirect lookup.

Rosetta 2 uses the same scheme (dougallj). Indirect-lookup structures differ:
- **Box64:** a radix-tree jump table indexed by every guest address bit, giving 3–4 dependent loads.
- **FEX:** a per-thread direct-mapped L1 of {host, guest} pairs, then a per-page L2 (off by default), then a shared robin-map L3.
- **QEMU:** a 4096-entry per-CPU `tb_jmp_cache` reached through a helper call (`lookup_and_goto_ptr`), then a global QHT.

### Cited Findings

**Box64 CALLRET (`BOX64_DYNAREC_CALLRET`)**

Options, from USAGE.md:
- 0: plain jump table.
- 1: "Try to optimize CALL/RET, skipping the jump table when possible".
- 2: adds "code to handle return to dirty/modified block". 2 is the default.
- 3: "also track dynablock usage so blocks are not reclaimed while still in use". Level 3 does not work on WowBox64.
- Source: [box64 USAGE.md](https://raw.githubusercontent.com/ptitSeb/box64/main/docs/USAGE.md)

Where the shadow stack lives:
- On Linux the CALLRET stack **is the native AArch64 `sp`**: `#define xCallRetSP xSP`, with `xSavedSP` in x28.
- In ARM64EC builds it is a separate private stack in x28 ("the CALLRET stack is private, ARM64EC code never uses x28").
- Source: [B/src/dynarec/arm64/arm64_mapping.h](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/arm64/arm64_mapping.h) (lines ~62–89)

CALL emission (opcode `0xE8`, in `dynarec_arm64_00.c`):
1. Push the guest return address to the guest stack (`PUSH1z`).
2. `ADR x4, <host return landing pad>`.
3. `STP x4, x2, [xCallRetSP, #-16]!` pushes the (host PC, guest RIP) pair.
4. `jump_to_next()`, which emits `BLR` instead of `BR` when the instruction `has_callret`, so LR and the RAS get the return site.
- At CALLRET ≥ 2 the landing pad is a `NOP` slot recorded in `dyn->callrets[]` (`CALLRET_RET` / `CALLRET_GETRET`).
- Source: [B/src/dynarec/arm64/dynarec_arm64_00.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/arm64/dynarec_arm64_00.c) (~L3940–3990, CALL Ed at ~L4640–4690); [B/src/dynarec/arm64/dynarec_arm64_helper.h](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/arm64/dynarec_arm64_helper.h) (L884–890)

RET emission (`ret_to_next()` in `dynarec_arm64_helper.c`):
1. `LDP xLR, x5, [xCallRetSP], #16`
2. `SUB x5, x5, xRIP`
3. `CBNZ x5, +8`
4. `RET xLR`
- **Fallback:** on a mismatch the "stack is unsync now", so it resets `sp = xSavedSP - 16` (in EC builds it reloads `callret_sp_top`). It then does the full `indirect_lookup` and `BR`.
- Source: [B/src/dynarec/arm64/dynarec_arm64_helper.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/arm64/dynarec_arm64_helper.c) (`ret_to_next`, ~L452–480)

What happens when a block that is a return target is invalidated:
- `InvalidDynablock()` overwrites every recorded callret landing pad with `ARCH_UDF` and flushes the icache.
- A stale native `RET` into that block then raises SIGILL.
- The signal handler matches the PC against `db->callrets[i].offs`. If the block is still clean, it re-NOPs the pads and continues. Otherwise it leaves the block at the right x86 PC.
- When the block is re-validated, the pads are set back to `ARCH_NOP`.
- This is how CALLRET=2 "handles return to dirty block" without a check on every return.
- Source: [B/src/dynarec/dynablock.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/dynablock.c) (L110–118, L600–605); [B/src/libtools/signals.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/libtools/signals.c) (~L987–1039)

Interaction with flags:
- A CALL/RET with callret is a liveness barrier (`has_callret`): flags and SIMD-cache state are not carried across it.
- `BOX64_DYNAREC_SAFEFLAGS` (default 1) assumes "most of RETs will need flags, most of CALLs will not".
- Sources: [B/src/dynarec/arm64/dynarec_arm64_functions.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/arm64/dynarec_arm64_functions.c) (L1056–1293); [USAGE.md](https://raw.githubusercontent.com/ptitSeb/box64/main/docs/USAGE.md)

Measured effect of CALLRET:
- "10% to 20% increase performance in some cases (usually 32 bits games using WINE or Wow64)", and it "can also decrease speed in some cases". Source: Box64 release notes as relayed by [BoilingSteam, May 2024](https://boilingsteam.com/new-box86-and-box64-releases-for-may-2024/).
- The changelog describes CALLRET as "semi-direct native CALL/RET" with ">10%" speedup, now default on ARM64. Source: [box64 CHANGELOG](https://www.github.com/ptitSeb/box64/blob/main/docs/CHANGELOG.md).

**Box64 jump table** (`custommem.c` / `custommem.h`)
- A 48-bit guest address is split as 16 / 12 / 12 / 10 bits: `JMPTABL_SHIFT3=16`, `SHIFT2=12`, `SHIFT1=12`, `SHIFT0=10`. That is a 4-level radix tree of `uintptr_t` host code pointers.
- Each leaf covers 1024 consecutive guest **byte** addresses. Every byte address has its own 8-byte slot.
- Empty subtrees point at shared default tables whose leaves are all `native_next` (the dispatcher). A lookup therefore never needs a NULL check.
- Subtables are allocated lazily with a CAS (`native_lock_storeifref`).
- Sources: [B/src/include/custommem.h](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/include/custommem.h) (L79–88); [B/src/custommem.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/custommem.c) (`create_jmptbl`, `addJumpTableIfDefault64`, `setJumpTableDefault64`, `getJumpTableAddress64`)

Indirect jump code (`indirect_lookup()`):
- `LSR` checks the top 16 bits. Then come 3× `UBFX` + `LDR [tbl, idx, LSL #3]` (one more level with `JMPTABL_SHIFT4`), then `BR`.
- 32-bit guests use a separate `const_jmptbl32` with one fewer level.
- **Direct** jumps load the pre-computed leaf-slot address (`TABLE64`), do a single `LDR`, then `BR`. Box64 does not patch branches into direct `B` instructions. Every block exit costs one load and an indirect branch.
- Source: [B/src/dynarec/arm64/dynarec_arm64_helper.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/arm64/dynarec_arm64_helper.c) (`indirect_lookup`, `jump_to_next`)
- The source notes that a `BLR` on every block-to-block jump "breaks the return-address-stack prediction", so plain `BR` is used. Same file, `jump_to_next` comment.

Invalidation: `InvalidDynablock` resets the block's jump-table slot to `native_next` (`setJumpTableDefault64`) before freeing anything. Source: [B/src/dynarec/dynablock.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/dynablock.c)

**FEX indirect lookup (`LookupCache.h/.cpp`, JIT `BranchOps.cpp`)**

L1 cache:
- Per-thread and direct-mapped. Each entry is `{uintptr_t HostCode, GuestCode}` (16 B), indexed by `RIP & mask`.
- It starts at `MIN_L1_ENTRIES = 8*1024` (128 KiB) and grows to `MAX_L1_ENTRIES = 1M` (16 MiB).
- With `DynamicL1Cache` (default on), it is resized about once per second from L2/L3 hit-rate heuristics.
- Source: [F/FEXCore/Source/Interface/Core/LookupCache.h](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/LookupCache.h)

L1 probe emitted inline:
1. `ldp L1Pointer, L1Mask` from the state frame.
2. `and tmp, mask, rip, lsl #4` (the mask is pre-shifted).
3. `add`.
4. `ldp host, guest`.
5. `sub` + `cbz` (used "over cmp+br to preserve flags").
6. On a miss, store RIP and branch to `DispatcherLoopTop`.
- Source: [F/FEXCore/Source/Interface/Core/JIT/BranchOps.cpp](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/JIT/BranchOps.cpp) (~L195–215)

L2 cache:
- A page-indexed two-level table: `PagePointer[addr>>12]` points to 4096 `LookupCacheEntry` per 4 KiB guest page, which is **64 KiB per page**.
- It is bump-allocated in a 128 MiB region (`CODE_SIZE`) and cleared entirely when full.
- **`DisableL2Cache` defaults to true** ("Saving memory").
- Sources: [LookupCache.h](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/LookupCache.h); [F/FEXCore/Source/Interface/Config/Config.json.in](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Config/Config.json.in)

L3 cache:
- Shared across threads: `GuestToHostMap` is a `robin_map<uint64_t, BlockEntry>` under a `WritePriorityMutex`.
- A `CodePages` map from page index to block list is used for invalidation.
- Each thread also keeps `CachedCodePages` (page to set of guest addresses it cached) so it can clear its own L1/L2 entries.
- Source: [LookupCache.h](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/LookupCache.h)

**FEX block linking**
- A direct exit emits `b JmpThunk`. The thunk calls a shared "exit linker" with `{HostCode, GuestRIP, CallerOffset}`.
- The linker **backpatches**:
  - When the target is in `B`-immediate range (±128 MiB), the branch becomes `b HostCode` / `bl HostCode`.
  - Otherwise the thunk becomes `ldr tmp, [lit]; br tmp`.
- Link records go into `BlockLinks`, a `pmr::map<{GuestDestination, HostLink*}, DelinkerFunc>`. `GuestToHostMap::Erase` runs every delinker for a destination, so links are undone when the target is invalidated.
- Sources: [F/.../JIT/BranchOps.cpp](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/JIT/BranchOps.cpp) (comment block ~L100–165); [LookupCache.h](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/LookupCache.h)

**FEX call/ret**

The source comment describes the design:
> "to avoid needing to lookup in the cache for returns and any indirect branch prediction penalty, a shadow stack of <GuestReturnRIP, HostReturnPC> pairs is maintained, acting as a first level cache for any return operations. As the guest may not balance calls and returns exactly, an exception handler is expected … to reset the shadow stack to the middle of its valid bounds on overflow/underflow. This shadow stack is also cleared on block invalidation operations or codebuffer switches".
- Source: [F/.../JIT/BranchOps.cpp](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/JIT/BranchOps.cpp)

Registers and emitted code:
- The stack register is `REG_CALLRET_SP` = x25 (x17 in the arm64ec mapping). It is a dedicated stack, separate from the host `sp`.
- CALL: `adr tmp1, ret_label; stp RetRIP, tmp1, [x25, #-16]!; bl target`. When the return block is not known, it pushes a zero pair instead.
- RET: `ldp tmp1, tmp2, [x25], #16; sub tmp1, tmp1, rip; cbz → ret tmp2`. Otherwise it does the L1 probe and ends in `ret tmp2` (so it is still a `RET`).
- Sources: [F/FEXCore/Source/Interface/Core/ArchHelpers/Arm64Emitter.h](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/ArchHelpers/Arm64Emitter.h) (L48, L68); [BranchOps.cpp](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/JIT/BranchOps.cpp)

The return site of a CALL inside a multiblock is a real label in the same compiled unit (`CallReturnTargets` in JIT.cpp). The frontend resolves it through `JumpTargets.find(NextRIP)` (`OpcodeDispatcher.cpp` ~L496–522). Sources: [F/.../JIT/JIT.cpp](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/JIT/JIT.cpp) (~L940–985); [F/.../OpcodeDispatcher.cpp](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/OpcodeDispatcher.cpp)

**QEMU TCG (user mode)**

`goto_tb` chaining:
- `tb_add_jump(tb, n, tb_next)` takes `tb_next->jmp_lock`, claims `tb->jmp_dest[n]` with a `cmpxchg` from NULL, and patches the host jump with `tb_set_jmp_target()`. That writes the RW alias when split-W^X is on (`tcg_splitwx_diff`).
- It then links `tb` onto `tb_next->jmp_list_head` for later unlinking.
- Chaining is refused when the destination is `CF_INVALID`, the slot is already set, `last_tb` is NULL (after interrupts or exit requests), or the TB spans two pages (system mode).
- Source: [qemu accel/tcg/cpu-exec.c](https://raw.githubusercontent.com/qemu/qemu/master/accel/tcg/cpu-exec.c)

`lookup_and_goto_ptr` (`HELPER(lookup_tb_ptr)`):
- It is a C helper call from the TB epilogue. It calls `tb_lookup()` and returns `tb->tc.ptr` on a hit, or `tcg_code_gen_epilogue` on a miss (back to the main loop).
- `tb_lookup` checks the per-CPU `tb_jmp_cache` (pc, cs_base, flags, cflags must all match) and falls back to the global QHT keyed by a hash of physical PC, flags and cflags.
- Source: [cpu-exec.c](https://raw.githubusercontent.com/qemu/qemu/master/accel/tcg/cpu-exec.c)

`tb_jmp_cache` sizing:
- `TB_JMP_CACHE_BITS 12` gives 4096 entries.
- In user mode the hash is `(pc ^ (pc >> 12)) & 4095`. The system-mode variant mixes page bits.
- Sources: [qemu accel/tcg/tb-jmp-cache.h](https://raw.githubusercontent.com/qemu/qemu/master/accel/tcg/tb-jmp-cache.h); [qemu accel/tcg/tb-hash.h](https://raw.githubusercontent.com/qemu/qemu/master/accel/tcg/tb-hash.h)

**Rosetta 2**
- CALL/RET become `BL`/`RET` so the RAS predicts returns. A separate stack of expected (x86 return address, translated target) pairs is validated on return. Dolphin uses the same technique. Source: [dougallj, "Why is Rosetta 2 fast?"](https://dougallj.wordpress.com/2022/11/09/why-is-rosetta-2-fast/)
- Indirect branches use an x86→ARM lookup table: a "two-level binary search" over function starts and unreferenced block starts. Results are cached in a hash map, and misses (e.g. switch tables) can fall back to the JIT. Not every x86 instruction is a valid entry point, which keeps the tables small. Source: [dougallj](https://dougallj.wordpress.com/2022/11/09/why-is-rosetta-2-fast/)
- In AOT code, unresolved calls put the x86 target in x22 and call `resolve_x64_addr`, which searches a red-black tree from x86 to AOT addresses and translates on a miss, then `br x22`. Resolved call targets are written into `__stubs_sh` so later calls bypass the runtime. Source: [FFRI Project Champollion part 1](https://ffri.github.io/ProjectChampollion/part1)

### Inferences
- *Inference.* All three open designs make the RET fast path about 4 instructions: `ldp; sub; cbnz; ret`. They differ only in how they recover from a stale stack:
  - Box64 patches landing pads to UDF.
  - FEX clears the stack on invalidation and resets it on overflow or underflow through a fault handler.
  - Box64/Linux resets `sp` on mismatch.

  vmia's current RET presumably pays its page-map `ldr` lookup plus an unpredicted `BR` on every return. A shadow (guest RIP, host PC) stack with `BL`/`RET` is likely the single largest win for call-heavy code.
- *Inference.* The vmia per-page `uint32_t` offset map is structurally close to FEX's L2: one entry per guest byte offset in a page. FEX uses 16-byte entries (64 KiB per 4 KiB page) and still disables L2 by default for memory reasons.

  vmia uses 4-byte entries, and 4096 entries per 16 KiB page implies 16 KiB per page. If the entries are per 4-byte granule rather than per byte, unaligned x86 targets need a fallback. This should be verified in vmia.

  Box64 instead uses a global radix tree with 8-byte per-byte slots and a default sentinel. Its key trick is that **unmapped entries point to the dispatcher**, so lookups have no branch.
- *Inference.* Neither Box64 nor QEMU (through the helper) has a single-load indirect path. FEX's L1 (`and`+`add`+`ldp`+compare) is the cheapest of the three. A small per-thread direct-mapped {guest, host} cache placed in front of vmia's page map may reduce cache misses on the 16 KiB-per-page maps.

### Gaps
- No primary Box64 or FEX benchmark isolating the speedup from the return stack or lookup structure, beyond Box64's "10–20% in some cases".
- FEX's `CALLRET_STACK_SIZE` value and the exact overflow/underflow handler were not read. The constant is in `InternalThreadState`, which was outside the sparse checkout.
- I could not confirm how Rosetta handles return-stack overflow.

---

## 2. x86 flags

### Takeaway
All of these translators combine **liveness analysis** with **mapping x86 flags onto native NZCV** wherever possible. PF and AF are kept lazily as raw values. Apple adds non-standard hardware for PF/AF plus FlagM/FlagM2 and a CFINV-based inverted-carry convention, and that removes most of the remaining cost. Box64 extends liveness **across block boundaries** by peeking up to 16 instructions into the successor.

### Cited Findings

**Box64**

Options:
- `BOX64_DYNAREC_DF` (deferred flags, default 1).
- `BOX64_DYNAREC_NATIVEFLAGS` (use native NZCV "when possible", default 1).
- `BOX64_DYNAREC_NOHOSTEXT` can disable `flagm`, `flagm2` or `afp` individually, which implies all three are used when present.
- Source: [box64 USAGE.md](https://raw.githubusercontent.com/ptitSeb/box64/main/docs/USAGE.md)

Intra-block liveness (`updateNeed()` in `dynarec_native.c`):
- It is a backward recursive pass over the predecessors inside a block.
- It computes `need_before`, `need_after` and `gen_flags` per instruction, so only the needed flags are generated.
- `X_PEND` means "keep deferred: store the operands and the op, compute later".
- Source: [B/src/dynarec/dynarec_native.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/dynarec_native.c) (L307–348)

Inter-block flags (`interblock_flags_needed()`):
- It decodes up to `PEEK_FLAGS_INSTS = 16` instructions at the successor address with `native_pass0`.
- If an instruction there sets all flags (`SF_SET`) before any use, jump or callret, the current block does not need to materialize flags at its exit.
- The peek is only done on pages that are read+exec, not writable, not hot, and not NEVERCLEAN.
- Source: [B/src/dynarec/dynarec_native.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/dynarec_native.c) (L430–515)

Native-flag tracking: per-instruction fields `set_nat_flags`, `use_nat_flags`, `nat_flags_in` and `need_nat_flags`. Source: [B/src/dynarec/arm64/dynarec_arm64_functions.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/arm64/dynarec_arm64_functions.c) (~L800–816)

**FEX**
- Liveness is an IR pass (`RedundantFlagCalculationElimination.cpp`) that tracks read/write sets over the flags N, Z, C, V, P and A. Source: [F/FEXCore/Source/Interface/IR/Passes/RedundantFlagCalculationElimination.cpp](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/IR/Passes/RedundantFlagCalculationElimination.cpp)
- PF and AF are lazy. PF is stored as the raw result byte and evaluated only when read: "Most blocks do not read parity, so PF optimization is gated on this flag", and "Evaluate parity on the deferred raw value". PF and CF are "stored inverted". Source: [F/FEXCore/Source/Interface/Core/OpcodeDispatcher/Flags.cpp](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/OpcodeDispatcher/Flags.cpp)
- The JIT uses FlagM (`rmif`, `setf8`, `cfinv`) and FlagM2 (`axflag`) when the host supports them (`SupportsFlagM` / `SupportsFlagM2`). Branches can consume NZCV directly (`CondJump` with `FromNZCV`). Sources: [F/.../JIT/ALUOps.cpp](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/JIT/ALUOps.cpp) (L289–326, L651); [BranchOps.cpp](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/JIT/BranchOps.cpp)
- FEX 2306 cut EFLAG unpacking "from four instructions per bit to two" ("82% of its original size in some cases"). Source: [FEX 2306](https://fex-emu.com/FEX-2306/)

**Rosetta 2** (all from [dougallj](https://dougallj.wordpress.com/2022/11/09/why-is-rosetta-2-fast/))
- Flags not used on any path are skipped, so most flag-setting x86 instructions become non-flag-setting ARM instructions.
- Rosetta uses ARM's **inverted carry** convention (it matches x86 borrow for subtraction) and emits `CFINV` after ADDs where needed.
- FlagM: `RMIF` and `SETF8`/`SETF16` handle narrow-width flags. Variable shifts still need a branch when flags escape.
- FlagM2: `AXFLAG`/`XAFLAG` convert FP compare flags to and from an x86-compatible layout.
- **Apple-proprietary PF/AF:** when enabled, `ADDS`/`SUBS`/`CMP` also store PF and AF in NZCV bits 26 and 27. A manual sequence is "5x as many instructions" for one subtraction. The extension cannot be enabled in Linux VMs, so Rosetta-for-Linux computes PF manually.
- FP: the M1 predates FEAT_AFP (v8.7), so Apple uses a non-standard mode to match x86 NaN and tininess behaviour.

**ExaGear vs Rosetta:** Huawei's authors attribute some Rosetta 2 wins to its use of "Arm v8.4, v8.5, v8.7" extensions, which ExaGear does not use. Source: [Huawei on Habr, 2021](https://habr.com/en/companies/huawei/articles/577208/)

### Inferences
- *Inference.* For vmia, flag elimination that crosses block boundaries matters more with 16 KiB page-granular translation, because page and block exits are frequent. Box64's bounded 16-instruction successor peek is cheap and safe (read-only, non-hot pages only), and it is a good template.
- *Inference.* On Apple Silicon under macOS, Rosetta's PF/AF NZCV extension is not documented for third-party use. Assume only FlagM, FlagM2 and possibly AFP (M2 and later) are available, and keep PF lazy as a raw byte, as FEX does.

### Gaps
- I found no public, documented way for a non-Rosetta process to enable Apple's PF/AF flag extension.
- I found no measurement of Box64's inter-block peek or the speedup from FEX's flag pass.

---

## 3. Memory ordering (TSO on non-TSO ARM)

### Takeaway
- **Rosetta** gets x86 TSO for free from Apple's hardware TSO mode.
- **FEX** emulates TSO by default with `LDAPR`/`LDAPUR` (LRCPC/LRCPC2) or `LDAR`, plus `STLR`/`STLUR`. It exempts RSP-based accesses and leaves vector and memcpy accesses non-TSO by default. It switches emulation off entirely when the kernel reports hardware TSO.
- **Box64** defaults to **no** TSO (`STRONGMEM=0`). It uses heuristic barrier placement per "SEQ" of stores, auto-enables TSO for detected oneTBB code, and honours Windows PE "volatile metadata".
- **QEMU** inserts `mb` barriers by comparing guest and host memory-order masks.
- **Prism** exposes "Fast / Strict / Very strict / single-core" barrier tiers and honours volatile metadata.

### Cited Findings

**Box64**

Option levels for `BOX64_DYNAREC_STRONGMEM` (default 0):
- 1: barriers on writes.
- 2: also on SIMD.
- 3: "more memory barriers on a regular basis".
- 4: "Mimic x86 TSO similarly to QEMU's approach".

Related options:
- `BOX64_DYNAREC_TBB=1` (default) detects oneTBB and applies strongmem=4 to its scheduler code range.
- `BOX64_DYNAREC_ALIGNED_ATOMICS` trades SIGBUS on unaligned LOCK ops for smaller code.
- Source: [USAGE.md](https://raw.githubusercontent.com/ptitSeb/box64/main/docs/USAGE.md)

The heuristic, from the header comment in `dynarec_helper.h`:
- A **SEQ** is a run of guest stores ending at a JMP, RET or CALL.
- Barriers go at the end of a SEQ (a1/a2), at its start (b1/b2), "right before the last guest memory store in a SEQ" (c1/c2), and "after every third guest memory store" (d, level 3 only).
- `SMEND()` back-scans to mark the `last_write`.
- Source: [B/src/dynarec/dynarec_helper.h](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/dynarec_helper.h) (L9–100)

`volatile_fences.h` registers guest **ranges** with a strongmem override and **points** that need an explicit fence:
- `VOLATILE_RANGE_METADATA` means "Windows PE volatile metadata: no generic strongmem".
- `VOLATILE_RANGE_TSO` means "ranges that need full x86 TSO emulation".
- Source: [B/src/include/volatile_fences.h](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/include/volatile_fences.h)

**FEX**

Defaults:
- `TSOEnabled` defaults to true ("Highly likely to break any multithreaded application if disabled").
- `VectorTSOEnabled` and `MemcpySetTSOEnabled` default to false.
- `HalfBarrierTSOEnabled` defaults to true: unaligned loads and stores are "backpatched to half-barrier atomics".
- `StrictInProcessSplitLocks` defaults to false.
- `KernelUnalignedAtomicBackpatching` defaults to true.
- Source: [F/FEXCore/Source/Interface/Config/Config.json.in](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Config/Config.json.in)

Lowering in `JIT/MemoryOps.cpp`:
- TSO loads become `ldapr*`/`ldapur*` (LRCPC/LRCPC2), else `ldar*`.
- TSO stores become `stlr*`/`stlur*`.
- `dmb ishld` / `dmb ish` are used for fallback and vector paths.
- Source: [F/.../JIT/MemoryOps.cpp](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/JIT/MemoryOps.cpp) (L790–850, L1396–1477, L1813–1843)

Stack exemption: `IsNonTSOReg()` returns true for default accesses based on `REG_RSP`, so stack accesses skip TSO. Source: [F/.../OpcodeDispatcher.h](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/OpcodeDispatcher.h) (L1671)

Hardware TSO: in `UpdateAtomicTSOEmulationConfig()`, if `SupportsHardwareTSO`, all atomic TSO emulation is turned off. This is used on Asahi Linux, where the kernel can set Apple's TSO bit. Sources: [F/FEXCore/Source/Interface/Context/Context.h](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Context/Context.h) (L455–490); [FEX 2306](https://fex-emu.com/FEX-2306/)

Cost (FEX's own words):
- "Emulating the x86 memory model is the number one thing that slows down FEX emulation today." It "absolutely demolishes performance".
- ARM Cortex's LRCPC is "barely any faster than atomics".
- Source: [FEX 2306](https://fex-emu.com/FEX-2306/)

Other FEX data points:
- Vector TSO has a "HUGE performance impact even on latest generation hardware" (FEX 2404).
- With TSO off for memcpy/memset, REP MOVS/STOS went from "around 2~3GB/s … to 88GB/s" (FEX 2404).
- FEX 2510 lets users mark code regions safe to run without TSO.
- Sources: [FEX 2404](https://fex-emu.com/FEX-2404/); [Phoronix](https://Phoronix.com/news/FEX-Emulator-2404); [FEX 2510](https://fex-emu.com/FEX-2510/), as summarized by search results.
- Worst-case write-combined GPU memory bandwidth was "more than 800× slower". Split-lock atomics can be "hundreds or thousands of times slower". Source: [Hackaday 2026-09-19](https://hackaday.com/2026/09/19/emulating-memory-access-how-hard-can-it-be/), summarizing [FEX "Scourge of emulation"](https://fex-emu.com/Scourge-of-emulation/)

**QEMU TCG**
- `tcg_gen_req_mo(type)` masks the type with `guest_mo & ~TCG_TARGET_DEFAULT_MO` and emits `tcg_gen_mb(type | TCG_BAR_SC)` when anything remains.
- Loads request `TCG_MO_LD_LD | TCG_MO_ST_LD`. Stores request `TCG_MO_LD_ST | TCG_MO_ST_ST`.
- x86's `guest_default_memory_order = TCG_MO_ALL & ~TCG_MO_ST_LD`, i.e. TSO.
- On AArch64 hosts this produces a DMB next to essentially every guest memory access. This is the "QEMU approach" that Box64 STRONGMEM=4 mimics.
- Sources: [qemu tcg/tcg-op-ldst.c](https://raw.githubusercontent.com/qemu/qemu/master/tcg/tcg-op-ldst.c) (L117–122, L258, L302); [qemu target/i386/tcg/tcg-cpu.c](https://raw.githubusercontent.com/qemu/qemu/master/target/i386/tcg/tcg-cpu.c) (L168)

**Rosetta 2:** the M1 "has a non-standard hardware TSO mode" that gives ordinary loads and stores x86 ordering. Source: [dougallj](https://dougallj.wordpress.com/2022/11/09/why-is-rosetta-2-fast/)

**Prism:**
- Multi-core settings are "Fast" (default), "Strict multi-core operation", "Very strict" and "Force single-core". They "change how Prism uses memory barriers"; strict modes "increase the number of barriers". Single-core "removes all barriers".
- "Additional lightweight emulation protections" makes Prism *ignore* volatile metadata in a binary. By default Prism uses `/volatileMetadata` to place barriers.
- Source: [Microsoft Learn, Adjust Emulation Settings on Arm](https://learn.microsoft.com/en-us/windows/arm/apps-on-arm-program-compat-troubleshooter)

### Inferences
- *Inference.* On macOS, Rosetta's TSO mode is per-thread hardware state that the OS enables for Rosetta processes. No documented public API is cited here for a third-party process to enable it, so vmia on macOS likely cannot use it outside a Virtualization.framework Linux VM with Rosetta.
- *Inference.* On Windows ARM64, vmia can copy Prism and Box64 by parsing PE volatile metadata (`IMAGE_LOAD_CONFIG` volatile ranges) to decide where barriers are needed. Box64's `volatile_fences` is a concrete open implementation of this.
- *Inference.* FEX's RSP-relative exemption, plus no TSO for SIMD and REP MOVS, are the cheapest wins if vmia emulates TSO at all.

### Gaps
- I found no published FEX numbers for overall TSO overhead on LRCPC2 hardware, only qualitative statements and the memcpy figure.
- I found no Box64 strongmem cost numbers.
- Prism's "Snapdragon X-only" hardware features are not publicly specified. They may relate to memory ordering, but that is unconfirmed.

---

## 4. AOT plus JIT (Rosetta 2, Prism, and analogues)

### Takeaway
Rosetta 2 translates the **entire text segment ahead of time** into a Mach-O arm64 `.aot` file and uses the JIT only for runtime-generated code or lookup misses. Prism caches translated blocks per module on disk and shares them across apps. Box64 now also has an on-disk "DynaCache", and FEX has a disk cache source file.

### Cited Findings

**Rosetta AOT**
- `oahd` checks for an AOT file and otherwise runs `oahd-helper`, which writes `*.aot.in_progress` and renames it when complete.
- Files live in SIP-protected `/var/db/oah`. Folder names are a SHA-256 of the file's contents and path.
- The AOT file is a Mach-O arm64 file whose `__TEXT` is executable. It holds no copy of the x86 constant data and references the x86 image mapped just before it.
- Register mapping: RAX..RBX → x0..x3, RSP/RBP/RSI/RDI → x4..x7, R8–R15 → x8–x15, XMM0–15 → q0–q15.
- The `runtime` is not a dylib, unlike `xtajit.dll`. It does address resolution, JIT translation, and loading of AOT files.
- Sources: [FFRI Project Champollion part 1](https://ffri.github.io/ProjectChampollion/part1); [Nakagawa, Black Hat Asia 2023 "Dirty Bin Cache"](https://i.blackhat.com/Asia-23/AS-23-Koh-Dirty-Bin-Cache-A-New-Code-Injection-Poisoning-Binary-Translation-Cache.pdf)
- Apple's security guide says the Rosetta service hands out **read-only file descriptors** to individual translation artifacts. Source: [Apple Platform Security](https://support.apple.com/guide/security/secebb113be1/web), via search summary.

**Rosetta translation quality** ([dougallj](https://dougallj.wordpress.com/2022/11/09/why-is-rosetta-2-fast/)):
- It is mostly one-to-one per instruction, and state is "canonical between each instruction", which keeps exceptions and debugging simple.
- RIP-relative addressing uses `ADRP+ADD`.
- The runtime sits right after the translated code so it can be called directly.
- Push/pop prologues are fused into `stp` with writeback.
- Code expansion is about 1.64× (sqlite3: 1.05 MB x86 → 1.72 MB ARM).

**Prism / xtajit:**
- It JITs "blocks of x86 instructions" and "a service caches these translated blocks … the caches are produced for each module so that other apps can make use of them on first launch". Source: [Microsoft Learn, How emulation works on Arm](https://learn.microsoft.com/en-us/windows/arm/apps-on-arm-x86-emulation)
- CHPE (x86) and Arm64X/ARM64EC (x64) system binaries contain native code, so OS code runs natively inside emulated processes. Sources: same page; [troubleshooter](https://learn.microsoft.com/en-us/windows/arm/apps-on-arm-program-compat-troubleshooter)
- Disabling the application cache "requires the emulator to recompile all app code at runtime". Source: [troubleshooter](https://learn.microsoft.com/en-us/windows/arm/apps-on-arm-program-compat-troubleshooter)
- The cache is the XTA cache that Nakagawa attacked in "Jack-in-the-Cache". Source: [Black Hat EU 2020](https://i.blackhat.com/eu-20/Wednesday/eu-20-Nakagawa-Jack-In-The-Cache-A-New-Code-Injection-Technique-Through-Modifying-X86-To-Arm-Translation-Cache.pdf)

**Box64 DynaCache**
- `BOX64_DYNACACHE=1` (default) writes cached dynarec code to the home folder, bounded by `BOX64_DYNACACHE_LIMIT`. Source: [USAGE.md](https://raw.githubusercontent.com/ptitSeb/box64/main/docs/USAGE.md)
- Cache files are keyed on the file name, the dynarec-settings bitmask and a hash (`dynacache.c` ~L227). They are validated by `X31_hash_code` (~L277). Relocations live in `dynacache_reloc.c`. Source: [B/src/tools/dynacache.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/tools/dynacache.c)

### Inferences
- *Inference.* vmia already has an AOT engine with a disk cache, per the parent task list. Rosetta's lesson is that AOT should cover **every reachable instruction start it can prove**, with a compact entry-point table (binary search plus a hash-map cache) rather than a dense per-byte map. Entries are only needed for indirect-target candidates such as function starts and unreferenced blocks.
- *Inference.* Keying the cache by (content hash, path, translator settings), as Rosetta and Box64 both do, and writing atomically (`in_progress` then rename) are directly reusable patterns.

### Gaps
- Rosetta's JIT cache sizing and SMC policy are not documented in the sources read. dougallj explicitly does not cover SMC.
- The Prism disk-cache format and location were not confirmed from primary Microsoft docs.

---

## 5. Self-modifying code and multithreading

### Takeaway
- **Box64** write-protects host pages holding translated code. It tracks "hot pages" (code and data mixed), switches them to per-block hash checks (`NEVERCLEAN`), and uses a fast hash for re-validation.
- **FEX** defaults to page-tracking invalidation (`mtrack`), offers "full" validate-before-every-run, and keeps a shared L3 map with per-thread L1/L2 caches.
- **QEMU** user mode write-protects pages containing TBs and invalidates on fault (`page_unprotect`).
- **Prism** has a "Strict self-modifying code support" switch and an "RWX page performance optimization".

### Cited Findings

**Box64**

Protection functions:
- `protectDB()` clears `PROT_WRITE` on host pages with code and marks them `PROT_DYNAREC`. Read-only pages get `PROT_DYNAREC_R`.
- `unprotectDB()` restores write access and marks blocks dirty.
- `neverprotectDB()` sets `PROT_NEVERCLEAN`, meaning the page is never write-protected.
- `cleanDBFromAddressRange(..., destroy)` either marks blocks dirty (0), frees them (1), or marks them for CRC check (2).
- On 16 KiB-page hosts there is a separate guest 4 KiB-page tracker (`memprot_guest`).
- Source: [B/src/custommem.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/custommem.c)

Hot pages:
- `N_HOTPAGE 32` slots, each holding page address and counter. The counters `HOTPAGE_MARK 64`, `HOTPAGE_DIRTY 128` and `HOTPAGE_DIRTY2 16` depend on `BOX64_DYNAREC_DIRTY`.
- With `DIRTY=2`, a re-hot page becomes NEVERCLEAN: "not write protected but blocks built from that page will always be tested". Blocks then have `always_test`, and the entry stub (`jmpnext`) hashes the x86 bytes before running.
- Sources: [custommem.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/custommem.c); [USAGE.md](https://raw.githubusercontent.com/ptitSeb/box64/main/docs/USAGE.md); [B/src/dynarec/dynablock.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/dynablock.c) (`X31_hash_code` → `normal_fast_hash`, L49–95; validation ~L572–610)

Other options:
- `BOX64_DYNAREC_NOHOTPAGE` (default 0) controls hot-page detection.
- `BOX64_DYNAREC_BIGBLOCK=0` is described as suitable for "programs using lots of threads and JIT, like Unity".
- `BOX64_DYNAREC_WAIT=0` uses the interpreter instead of waiting for another thread's block build.
- Source: [USAGE.md](https://raw.githubusercontent.com/ptitSeb/box64/main/docs/USAGE.md)

Multithreading: the code cache and jump table are **process-shared**. Jump-table slot updates are atomic (`native_lock_storeifref`, `native_lock_store_dd`). Invalidation claims a block with `native_lock_xchg_b(&db->gone,1)` and resets its jump slot before freeing it. Sources: [custommem.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/custommem.c); [dynablock.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/dynablock.c)

**FEX**
- `SMCChecks` options: `none`, `mtrack` ("Page tracking based invalidation (default)"), and `full` ("Validate code before every run (slow)", the `ValidateCode` IR op).
- `MonoHacks` (default on) "permits a hook-based SMC approach and smaller JIT blocks when mono is detected".
- Sources: [Config.json.in](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Config/Config.json.in); [BranchOps.cpp `DEF_OP(ValidateCode)`](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/JIT/BranchOps.cpp)
- Sharing model: the shared `GuestToHostMap` (L3, robin_map plus page index, `WritePriorityMutex`) and per-thread L1/L2. `InvalidateRange` unlinks all blocks on the affected pages through `BlockLinks` delinkers, and each thread's `InvalidateCacheRange` clears its own cached entries. The call-ret shadow stack is cleared on invalidation. Sources: [LookupCache.h](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/LookupCache.h); [BranchOps.cpp](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/JIT/BranchOps.cpp)
- `SharedCodeBufferManager` exists in the source tree as the shared code-buffer layer. Source: [FEX SourceOutline.md](https://raw.githubusercontent.com/FEX-Emu/FEX/main/docs/SourceOutline.md)

**QEMU user mode:** pages holding TBs are write-protected, a write fault calls `page_unprotect()`, which invalidates TBs on that page and restores write (`PAGE_WRITE_ORG` tracks the original permission). `tb_invalidate_phys_range` is used for explicit invalidation. Sources: [qemu accel/tcg/user-exec.c](https://raw.githubusercontent.com/qemu/qemu/master/accel/tcg/user-exec.c) (~L125–137, L477–544); [translate-all.c](https://raw.githubusercontent.com/qemu/qemu/master/accel/tcg/translate-all.c)

**Prism:** "Strict self-modifying code support … significantly reduces performance of self-modifying code"; "The most common self-modifying code scenarios are covered by the default emulator behavior". There is a separate "Disable RWX page performance optimization". Source: [troubleshooter](https://learn.microsoft.com/en-us/windows/arm/apps-on-arm-program-compat-troubleshooter)

### Inferences
- *Inference.* vmia's 16 KiB page snapshot/hash matches the Apple and Windows ARM64 host page size, but x86 guests write data at 4 KiB granularity. Box64 tracks guest 4 KiB pages separately on 16 KiB hosts to avoid false invalidations, and vmia may benefit from the same.
- *Inference.* Box64's three-state model maps well to vmia:
  - write-protected and trusted: no check;
  - hot: hash on entry;
  - NEVERCLEAN: always hash, never protect.

  Combined with UDF-patching of return landing pads, this avoids checks on hot paths while keeping RET-into-invalidated-code safe.

### Gaps
- No measured SMC overhead numbers for any system.
- FEX's mtrack fault-handler path was not read in this pass.

---

## 6. Block granularity

### Takeaway
- **FEX** compiles **multiblocks** (whole regions following direct branches, `MaxInst` default 5000) with SSA register allocation that keeps guest registers in static host registers across the region.
- **Box64** builds "big blocks" that continue past forward jumps (`FORWARD`, default 128 bytes) and overlapping blocks (`BIGBLOCK` 2/3), with flag and SIMD-cache liveness inside the block.
- **QEMU** keeps small TBs and chains them.
- **Rosetta** translates whole images with fixed register mapping, so "blocks" barely matter for register state.

### Cited Findings
- FEX `Multiblock` (default true) "Controls multiblock code compilation. Can cause long JIT compilation times and stutter". `MaxInst` defaults to 5000. Source: [Config.json.in](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Config/Config.json.in)
- The FEX frontend handles "frontend multiblock logic" in `Frontend.cpp`. Source: [SourceOutline.md](https://raw.githubusercontent.com/FEX-Emu/FEX/main/docs/SourceOutline.md)
- The FEX register allocator (`RegisterAllocationPass.cpp`) uses "SRA" (static register allocation). Guest registers have fixed host homes, and the pass records "preferred registers for SRA" to avoid moves. Sources: [F/.../RegisterAllocationPass.cpp](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/IR/Passes/RegisterAllocationPass.cpp) (~L169–227, L576–591); register constants in [Arm64Emitter.h](https://github.com/FEX-Emu/FEX/blob/18f5d523395020de468d61bccfbf7e790b8c416f/FEXCore/Source/Interface/Core/ArchHelpers/Arm64Emitter.h)

Box64 `BOX64_DYNAREC_BIGBLOCK` (default 2):
- 0: small blocks.
- 1: "as big as possible".
- 2: "do not stop when block overlaps, but only for blocks in elf memory".
- 3: the same for all memory ("useful for Wine programs").
- `BOX64_DYNAREC_FORWARD` (default 128) is the maximum forward gap to keep extending a block.
- Source: [USAGE.md](https://raw.githubusercontent.com/ptitSeb/box64/main/docs/USAGE.md)
- When CALLRET and BIGBLOCK > 1 are both on, a `CALL Ed` does not end the block. The code after the call is compiled into the same block, and the return lands mid-block on the callret pad (`dynarec_arm64_00.c` ~L4649). Source: [B/src/dynarec/arm64/dynarec_arm64_00.c](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/arm64/dynarec_arm64_00.c)
- Box64 maps x86 GPRs to fixed ARM registers (`xRAX = x10`, …, `xFlags = x7`, `xRIP = x27`). Source: [arm64_mapping.h](https://github.com/ptitSeb/box64/blob/76a690cf67ccdfd45900751873d972954001b12c/src/dynarec/arm64/arm64_mapping.h)
- Release notes say BIGBLOCK 2/3 combined with CALLRET "can gives some good speed boosts". Source: [box64 releases via search](https://www.github.com/ptitSeb/box64/releases)
- Rosetta fixes x86 GPRs and XMMs to host registers (table in §4). Source: [Champollion part 1](https://ffri.github.io/ProjectChampollion/part1)

### Inferences
- *Inference.* vmia's per-16 KiB-page translation unit resembles a bounded multiblock. The key is to make CALL fall-through return sites into **intra-unit entry points**, as FEX's `CallReturnTargets` and Box64's callret pads do, so returns stay inside the page's code without a lookup.
- *Inference.* A page-sized unit is larger than FEX's typical multiblock. Compile latency (FEX warns about "stutter") and invalidation granularity (one write invalidates the whole 16 KiB unit) are the trade-offs to measure.

### Gaps
- I found no measurements of multiblock or bigblock speedup.

---

## 7. Published performance numbers

### Takeaway
- Rosetta 2 reaches about 78–79% of native on Geekbench, and about 50–80% on SPEC by workload.
- Huawei claims ExaGear beats Rosetta 2 on M1-class comparisons (82.4% vs 76.9% Geekbench).
- The pre-Prism Microsoft translator was much slower (55.6%).
- FEX and Box64 publish mostly micro-results and qualitative claims.

### Cited Findings

Rosetta 2 on M1:
- Geekbench 5 under Rosetta scored 1313 single-core and 5888 multi-core, against native 1687 and 7433, about 78–79%. Source: [MacRumors 2020-11-15](https://www.macrumors.com/2020/11/15/m1-chip-emulating-x86-benchmark/)
- AnandTech SPEC: 502.gcc_r reached only 49.87% of native, and FP2017 "averaging in the 70-80%". Source: [AnandTech Mac mini M1 review p.6](https://www.anandtech.com/show/16252/mac-mini-apple-m1-tested/6)

Huawei "translation efficiency" study (2021; single-threaded, clang 11 -O3 -flto; ExaGear ran in a Linux VM on M1 and in WSL on a MateBook E). Source: [Habr](https://habr.com/en/companies/huawei/articles/577208/)

| Benchmark | Rosetta 2 / MS BT | ExaGear |
|---|---|---|
| Geekbench 5.4.1 GeoMean (M1) | Rosetta 2: 76.9% | 82.4% |
| SPEC2006 INT | Rosetta 2: 81.7% | 90.8% |
| SPEC2006 FP | Rosetta 2: 85.2% | 86.7% |
| SPEC2017 INT | Rosetta 2: 82.7% | 91.6% |
| SPEC2017 FP | Rosetta 2: 77.7% | 86.1% |
| Geekbench (MateBook E) | MS BT: 55.6% | 70.9% |
| SPEC2017 INT (MateBook E) | MS BT: 65.4% | 81.9% |
| SPEC2017 FP (MateBook E) | MS BT: 59.0% | 74.3% |

- Notes on that study: ExaGear exceeded native on 456.hmmer (115.5%) and 541.leela_r (102.9%). These are vendor numbers.

Prism:
- Microsoft's ">2x" claim was relative to last-gen Surface hardware. Ars Technica reported 10–20% gains on non-Copilot+ PCs. Source: search summary of [Windows Central](https://www.windowscentral.com/software-apps/windows-11/windows-11s-next-update-will-boost-emulated-apps-even-if-you-dont-have-a-copilot-pc) and [Android Authority](https://www.androidauthority.com/windows-prism-arm-emulator-3455590). These are secondary sources.
- Microsoft claims parity with Rosetta. Source: [Yahoo/TechRadar summary](https://tech.yahoo.com/computing/articles/microsoft-reckons-prism-x86-emulation-110754993.html). This is unverified.

Box64:
- CALLRET gives +10–20% "in some cases". Source: [BoilingSteam](https://boilingsteam.com/new-box86-and-box64-releases-for-may-2024/)

FEX:
- memcpy throughput rose from 2–3 GB/s to 88 GB/s with TSO off for REP MOVS. Source: [Phoronix](https://Phoronix.com/news/FEX-Emulator-2404)
- An unverified reader comment claims a "10-20% performance penalty". Source: [Hackaday comments](https://hackaday.com/2026/09/19/emulating-memory-access-how-hard-can-it-be/)

Rosetta code-size expansion is 1.64×. Source: [dougallj](https://dougallj.wordpress.com/2022/11/09/why-is-rosetta-2-fast/)

### Inferences
- *Inference.* The Rosetta-vs-ExaGear gap suggests that **hardware TSO plus flag extensions are not the whole story**. ExaGear did not use Apple's TSO inside a Linux VM, though it may have run with relaxed ordering. Profile-guided code optimization (ExaGear mentions profiling) can matter as much on single-threaded SPEC.

### Gaps
- I found no rigorous, independent Box64 vs FEX vs native benchmark suite with methodology.
- The LSU paper on Rosetta 2 (FSIDI 2023, cct.lsu.edu) could not be parsed (compressed PDF), so its numbers are not included.
- I found no independent Prism SPEC numbers.
- Huawei ExaGear's internal mechanisms are not described publicly in any source I found. Its EULA reportedly restricts it to Kunpeng hardware. Source: [threedots.ovh](https://threedots.ovh/blog/2021/01/huawei-exagear-x86_64-apps-on-arm64/)
