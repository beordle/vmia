# Performance techniques in same-ISA x86/x86-64 dynamic binary translators (VMware BT, DynamoRIO, Pin, HDTrans, Strata, Valgrind), with lessons for the vmia shadow engine

Primary sources I read in full text for these notes:
- Adams & Agesen, ASPLOS 2006: [PDF mirror (MIT 6.1810)](https://pdos.csail.mit.edu/6.1810/2019/readings/adams06vmware.pdf), DOI 10.1145/1168857.1168860.
- Agesen, Mattson, Rugina, "Software Techniques for Avoiding Hardware Virtualization Exits", USENIX ATC 2012: [PDF](https://www.usenix.org/system/files/conference/atc12/atc12-final158.pdf).
- Bruening, "Efficient, Transparent, and Comprehensive Runtime Code Manipulation", MIT PhD thesis, 2004: [PDF](https://www.burningcutlery.com/derek/docs/phd.pdf).
- Luk et al., "Pin: Building Customized Program Analysis Tools with Dynamic Instrumentation", PLDI 2005: [PDF mirror](https://www.cs.columbia.edu/~junfeng/14fa-e6121/papers/pin.pdf), DOI [10.1145/1065010.1065034](https://dx.doi.org/10.1145/1065010.1065034).
- Sridhar, Shapiro, Northup, "HDTrans: An Open Source, Low-Level Dynamic Instrumentation System", VEE 2006: [PDF mirror](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf).
- Kim & Smith, "Hardware Support for Control Transfers in Code Caches", MICRO-36 2003: [PDF](https://www.cecs.uci.edu/~papers/micro03/pdf/kim-HardwareSupport.pdf).
- Hiser, Williams, Hu, Davidson, Mars, Childers, "Evaluating Indirect Branch Handling Mechanisms in Software Dynamic Translation Systems". The CGO 2007 paper is DOI 10.1109/CGO.2007.10 (pp. 61–73). I could not get its PDF (403), so I read the extended journal version, ACM TACO 8(2), Article 9, July 2011: [PDF](https://people.cs.pitt.edu/~childers/papers/taco2011-indirect.pdf). All Hiser numbers below come from the TACO version.
- Nethercote & Seward, "Valgrind: A Framework for Heavyweight Dynamic Binary Instrumentation", PLDI 2007: [PDF](https://valgrind.org/docs/valgrind2007.pdf). I also checked current VEX source.
- DynamoRIO source at commit `a1c877e57ac452f4abf487c83dba11659e78909b` (master, 2026-12-04): [github.com/DynamoRIO/dynamorio](https://github.com/DynamoRIO/dynamorio). Line numbers below refer to that commit.

---

## 1. VMware BT: indirect branches and returns, IDENT/non-IDENT translation, chaining, translation cache, adaptive BT, CCFs, overheads

### Takeaway
VMware's BT makes no attempt to improve code. Most instructions are copied IDENT, blocks are chained with direct jumps and often laid out to fall through, and only the "sensitive" or position-dependent instructions are rewritten. A `ret` becomes `pop` plus a hashed, table-driven indirect `jmp`. The cost was single-digit percent on typical workloads but about 40 extra cycles per call/ret pair in a nanobenchmark (51 versus 11 native). Adaptive BT re-translates trapping instructions in place behind a forwarding jump.

### Cited Findings
- **Translation unit (TU) and compiled code fragment (CCF).** The translator accumulates IR into a TU and stops at 12 instructions or at a terminating instruction, usually control flow. The fixed cap allows stack allocation, and "in the common case a TU is a basic block (BB)". Each translator invocation consumes one TU and produces one CCF. The input-to-output mapping is tracked "with a hash table". — [Adams & Agesen 2006 §3.2](https://pdos.csail.mit.edu/6.1810/2019/readings/adams06vmware.pdf)
- **IDENT versus non-IDENT.** Most instructions are translated "IDENT (for 'identically')". A `jge` must be non-IDENT "since translation does not preserve code layout". It becomes two translator-invoking continuations (taken and fall-through). — [Adams & Agesen 2006 §3.2](https://pdos.csail.mit.edu/6.1810/2019/readings/adams06vmware.pdf)
- **Non-IDENT cases** include PC-relative addressing, and indirect control flow (`jmp`, `call`, `ret`) whose "translated target must be computed dynamically, e.g., with a hash table lookup. The resulting overhead varies by workload but is typically a single-digit percentage." — [Adams & Agesen 2006 §3.2](https://pdos.csail.mit.edu/6.1810/2019/readings/adams06vmware.pdf)
- **Chaining.** "the translator, like many previous ones, employs a 'chaining' optimization, allowing one CCF to jump directly to another without calling out of the translation cache (TC). These chaining jumps replace the continuation jumps, which therefore are 'execute once.' Moreover, it is often possible to elide chaining jumps and fall through from one CCF into the next." — [Adams & Agesen 2006 §3.2](https://pdos.csail.mit.edu/6.1810/2019/readings/adams06vmware.pdf)
- **The `ret` translation shown in the paper (64-bit):**
  ```
  pop   %r11                          ; RET: pop guest return address
  mov   %rcx, %gs:0xff39eb8(%rip)     ; spill %rcx into VMM memory via %gs
  movzx %ecx, %r11b                   ; index = low byte of return address
  jmp   %gs:0xfc7dde0(8*%rcx)         ; jump through a table
  ```
  %gs "provides an escape into VMM-level data structures". The spilled %rcx "must be reloaded" later. — [Adams & Agesen 2006 §3.2](https://pdos.csail.mit.edu/6.1810/2019/readings/adams06vmware.pdf)
- **Translation cache layout.** "the translator captures an execution trace of the guest code, ensuring that TC code has good icache locality". Error-handling code is translated later and placed away from the hot path. "The translator does not attempt to 'improve' the translated code." — [Adams & Agesen 2006 §3.2](https://pdos.csail.mit.edu/6.1810/2019/readings/adams06vmware.pdf)
- **Scale.** A 64-bit Windows XP boot/halt translates 229,347 64-bit TUs, 23,909 32-bit TUs and 6,680 16-bit TUs. — [Adams & Agesen 2006 §3.2](https://pdos.csail.mit.edu/6.1810/2019/readings/adams06vmware.pdf)
- **Register binding.** "Most virtual registers are bound to their physical counterparts during execution of TC code to facilitate IDENT translation", with %gs as the exception. Guest/VMM isolation uses segment truncation, not explicit address checks: "The efficiency requirement favors use of hardware protection over insertion of explicit address checks." — [Adams & Agesen 2006 §3.2](https://pdos.csail.mit.edu/6.1810/2019/readings/adams06vmware.pdf)
- **Adaptive BT ("innocent until proven guilty").** Instructions start IDENT. When one traps often (for example on traced page-table memory), the VMM re-translates it non-IDENT (for example to a SIMULATE callout) and "patch[es] the original IDENT translation with a forwarding jump". "Adaptation takes constant time since use of a forwarding jump within ccf1 avoids the need to visit all ccf1's direct ancestors to redirect exit control flow." The change can be reverted by removing the forwarding jump. — [Adams & Agesen 2006 §3.3, Fig. 1](https://pdos.csail.mit.edu/6.1810/2019/readings/adams06vmware.pdf)
- **Overheads.**
  - SPECint2000 on RHEL3: slowdown of 0–9% over native, averaging 4% for the software (BT) VMM and 5% for the hardware VMM.
  - call/ret nanobenchmark: native and the hardware VMM take 11 cycles per call/return pair. The BT VMM "introduces an average penalty of 40 cycles, requiring 51 cycles".
  - Other nanobenchmarks for the BT VMM: syscall costs about 2000 more cycles than native; `in` is 15x faster than native; cr8 write takes 35 cycles; pgfault 3927 cycles (versus 11242 for the hardware VMM and 1093 native); divzero 3223 cycles (versus 889 native).
  - Source: [Adams & Agesen 2006 §6.1, §6.3](https://pdos.csail.mit.edu/6.1810/2019/readings/adams06vmware.pdf)
- **Later VMware BT work (Agesen et al., ATC 2012).** The translator is reused to build "clusters" of exiting instructions under hardware virtualization. For loops inside a cluster, "we require that each loop iteration checks for pending interrupts and executes at least one exiting instruction". The check is a simple per-backedge analysis: the straight-line code from the backedge target to the first control-flow instruction must contain an interrupt-checking instruction. Otherwise "the backedge is disabled". About 84% of analyzed backedges qualified. Clusters do not update the virtual %rip per instruction, only at termination and before service-routine calls. — [Agesen, Mattson, Rugina, ATC 2012 §6.2–6.3](https://www.usenix.org/system/files/conference/atc12/atc12-final158.pdf)

### Inferences
- (Inference) VMware's `ret` uses only the low 8 bits of the guest return address to index a table (`movzx ecx, r11b`). A table entry must therefore lead to code that checks the full return address held in %r11 and falls back to a full lookup on a mismatch. This is close to HDTrans's "jump blindly, verify at the target" return cache, though indexed by return address, not callee. The check-at-target design keeps the return site small and flag-free (`movzx` and `jmp [mem]` do not touch EFLAGS). The paper does not show the target-side check.
- (Inference) VMware's 40-cycle call/ret penalty (on circa-2006 hardware) is a useful anchor for vmia. A fib recursion at 1.65x is consistent with a return-path cost of the same order of magnitude, since fib does little work per call.
- (Inference) VMware polls for interrupts only on loop backedges in clusters, not at every block. This is a precedent for vmia: poll only at backedges and loop heads, or at indirect-lookup misses, instead of every block entry.

### Gaps
- No public VMware source exists. The paper does not describe how the BT VMM delivers asynchronous virtual interrupts to code running in the TC (for example whether it unlinks CCFs or checks at callouts). I found no primary source for this.
- I could not retrieve Agesen et al., "The evolution of an x86 virtual machine monitor" (ACM OSR 2010). The Columbia and ACM URLs returned HTML or a paywall. Any extra BT details in it (such as return handling or TC management) are unverified here.
- The paper does not say how big the `ret` dispatch table is beyond the 8-bit index, and does not give hit rates.

---

## 2. DynamoRIO: IBL and inlining, traces (NET), return handling, eflags avoidance, thread-private versus shared caches, self-modifying code

### Takeaway
DynamoRIO's overhead on SPECINT is about 17–20%. It comes mostly from indirect branches, and returns are the single biggest obstacle because the RSB cannot be used. Bruening tried code-cache return addresses (fast but not transparent) and a shadow return stack. The shadow return stack was slower than an inlined hashtable lookup plus an indirect jmp, which matches vmia's KVM result. What helped was a lookup inlined per site (separate BTB entries), an open-address table with linear probing, flag-free compares with `lea`/`jecxz`, eflags restoration moved to the target fragment's prefix, and traces (7–11% speedup). Asynchronous signals are handled by unlinking the fragment the thread is in, with no polling.

### Cited Findings

**Linking and baseline numbers**
- Linking direct transfers: "The performance improvement of linking direct control transfers is dramatic (Figure 2.8), as expensive context switches are replaced with single jumps." Linking and unlinking each "takes a single 32-bit store, which, if the targets do not straddle cache lines or if the lock prefix is used, is atomic on all recent IA-32". Unlinking is needed for trace building, "bounding time delay of delivering signals (Section 5.3.5)", fragment replacement and deletion. DR keeps incoming-link records to do this. — [Bruening thesis §2.2](https://www.burningcutlery.com/derek/docs/phd.pdf)
- Base overhead (Table 7.6), Pentium 3 / Pentium 4:
  - SPECFP: 0.2% / 2.3%
  - SPECINT: 20.3% / 16.6%
  - Desktop: 27.6% / 32.9%
  - Server: N/A / −1.5%
  - Integer workloads "usually include a higher percentage of indirect branches". — [Bruening thesis §7.2](https://www.burningcutlery.com/derek/docs/phd.pdf)

**Returns and the RSB (closest match to vmia's experience)**
- "the RSB ... [is] the single largest obstacle toward achieving comparable-to-native performance on IA-32". Replacing `ret` with `add esp` plus an indirect `jmp` (native code, no DBT) causes a slowdown that "can reach twenty percent, with a harmonic mean of nearly five percent. In micro-benchmarks, using an indirect jump can be twice as slow as using a return." — [Bruening thesis §4.2, Fig. 4.5](https://www.burningcutlery.com/derek/docs/phd.pdf)
- **Code-cache return addresses** (non-transparent "fast returns"): the gain "exceeds ten and even fifteen percent on several integer benchmarks". Running SPEC required pattern-matching many cases (Fig. 4.7: PIC getting PC from the return address, calls without returns, longjmp and others). Bruening "gave up on executing our larger desktop benchmarks". The conclusion: "not an acceptable solution for our goals of transparency". — [Bruening thesis §4.2.1](https://www.burningcutlery.com/derek/docs/phd.pdf)
- **Software (shadow) return stack keeping the application stack exact.** The design stores ⟨app return address, code-cache return address⟩ pairs on a private stack. Calls are emitted so the RSB is pushed (swap to shadow stack, `call`). On `ret`, DR pops the pair, compares it with the real stack slot, and on a match executes a real `ret`; on a miss it does a hashtable lookup. Result: "using our shadow return stack is actually slower than our base system, which performs a hashtable lookup and an indirect jump". Against a non-inlined lookup the average slowdown is "thirteen percent". Reason: "we have added too many memory operations on every call and return ... extra data cache pressure overwhelms the branch prediction gains." A one-element return stack was better, but its gain "was less than noise". — [Bruening thesis §4.2.2, Figs. 4.9–4.11](https://www.burningcutlery.com/derek/docs/phd.pdf)
- longjmp with a shadow stack: on a miss, keep popping until a hit (citing Prasad & Chiueh 2003). — [Bruening thesis §4.2.2](https://www.burningcutlery.com/derek/docs/phd.pdf)

**IBL design**
- A shared lookup routine means one BTB entry for all application indirect branches. Inlining the lookup at each site gives per-site BTB entries and a shorter hit path, and beat calling the routine. Inlining only in trace exit stubs performs about the same as inlining everywhere and saves space. "DynamoRIO inlines only the lookup of the first member of the hashtable collision chain at each return site. A miss there moves on to a shared lookup routine." — [Bruening thesis §4.3.1, Figs. 4.12–4.15](https://www.burningcutlery.com/derek/docs/phd.pdf)
- Micro-design of the lookup:
  - The table holds only valid targets.
  - Empty slots point to a sentinel "NULL" entry whose tag never matches, so the code does not check separately for empty and for match.
  - A per-fragment prefix restores the scratch register and eflags at the target, so the hit path does not store the target to memory. "only seven percent of fragments, on average, need an eflags restoration". The gain is "nearly twenty percent for gap".
  - Hash = low-bit mask.
  - Tables start at 256 or 512 entries and double on load factor.
  - Source: [Bruening thesis §4.3.2, §4.4](https://www.burningcutlery.com/derek/docs/phd.pdf)
- Open addressing with linear probing beats chained buckets (Fig. 4.16). There is a sentinel at the table end instead of a wrap-around check, and Knuth Algorithm R deletion (no tombstones). "Hashtable data cache impact is greater than branch misprediction impact for some benchmarks." — [Bruening thesis §4.3.3](https://www.burningcutlery.com/derek/docs/phd.pdf)
- Kim & Smith (citing Bruening et al.): an x86 hashtable lookup takes about 15 instructions, and a software target compare about 6. — [Kim & Smith 2003 §1](https://www.cecs.uci.edu/~papers/micro03/pdf/kim-HardwareSupport.pdf)

**Eflags**
- pushf/popf around in-trace compares and the IBL: average slowdown "approaches twenty percent".
- `lahf`+`seto` / `sahf`+`add 0x7F000000`: "under ten percent". This needs %eax and risks a partial-register stall.
- `lea -const(reg),%ecx; jecxz match` (no flags touched) is the baseline used.
- A flag-free version of the hash mask is possible only for specific sizes (Fig. 4.20; 16 bits is just `movzx %dx`). Bruening "abandoned" it and kept `and` with lahf/seto in the IBL.
- Ignoring eflags across indirect branches (unsafe) gains ">5% on several integer benchmarks".
- Source: [Bruening thesis §4.4, Figs. 4.17–4.25](https://www.burningcutlery.com/derek/docs/phd.pdf)
- Current source: `insert_save_eflags()` emits `lahf` and `seto %al`, and skips them if the fragment writes all six flags (`FRAG_WRITES_EFLAGS_6`). — [core/arch/x86/emit_utils.c:1765](https://github.com/DynamoRIO/dynamorio/blob/a1c877e57ac452f4abf487c83dba11659e78909b/core/arch/x86/emit_utils.c#L1765)

**Traces (NET)**
- "The superior code layout and inter-block branch elimination in traces provide a significant performance boost ... the average overall speedup is 11% on the Pentium 3 as opposed to just over 7% for the Pentium 4" (the P4 hardware trace cache competes). Single-block loops (mgrid, swim) do not benefit. "One of the biggest benefits of traces is in avoiding indirect branch lookups". — [Bruening thesis §2.3, Fig. 2.11](https://www.burningcutlery.com/derek/docs/phd.pdf)
- DR modifies NET (Duesterwald & Bala 2000) so that "a backward indirect branch target" is not a trace head. Traces therefore continue through returns and inline them with a `lea`/`jecxz` check (Fig. 4.19). NET traces "perform worse than DynamoRIO's traces on nearly all of our benchmarks". — [Bruening thesis §2.3.1, Fig. 2.13](https://www.burningcutlery.com/derek/docs/phd.pdf)
- Current defaults: `trace_threshold` 50, `max_trace_bbs` 128, traces on for x86 (`disable_traces` false on x86). — [core/optionsx.h:890–901, 1170](https://github.com/DynamoRIO/dynamorio/blob/a1c877e57ac452f4abf487c83dba11659e78909b/core/optionsx.h)

**Thread-private versus shared caches**
- 2004 thesis: thread-private caches have "simple and efficient cache management, no synchronization, and absolute addresses as thread-local scratch space". Shared caches need all-thread suspension for deletion, "synchronization to the in-cache lookup routine" for table resizing, and extra synchronization for trace building. Desktop apps showed "a remarkable lack of shared code". DR at that time used "thread-private caches exclusively", and even on servers "thread-private caches outperform thread-shared". — [Bruening thesis §6.1.2](https://www.burningcutlery.com/derek/docs/phd.pdf)
- Current master reverses this when TLS is available. `shared_bbs` defaults true and `shared_traces` defaults true on x86. `ibl_table_in_tls` is true. `inline_trace_ibl` and `inline_bb_ibl` default false ("not supported for shared_traces"). `atomic_inlined_linking` costs "an extra 7 bytes per inlined stub (77 bytes instead of 70)". — [core/optionsx.h:944–960, 1085–1105](https://github.com/DynamoRIO/dynamorio/blob/a1c877e57ac452f4abf487c83dba11659e78909b/core/optionsx.h)

**Self-modifying code**
- Invariant: every application region represented in the cache is either read-only or sandboxed. Write faults on read-only regions flush the affected fragments.
- When the writer and target share a page, the region becomes writable and its fragments are sandboxed. Each fragment stores a copy of its source bytes, compares them byte-by-byte at entry, and checks after each memory write.
- Sandboxing all of SPEC "slows the program down by an order of magnitude" (unoptimized).
- Source: [Bruening thesis §6.2, §6.2.3, Fig. 6.4](https://www.burningcutlery.com/derek/docs/phd.pdf)
- Current option `ro2sandbox_threshold` = 10: the number of write faults in a region before switching it to sandboxing. — [core/optionsx.h:1506](https://github.com/DynamoRIO/dynamorio/blob/a1c877e57ac452f4abf487c83dba11659e78909b/core/optionsx.h#L1506)

**Asynchronous signals without block-entry polls**
- "Delayable signals received while in the code cache are also delayed ... We unlink the current fragment that the thread is inside, and ensure it does not execute any system calls in that fragment (by exiting prior to the system call), to bound the delay time". Fig. 5.11 shows the code inserted before each in-cache syscall, a jump that can be redirected to an exit stub. — [Bruening thesis §5.3.5](https://www.burningcutlery.com/derek/docs/phd.pdf)
- Source functions in [core/unix/signal.c](https://github.com/DynamoRIO/dynamorio/blob/a1c877e57ac452f4abf487c83dba11659e78909b/core/unix/signal.c):
  - `unlink_fragment_for_signal()` (L4462): unlinks outgoing links of the interrupted fragment, refcounted across signals.
  - `relink_interrupted_fragment()` (L4528).
  - `interrupted_inlined_syscall()` (L4561).
  - `record_pending_signal()` (L4837).
  - `translate_sigcontext()` (L3162).
  - The same unlink is used to bound nudge delivery (around L8990).

**Source map for the IBL and mangling** ([emit_utils.c](https://github.com/DynamoRIO/dynamorio/blob/a1c877e57ac452f4abf487c83dba11659e78909b/core/arch/x86/emit_utils.c), [emit_utils_shared.c](https://github.com/DynamoRIO/dynamorio/blob/a1c877e57ac452f4abf487c83dba11659e78909b/core/arch/emit_utils_shared.c), [mangle.c](https://github.com/DynamoRIO/dynamorio/blob/a1c877e57ac452f4abf487c83dba11659e78909b/core/arch/x86/mangle.c)):
- `core/arch/x86/emit_utils.c`:
  - `emit_indirect_branch_lookup()` L2356
  - `append_ibl_head()` L1863
  - `emit_inline_ibl_stub()` L2167
  - `insert_inlined_ibl()` L503
  - `insert_jmp_to_ibl()` L308
  - `link_indirect_exit_arch()` L751
  - `unlink_indirect_exit()` L852
- `core/arch/emit_utils_shared.c`:
  - `append_ibl_found()` L3154
  - `update_indirect_branch_lookup()` L3357
  - `emit_fcache_return()` L2705
  - `emit_trace_head_incr()` L5400 (trace-head counter)
  - `emit_special_ibl_xfer()` L5581
- `core/arch/x86/mangle.c`:
  - `mangle_indirect_call()` L1522
  - `mangle_return()` L1645
  - `mangle_indirect_jump()` L1848

### Inferences
- (Inference) vmia already matches DR's mature design: a per-site inline check (DR inlines the first collision-chain member per site), a flag-free `lea`/`jrcxz` compare, and per-site `jmp [rsp-160]` for per-site BTB entries. Bruening's and vmia's shadow-stack results agree, so the remaining return overhead is the indirect-branch-predictor cost of `ret`→`jmp`. Bruening measured this at about 5% harmonic mean (up to 20%) on native SPEC, and about 2x in microbenchmarks.
- (Inference) The 64K-entry table indexed with a 16-bit `movzx` is the same flag-free trick as DR Fig. 4.20 (16-bit mask) and Hiser's 16K-sieve `movzwl` (see §4). Larger tables need flag-clobbering masks, so 64K is a natural size limit for flag-free hashing.
- (Inference) DR moves cleanup (scratch-register and eflags restore) into a target prefix that can be skipped per fragment. vmia could similarly drop the `rsp-160` dance on hits by keeping the target in a register that each block entry treats as dead.
- (Inference) DR's signal approach (unlink current fragment, redirect pre-syscall jumps) could remove vmia's per-block safe-point poll. The cost moves to the signal or safe-point requester, which must find the fragment the thread is in (from the signal context PC) and patch its exits.

### Gaps
- Bruening et al., "Thread-Shared Software Code Caches" (CGO 2006) gives the measured cost of shared caches and lookup synchronization. The burningcutlery.com URL I guessed returned HTML, so I have no numbers from it.
- The thesis reports most results as figures. Per-benchmark values for Figs. 4.12/4.13 (inlining gains, on a scale up to about −14%) are not in the text and were not extracted.

---

## 3. Pin: indirect-branch chaining and prediction, register reallocation (Luk et al., PLDI 2005)

### Takeaway
Pin translates an indirect branch into a move plus a direct jump to the first predicted target. Each predicted target verifies with `lea`/`jecxz` (flag-free) and chains to the next guess. The chain grows incrementally, a miss goes to a per-branch local hash table, and returns are made predictable by cloning functions per call site. Pin's uninstrumented overhead was about 60% on SPECint (IA32 and EM64T), and DynamoRIO was 12% faster uninstrumented. Pin's advantage is instrumentation: inlining plus eflags liveness.

### Cited Findings
- Indirect linking: "Pin translates the indirect jump into a move and a direct jump. The move puts the indirect target address into register %edx ... The direct jump goes to the first predicted target address ... We compare %edx against 0x40001000 using the lea/jecxz idiom used in DynamoRIO, which avoids modifying the conditional flags register eflags." A miss walks the chain, then goes to `LookupHtab_1`, and finally to the VM. — [Luk et al. 2005 §3.3.2, Fig. 3](https://www.cs.columbia.edu/~junfeng/14fa-e6121/papers/pin.pdf)
- Three differences from DR:
  1. The chain is built incrementally, and new targets can go at the front or the end.
  2. "DynamoRIO uses a global hash table for all indirect jumps whereas Pin uses a local hash table for each individual indirect jump". It cites Kim & Smith that local tables "typically offer higher performance".
  3. "we apply function cloning to accelerate ... returns. If a function is called from multiple sites, we clone multiple copies of the function, one for each call site. Consequently, a return in each clone will have only one predicted target on the chain in most cases."
  - The local hash lookup shown is `mov %edx,%esi; and $0x3ff,%esi; cmp 0x30898200(,%esi,8),%edx; jmp 0x30898204(,%esi,8)`, a 1024-entry per-site table.
  - Source: [Luk et al. 2005 §3.3.2](https://www.cs.columbia.edu/~junfeng/14fa-e6121/papers/pin.pdf)
- Register reallocation and reconciliation: Valgrind flushes all virtual registers at trace boundaries. Pin instead records the binding at a trace exit and compiles the target trace with the same binding. If the target already exists with a different binding, Pin emits compensation code. "In practice, these bindings show differences in only one or two virtual registers". Liveness at trace entry is cached in a hash table keyed by trace address, for incremental interprocedural liveness. — [Luk et al. 2005 §3.3.3](https://www.cs.columbia.edu/~junfeng/14fa-e6121/papers/pin.pdf)
- Spill area: Pin initially assumes single-threaded code and uses absolute addressing. When it sees a thread-create, it flushes the code cache and recompiles using a stolen register (%ebx on x86) as the spill pointer. — [Luk et al. 2005 §3.3.3](https://www.cs.columbia.edu/~junfeng/14fa-e6121/papers/pin.pdf)
- Numbers:
  - Uninstrumented, IA32 and EM64T: "average run-time overhead is around 60% for integer and within 5% for floating point. The higher overhead on the integer side is due to many more indirect branches and returns." gcc and perlbmk are dominated by JIT time, especially register reallocation.
  - Pin on ARM, without indirect linking, is much worse.
  - "Overall, DynamoRIO is 12% faster than Pin without instrumentation." Pin is faster on crafty and gap "possibly because of the advantages that Pin has in indirect linking (i.e. incremental linking, cloning, and local hash tables)".
  - Basic-block counting slowdown: Valgrind 8.3x, DynamoRIO 5.1x, Pin 2.5x.
  - Pin optimization levels: no optimization, up to 20x (crafty); inlining, 10.4x→7.8x (int); plus eflags liveness, 2.8x (int) / 1.5x (fp); plus scheduling, 2.5x / 1.4x.
  - Source: [Luk et al. 2005 §4.1–4.3](https://www.cs.columbia.edu/~junfeng/14fa-e6121/papers/pin.pdf)

### Inferences
- (Inference) Function cloning per call site makes each `ret` a near-monomorphic inline check. It is the software way to get return predictability without changing the guest stack. The costs are code-size growth and more translation, and it fails for deep recursion with multiple call sites (as in fib, where each clone's `ret` targets one site, except at the recursion leaves). For vmia this is a candidate, applied selectively to hot small functions.
- (Inference) vmia's per-site inline cell matches Pin's first-chain entry. The open question is whether vmia's global 64K table (DR style) or Pin's per-site local tables suit random function-pointer dispatch better. Kim & Smith (next section) favor private dispatch code per site.

### Gaps
- Pin is closed source, so there are no public source locations. Later Pin papers (CGO 2007 slides, Pin 3.x docs) were not consulted.

---

## 4. HDTrans and Strata: sieve, IBTC, inline caching, return cache, fast returns (Hiser et al. CGO 2007 / TACO 2011)

### Takeaway
HDTrans introduced the sieve (hash first, then a chain of code-based compare blocks) and the return cache. The return cache works as follows: a call stores the translated return address into a slot hashed by callee entry, the `ret` jumps blindly through that slot, and the post-call landing pad verifies. Both keep guest stacks exact. Hiser et al. found that no IB mechanism wins on every CPU. On x86, a 16K-entry sieve (flag-free masking with `movzwl`) or a 32K shared inline IBTC works best. Fast returns, which put code-cache addresses on the stack (not exact), beat the return cache by a wide margin. With fast returns, SPEC2000 overhead reaches 2.2–4.5%.

### Cited Findings

**HDTrans (VEE 2006)**
- Sieve: "a global hash table ... hashed on the destination address. Each table entry contains a jump instruction to the start of a destination-specific chain of comparison blocks." It "hashes first and chains second" (Pin is the reverse). Chains average 1–2 long and are "never more than 4". — [Sridhar et al. 2006 §3](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)
- Return cache: "a single-entry hash table that is indexed by a hash of the called procedure's start address. The translation of a call instruction pushes the untranslated return address on the stack, and stores the translated return address into the appropriate return cache entry. If the call ... is a direct call, the return cache bucket calculation can be done at dynamic compile time." The `ret` "leaves the original return address on the stack and blindly performs an indirect jump through the return cache entry indexed by the procedure entry point that dominates that return". "every postamble performs a check" and goes to the sieve on failure. "Between 15% and 22% of returns fall back into the sieve", mostly from failures of return-dominance tracking. Entries are initialized to the sieve dispatch. — [Sridhar et al. 2006 §3, Fig. 4](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)
- HDTrans rejects pushing translated addresses because it "is incompatible with C++ exception handling, garbage collection, or longjmp()". Compared with the FX!32 shadow stack ("definitive", holding ⟨guest PC, guest SP, translated return address⟩ triples), the return cache "is somewhat easier to implement and introduces less register pressure". — [Sridhar et al. 2006 §3](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)
- Ablation on SPECint2000 (Fig. 7): "the sieve, return cache and using code sequences that do not modify eflags are significant optimizations". — [Sridhar et al. 2006 §5](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)
- Instrumentation (BB counting): "average overhead ... in HDTrans is 103% as opposed to 282% in the case of Pin". HDTrans uses condition-code liveness to place the counter increment before a flag-writing instruction. — [Sridhar et al. 2006 §5](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)
- Traces: HDTrans does lazy "trace linearization" only. Average traces are about 3 BBs (10–15 instructions) and the longest is 256 BBs. The authors argue "previously published arguments favoring trace construction may not be compelling". — [Sridhar et al. 2006 §3, §5](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)
- Threads and signals: each thread has a thread-local BBcache and starts cold. Each signal delivery allocates a new M-state and BBcache for the handler, released at sigreturn ("brute force"). HDTrans does not support precise sigcontexts. — [Sridhar et al. 2006 §3.8–3.9](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)

**Strata (Hiser et al., TACO 2011, extended from CGO 2007)**
- Motivation: with naive IB handling (re-entering the translator), 253.perlbmk, at 19.4M IBs/s, runs 39.4x slower than native. Good IB handling gets to "as little as 3% slower". — [Hiser et al. 2011 §1](https://people.cs.pitt.edu/~childers/papers/taco2011-indirect.pdf)
- IBTC: a table of ⟨app addr, cache addr⟩ pairs. On x86 Strata saves eflags with pushf. Options are shared versus per-IB and reprobe versus miss-to-translator.
  - "With 8K entries, nearly all of the performance gain is realized. At 32K entries, no additional performance improvement."
  - Reprobing makes a 1K table "nearly equal" a 32K one.
  - Per-IB adaptive IBTCs (8 entries, doubling on conflict) "add little benefit".
  - Inline versus out-of-line lookup shows "no significant difference" on average.
  - Best: "a large (32K entries), shared IBTC with inline lookup code".
  - Source: [Hiser et al. 2011 §3.1, §5.2](https://people.cs.pitt.edu/~childers/papers/taco2011-indirect.pdf)
- Sieve: on the Pentium 4 Xeon, performance levels off at 1K entries except for 16K. For 254.gap, overhead drops from 2.02x (8K/32K/128K sieve) to 1.18x (16K sieve), "because the save and restore of the eflags register can be avoided" by using `movzwl` instead of `and` for masking. The best sieve is 16K on Opteron and Xeon and 1K on SPARC. — [Hiser et al. 2011 §5.3](https://people.cs.pitt.edu/~childers/papers/taco2011-indirect.pdf)
- Inline cache entries:
  - Choosing the first-seen target naively causes over 60% misses for integer benchmarks with one inline entry. An ideal choice still misses 40%.
  - Sieve and IBTC hits cost about 17 instructions. One inline entry averages 14.6 instructions and two average 13.3.
  - On Opteron: switch-type inlining after profiling about 30 executions gains about 2% (up to 4%). Indirect-call inlining of the first 2 targets gains 5% on average, and up to 36% on 254.gap, because "the Opteron has a high misprediction rate for IBs". Combining both is often worse, from I-cache pressure.
  - On Xeon the gain is under 1%.
  - Rewriting inline entries on miss is 2–5x slower than native, because of I-cache flushes when code is patched.
  - Source: [Hiser et al. 2011 §5.4](https://people.cs.pitt.edu/~childers/papers/taco2011-indirect.pdf)
- Return mechanisms:
  - RATS (Return Address Translation Stack, after Hazelwood & Klauser 2006): has "high overhead ... even though it can have a very high hit-rate". On IA-32 it was "7% slower than the return cache", even with hit rates near 100%.
  - Return cache: about 4K entries is enough. The 16K return cache avoids eflags save/restore on x86.
  - Fast returns ("the fragment address is stored into the return address location. Return instructions are left untranslated"): need special handling for PIC thunks, C++ exceptions and setjmp/longjmp. "On all machines, though, fast returns vastly outperform the return cache".
  - SPEC CPU2006 on Opteron: overhead is 13% with a 16K sieve plus 16K return cache, versus 5% with fast returns. Fast returns broke 471.omnetpp and 453.povray (exceptions).
  - Source: [Hiser et al. 2011 §3.4, §5.1, §5.5](https://people.cs.pitt.edu/~childers/papers/taco2011-indirect.pdf)
- Overall: moving from the best data-cache hashing to a well-built instruction-cache hashing scheme cuts SPECint2000 overhead from 19% to 9% on Xeon and 4% to 2% on Opteron. Best-config averages are 3.5% (UltraSPARC-IIi), 4.5% (Xeon) and 2.2% (Opteron), using fast returns. — [Hiser et al. 2011 §5.5, Fig. 26](https://people.cs.pitt.edu/~childers/papers/taco2011-indirect.pdf)
- Strata dispatch costs about 250 cycles. Chaining improved Strata's slowdown from 22.1x to 4.1x (as cited by Nethercote & Seward). — [Valgrind PLDI 2007, footnote 5](https://valgrind.org/docs/valgrind2007.pdf)

### Inferences
- (Inference) The return cache is the cheapest exact-stack scheme with published x86 numbers. Its call side is one store to a slot fixed at translation time (direct calls). Its `ret` side is `jmp [slot]` with no hash computation, and the check moves to the call's landing pad (`lea`/`jrcxz` against the known return address). Compared with vmia's per-site cell plus 64K lookup, the return cache removes the hashing on the return path. It still uses an indirect `jmp`, not `ret`, so the RSB is still unused. With recursion (fib), one slot per callee is overwritten at each level, so returns from deep recursion miss. This matches HDTrans's 15–22% miss rate and suggests vmia's fib case would not improve much.
- (Inference) Hiser's 13% versus 5% (return cache versus fast returns, CPU2006) roughly bounds what exactness costs on returns. vmia requires exact guest stacks, so the fast-returns gap is the price it accepts.

### Gaps
- I did not get the CGO 2007 PDF itself, so I cannot confirm which numbers differ between the CGO 2007 and TACO 2011 versions.
- Strata source: I found no maintained public repository. The [Strata tutorial page](http://www.cs.virginia.edu/~dww4s/strata_tutorial.html) exists but was not examined.

---

## 5. Return handling that keeps exact guest stacks yet uses the hardware RSB: dual-address RAS, RATS, fast returns, shadow stacks

### Takeaway
In the literature, software-only schemes that push code-cache addresses so the real RSB predicts `ret` either break exactness (fast returns or code-cache return addresses, the fastest) or cost more in memory operations than they save (DR's shadow return stack, Strata's RATS). Kim & Smith show that a *hardware* dual-address RAS removes most of the gap, and that software prediction is the main limiter. vmia's KVM result (shadow stack slower, high RSB mispredicts) repeats the DR and Strata findings.

### Cited Findings
- Kim & Smith (MICRO-36 2003), a simulation of a superblock code cache with identity translation:
  - The conventional software target prediction baseline "results in 14.6% IPC loss versus the original binary". They "identify the inability to use a conventional return address stack as the most significant performance limiter".
  - For returns, "Compared to a RAS, a BTB and the software prediction technique result in 34% and 25% more mispredictions, respectively."
  - Their "threaded" software method replicates dispatch code after every indirect jump for per-site prediction. It is 3.2% better and still lags the original by 11.4%.
  - Hardware: a dual-address RAS that holds ⟨SPC, TPC⟩ pairs, pushed by a special `push-dual-address-RAS` or save-return-address instruction. With `sw_pred.ras` it gives +2.1% IPC over the original binary, "a 15.4% improvement over the best performing software-only method". Adding a Jump Target-address Lookup Table (JTLT, a hardware SPC→TPC cache) gives `jtlt.ras` +7.7% over original.
  - "The dual-address RAS can be thought as a hardware implementation of the shadow stack mechanism in FX!32."
  - Source: [Kim & Smith 2003 Abstract, §2.1–2.3, §4.3](https://www.cecs.uci.edu/~papers/micro03/pdf/kim-HardwareSupport.pdf)
- Kim & Smith also note that Dynamo on the PA-8000 (no indirect prediction) gained from compare-and-branch. Ported to the Pentium II, which predicts indirect jumps with a BTB, it slowed down substantially, so the CPU's indirect predictor sets the ranking of schemes. — [Kim & Smith 2003 §4.3](https://www.cecs.uci.edu/~papers/micro03/pdf/kim-HardwareSupport.pdf)
- DR shadow return stack (exact app stack, real `ret` with the RSB): slower than an inlined hash lookup. A one-element stack shows gains below noise. Code-cache return addresses (inexact): 10–15% gains, abandoned. — [Bruening thesis §4.2](https://www.burningcutlery.com/derek/docs/phd.pdf)
- RATS: 7% slower than the return cache despite a ~100% hit rate. Fast returns "vastly outperform" it but are inexact (exceptions, setjmp/longjmp, PIC thunks). — [Hiser et al. 2011 §3.4, §5.1](https://people.cs.pitt.edu/~childers/papers/taco2011-indirect.pdf)
- HDTrans return cache: exact stack, blind `jmp` with check at the landing pad, 15–22% fallback. — [Sridhar et al. 2006](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)
- Pin function cloning: exact stack, per-clone monomorphic return prediction. — [Luk et al. 2005](https://www.cs.columbia.edu/~junfeng/14fa-e6121/papers/pin.pdf)
- VMware BT: exact stack, `pop` plus an 8-bit-indexed table `jmp`, 40 cycles extra per call/ret. — [Adams & Agesen 2006](https://pdos.csail.mit.edu/6.1810/2019/readings/adams06vmware.pdf)

### Inferences
- (Inference) Why a host-`ret` shadow stack mispredicts in vmia under KVM: the RSB is only useful if every `ret` matches a host `call`. Any scheme that swaps stacks, or uses `call` to push the RSB and then `jmp`s, unbalances the RSB. Mitigations in the guest kernel or hypervisor (RSB stuffing or filling on VM exit and context switch, retpoline-style code) also corrupt the RSB. Exits on a KVM guest are frequent, so the RSB is refilled often. This explanation is speculative; I found no paper measuring it.
- (Inference) The pattern most consistent with exact stacks and these results is: keep the guest return address on the guest stack, and make the `ret` translation's indirect `jmp` as predictable as possible. Ways to do that:
  - (a) Per-site `jmp` (already done).
  - (b) Inline the likely target at the `ret` site in traces where the caller is known (DR inlines returns inside traces with `lea`/`jecxz`, Fig. 4.19).
  - (c) Clone small hot callees per call site (Pin).
  - (d) Where the `ret` is reached through a direct call, add a return-cache slot keyed by callee (HDTrans) to skip hashing.
- (Inference) A sound hybrid: use a real `call`/`ret` for the RSB but store the guest return address on the guest stack and the host address only on a private stack. That is DR's design, and it lost because of the extra memory operations and stack swaps. Shrinking it (for example the private stack pointer in a dedicated register, no swap) is untested in the literature I found.

### Gaps
- I did not find a primary source titled "dual address return stack" beyond Kim & Smith's dual-address RAS. The patents found in search (USPTO 9817642, 10545735, "dual return stack buffer") were not read.
- Hazelwood & Klauser 2006 (the origin of RATS) was not retrieved.
- I found no recent (2015+) measurements on modern Intel/AMD cores with stronger indirect predictors (ITTAGE-like). The 2003–2011 numbers may overstate the cost of `jmp` versus `ret` on current CPUs, or understate it given Spectre-era RSB mitigations.

---

## 6. Block-entry overhead: safe points and signal delivery without per-block polls

### Takeaway
DynamoRIO and HDTrans do no per-block polling. DR delays asynchronous signals that arrive in the code cache, unlinks the current fragment's exits (and turns pre-syscall jumps into exits) so the thread soon returns to the dispatcher, then delivers the signal with a clean context. Valgrind does poll: each translation begins with an event-check counter decrement (`decl; jns`). VMware polls for interrupts on loop backedges only in its 2012 cluster work.

### Cited Findings
- DR: delayable signals in the cache are queued. DR unlinks the current fragment and makes it exit before any system call, which bounds the delay. "The context of this cache exit can be used, since the application could have received this asynchronous signal anywhere within the immediate vicinity in its execution stream." Synchronous faults (SIGSEGV and similar) are delivered immediately, translating the context. — [Bruening thesis §5.3.5, Fig. 5.11](https://www.burningcutlery.com/derek/docs/phd.pdf); code at [core/unix/signal.c `unlink_fragment_for_signal` L4462, `relink_interrupted_fragment` L4528, `interrupted_inlined_syscall` L4561](https://github.com/DynamoRIO/dynamorio/blob/a1c877e57ac452f4abf487c83dba11659e78909b/core/unix/signal.c#L4462)
- DR thread suspension for synchronization: "we set a flag, resume the thread, and wait for it to reach a safe point in our central dispatch". — [Bruening thesis §5.2.3](https://www.burningcutlery.com/derek/docs/phd.pdf)
- Valgrind (PLDI 2007, pre-chaining): the dispatcher is a direct-mapped cache with about 98% hit rate, "fourteen instructions on x86". "the dispatcher causes control to fall out to the scheduler every few thousand translation executions" to check thread switches and signals. Nulgrind slowdown is 4.3x. — [Nethercote & Seward 2007 §3.9](https://valgrind.org/docs/valgrind2007.pdf)
- Valgrind (current VEX) emits an event check at block start: `decl 8(%rbp); jns nofail; jmp *0(%rbp)`, 8 bytes, with the comment "after the decl we must be very careful not to read the carry flag, else we get a partial flags stall. js/jns avoids that". — [VEX/priv/host_amd64_defs.c, `case Ain_EvCheck`](https://sourceware.org/git/?p=valgrind.git;a=blob;f=VEX/priv/host_amd64_defs.c)
- VMware (ATC 2012 clusters): pending-interrupt checks are required only per loop iteration, enforced at backedges. — [Agesen et al. 2012 §6.3](https://www.usenix.org/system/files/conference/atc12/atc12-final158.pdf)
- HDTrans: signals run the handler with a fresh BBcache and no precise context. HDTrans has no poll. — [Sridhar et al. 2006 §3.9](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)

### Inferences
- (Inference) vmia's per-block flag poll is a cost DR and Pin do not pay. Options, roughly from cheapest to most work:
  - (1) Poll only at loop heads and backedges, and in the out-of-line lookup miss path (VMware cluster rule). Straight-line code reaches one of these within a bounded number of blocks, except for long acyclic code, which is still finite.
  - (2) DR-style: when a safe point is requested, the requester (signal handler on the target thread, or a thread that has IPI'ed it) finds the current block from the interrupted RIP, patches its exits (`jmp rel32` to exit stubs, an atomic 4-byte store) and resumes. The thread then exits at the next block boundary. This needs incoming and outgoing link records, which vmia's chaining may already keep.
  - (3) Keep the poll but make it Valgrind-cheap (`dec [mem]; jns`), and drop it from blocks reached only by a fall-through chain.
- (Inference) For signals that arrive inside an indirect-branch lookup sequence (flag-free, `rsp-160` scratch), vmia needs a restore-state mapping at those PCs, like DR's `translate_sigcontext`. That mapping is unchanged by any of these options.

### Gaps
- I did not find a primary source on Pin's async signal delivery mechanism. The PLDI paper does not cover it.
- I did not verify the Valgrind release that introduced chaining and EvCheck. I only read the current source.

---

## 7. Traces and superblocks: speedups and the workloads that benefit

### Takeaway
Traces give modest speedups on x86: DR's NET-based traces average 11% on a Pentium 3 and about 7% on a Pentium 4. Most of the gain comes from inlining indirect branches, especially returns, as compare-and-stay-on-trace and from better layout. FP loop codes with single-block loops gain nothing. HDTrans argues that plain block reuse is enough. Kim & Smith show superblock code caches beat native only after chaining overheads are removed, which needs hardware support.

### Cited Findings
- DR traces: 11% (Pentium 3) and just over 7% (Pentium 4) average speedup over DR without traces. mgrid and swim do not improve. "One of the biggest benefits of traces is in avoiding indirect branch lookups". — [Bruening thesis §2.3](https://www.burningcutlery.com/derek/docs/phd.pdf)
- DR's modified NET (backward indirect targets are not trace heads) beats plain NET on "nearly all" benchmarks. Average code-size increase is reported in Table 2.14. — [Bruening thesis §2.3.1](https://www.burningcutlery.com/derek/docs/phd.pdf)
- In DR's indirect-branch accounting (Fig. 4.15), the categories are: stays on trace (in-trace compare hit), inlined stub lookup hit, collision lookup hit, miss, and unlinked. — [Bruening thesis §4.3.1](https://www.burningcutlery.com/derek/docs/phd.pdf)
- DR floating-point overhead is under 3% because "These loops quickly materialize in our trace cache and we then execute at or faster than native speed (faster because of the superior code layout of traces)". — [Bruening thesis §7.2](https://www.burningcutlery.com/derek/docs/phd.pdf)
- HDTrans: average traces of about 3 BBs. Basic-block reuse is "an effective choice for indirection intensive programs". — [Sridhar et al. 2006](https://rcs.uwaterloo.ca/~ali/cs842-s23/papers/hdtrans.pdf)
- Kim & Smith: Dynamo reported a 6% speedup from superblock caching on the PA-8000. On a BTB-predicting x86-like model, software chaining gives −14.6% IPC. With a JTLT and dual-address RAS the result is +7.7%, and +12.8% when two-cycle predictor latency is modeled (Fig. 12a). — [Kim & Smith 2003 §4.3](https://www.cecs.uci.edu/~papers/micro03/pdf/kim-HardwareSupport.pdf)
- Pin builds traces (straight-line, ending at unconditional transfers or limits), not NET superblocks. — [Luk et al. 2005 §3.3](https://www.cs.columbia.edu/~junfeng/14fa-e6121/papers/pin.pdf)
- Valgrind "chases across many unconditional branches" (superblocks through direct jumps). — [Nethercote & Seward 2007 §3.9](https://valgrind.org/docs/valgrind2007.pdf)

### Inferences
- (Inference) For vmia's workloads, traces help most in the following cases:
  - fib: a trace through `call fib` → body → `ret` → caller, with the return target inlined via `lea`/`jrcxz`. This only helps when recursion depth paths repeat, and the per-block poll disappears inside a trace.
  - The Python interpreter: dispatch is indirect and megamorphic, so trace gains are small unless the interpreter loop's switch is inlined (Hiser: switch-type inlining gives about 2%).
  - Random function-pointer dispatch: traces help little by construction.

### Gaps
- I found no published trace-versus-no-trace numbers for x86-64 or for modern cores (post-2010) in these systems.
- The exact average size increase from Table 2.14 was not extracted.
