# Isolation of the translating engines

Status: first step built for the x86-64 shadow and AOT engines (`engine/shadow/x86_64.c`, the
Linux worker and the Windows x64 shadow worker). Section 6 lists what is still missing; the
aarch64 engine's gaps are pointers only ("Mirror:"), work for whoever changes that engine.

The guest's code is hostile. The worker process is the boundary the host sees (13-broker.md,
section 1), and inside it the engine is what keeps guest code from being the worker: guest code may
only do what its translation lets it do. That rests on five properties, each of which a guest that
breaks it could use to run host code of its choosing.

## 1. Only translated code runs

No guest byte ever runs as host code. Guest memory is never host-executable: core/mm.c maps it
without execute permission whenever the engine translates everything (`ExecHooks.translates_all`,
`host_access`), the Linux worker's mapping primitive never asks for it (`linux/memory.c`,
`host_protection`: the program, its interpreter and the vDSO are mapped before the engine's hooks
are set, and were `r-x` until this step), the Windows loader maps images with data protections
(`windows_image_data_protection`), and the write watches keep a page's permissions apart from write
(`protect_page` on both hosts). A guest branch that somehow left translated code therefore faults
instead of running the guest's bytes; before this step a far `JMP` to the 64-bit code segment did
exactly that, and ran guest code natively with no instruction policy at all
(`tests/linux/escape.c`, `far_jmp`, with `ELFRUN_INSN_POLICY=rdtsc=forbid` it executed `RDTSC`).

## 2. Control flow goes through the lookup

Every way out of a translated block reaches either another block's entry or the engine:

- direct branches are `jmp rel32` to the engine's direct trampoline (through the stub in the bank
  header) until `link_block` points them at a block's entry, `X86Block.shadow_pc`; AOT images link
  only between their own blocks' entries (`link_built`);
- indirect branches and returns compare the guest RIP with the key in the header of the block their
  cell points to, then with the engine's table (`x86_shadow_table`), and otherwise go to the
  dispatcher, which translates or finds the block for that guest RIP;
- system calls, traps and the system instructions of section 3 end their block and enter the engine
  through the bank's stubs, with every guest register in the thread state.

So a guest value becomes a host PC only as the entry of the block translated for it: the guest
chooses among block entries, never an address inside a block or outside the banks. A block is
straight-line host code copied from guest instructions that the policy of section 3 let through.
What the guest cannot reach: the trampolines' targets and the stubs are absolute addresses the
engine writes, and the cells hold block headers' addresses, but cells are writable memory in the
worker (section 6).

## 3. The instruction policy

Each guest instruction is one of: copied as it is (it does the same in the worker as in any Linux
process), rewritten, emulated by the engine, or refused. `arch/x86_64/insn_policy.c` decides
(`x86_insn_system`, and the policy for CPUID and its kind), `arch/x86_64/shadow_emit.c` emits,
and `engine/shadow/x86_64_system.c` carries out the system instructions as Linux does for a
64-bit process (no IA32 emulation; it does not exist in this kernel):

| Instructions | Treatment |
| --- | --- |
| `SYSCALL` | the block's system call exit: our kernel (core/) |
| `INT3` (`CC`), `INT 3` | `SIGTRAP`, `si_code` `SI_KERNEL`, RIP after it |
| `INT 4` | `SIGSEGV` `SI_KERNEL`, RIP after it (the overflow gate is DPL 3) |
| `INT 0x80` | `-ENOSYS` in RAX, as a kernel without `CONFIG_IA32_EMULATION` |
| any other `INT n` | #GP: `SIGSEGV` `SI_KERNEL`, `si_addr` 0, at the instruction |
| `INT1` (`F1`) | `SIGTRAP` `TRAP_BRKPT`, RIP after it |
| `SYSENTER`, `SYSEXIT`, `SYSRET` | #GP (see section 5) |
| far `CALL`/`JMP` (`FF /3`, `FF /5`) | to Linux's 64-bit user code segment (`0x33`, any RPL) only: a branch, the call pushing CS and the return address in the operand's width; any other selector #GP |
| `RETF`, `IRETQ` | to CS `0x33` only (and, for `IRETQ`, SS `0x2b`), with the flags `IRET` may set; otherwise #GP |
| `MOV Sreg` and `POP` to FS or GS, `LFS`, `LGS` | a null selector, or one of Linux's user selectors (`0x23`, `0x2b`, `0x33`, `0x7b`), loads base 0 (FS: the guest's FS base becomes 0; GS: the guest's GS base is always 0); anything else #GP |
| segment override prefixes | FS rewritten to the guest's FS base (05-engine.md); every other one dropped: in 64-bit mode their base is 0, and the host's GS base is the engine's thread block |
| `RDFSBASE`, `WRFSBASE`, `RDGSBASE`, `WRGSBASE` | `SIGILL`: this kernel does not enable FSGSBASE for user space (`AT_HWCAP2` without `HWCAP2_FSGSBASE`) |
| `RDPKRU`, `WRPKRU` | on a virtual PKRU in the thread state (initially Linux's `0x55555554`), when the guest's CPU model has PKU; ECX (and EDX) not 0 is #GP; without PKU `SIGILL` |
| `XRSTOR` (every form, also those the CPU refuses) | checked as the CPU checks (alignment, header, MXCSR), then every component the thread state keeps loaded into it; PKRU from the area into the virtual PKRU, never into the host's |
| `CPUID`, `RDTSC`, `RDTSCP`, `RDRAND`, `RDSEED` | `ELFRUN_INSN_POLICY`: run, emulate or forbid |
| instructions outside the guest's instruction set | `SIGILL` at translation (05-engine.md, "guest 的指令集") |
| privileged instructions (`HLT`, `CLI`, `IN`, `OUT`, `LGDT`, `MOV CRn`, `XRSTORS`, `SWAPGS`, ...) | copied: they raise #GP at CPL 3, which the engine turns into the guest's precise `SIGSEGV` |
| `MOV` to DS, ES or SS, `LSS` | copied: the CPU checks the selector, and those bases do not count in 64-bit mode |

The engine runs each system instruction where its block ended, with every guest register in the
thread state, so its faults are precise: the guest's handler sees the RIP and `si_addr` Linux
reports. The instruction is decoded again from guest memory under the memory lock before it is
carried out, so code changed since translation runs as it is now. Linux's answers are the test's
expectations (`tests/linux/escape.c` on the host kernel first, `ESCAPE_HOST=1`).

## 4. Code memory is never writable and executable

`X86ShadowHost` (`engine/shadow/x86_64.h`) gives the engine banks whose code it never writes where
the CPU runs it:

- a bank's code is read-execute where it runs, and the engine writes it through a second view of the
  same memory at another address, read-write and never executable (`writable_code`): every block
  copied in, every link patched and undone, every block header emptied, every AOT entry placed;
- its indirect branch cells, at its end, are read-write and never executable, and at least
  `X86_BANK_CELL_GAP` (two commit steps) lies between them and the code, so the two are committed
  with different permissions and never share a page;
- the Linux worker's code memory is a memfd mapped twice (`linux/shadow.c`), the cells private
  anonymous memory; the Windows worker's is a section of the paging file with `SEC_RESERVE`, mapped
  twice, committed as the engine uses it (`windows/worker.c`);
- an AOT cache entry is mapped read-execute and private (`ContentCache.map`,
  `host/posix/content_cache.c`), so processes running the same image still share its pages; the
  engine's first write to one of its pages (the bank's header, a link made at run time) makes that
  page the memfd's: copied into the write view, mapped from the memfd where it runs;
- a host fork shares a memfd where it would have copied private memory. The fork is counted with the
  engine's lock held, and each process's first write to a bank after it gives the bank a new memfd
  for its write view; each page it writes is copied there and mapped from it where it runs, so
  pages neither process writes stay shared, as copy-on-write pages would (`tests/linux/escape.c`,
  `fork_code`: without this, the parent ran the child's translation and crashed). Windows' fork
  starts a new process with its own engine (`windows/fork.c`).

Writes go through `x86_shadow_writable`, outside the translated code's paths: the lookup, the cells
and the links cost what they cost before (section 7).

## 5. The worker's system call filter

The Linux worker and its broker install a seccomp filter once their setup is done, on all their
threads (`linux/syscall_filter.c`, `SECCOMP_FILTER_FLAG_TSYNC`): a system call whose architecture is
not `AUDIT_ARCH_X86_64` (`INT 0x80`, `SYSENTER`) or that has the x32 bit ends the process with
`SIGSYS`. The worker makes neither; a guest that escaped translation would reach for them first,
and the 32-bit table is where host kernel bugs have most often been. `ELFRUN_UNSAFE_NO_SECCOMP=1`
leaves the filter out, for debugging under tools that need what it refuses; it is unsafe. The
filter is not an allow-list of x86-64 system calls: one would have to follow every host library
the worker links and every path of core/, and each call missing from it would kill a guest that did
nothing wrong. Windows has no counterpart in the worker; the AppContainer is its boundary
(13-broker.md).

## 6. What is still missing

**Guest memory confinement.** Translated code addresses guest memory with the guest's own
addresses, in the worker's address space, and nothing stops a guest address outside the guest's
window (`MM_ARENA_END`): a guest that knows or guesses where they are can read and write the
engine's data, the thread states and dispatch stacks, the cells, the worker's heap, the instance's
shared memory (process table, credentials). Writing a return address on a dispatch stack, or a
cell, hands it the worker's control flow: from there every x86-64 system call is the worker's. Only
ASLR hides the host addresses, and the guest can find some: the cells and the table hold host
pointers, and the guest can read them.

How memory protection keys could confine it on hosts that have them (Linux on Intel since Skylake
server, AMD since Zen 3; Windows has no user API for them):

1. Tag every worker mapping that is not guest memory with a key K (the engine's data, heap, stacks,
   shared tables) with `pkey_mprotect`, and keep guest memory on key 0.
2. Run translated code with PKRU denying K (`AD`); the trampolines (system calls, traps, misses,
   `shadow_entry.S`) allow it on entry and deny it again on the way back: `WRPKRU` is about 20 to 30
   cycles, on paths that already cost hundreds.
3. What translated code itself touches outside guest memory must then be on a key it may use: the
   thread block and state (GS), the lookup table and the cells. Reads alone are harmless, but
   translated code writes the state (spills) and the cells; a guest that can write a cell redirects
   an indirect branch to any address that holds the matching key. So the cells would move into the
   engine (filled on the miss path, under K) or be checked against the bank before the jump, and
   the state's guest-writable part would hold no host pointers (the dispatch stack pointer, the
   thread block's self pointer and the trampolines' return addresses moved behind K).
4. The guest's own protection keys stay virtual (section 3): its PKRU never reaches the host.
5. Without PKU (and on Windows), the alternative is software fault isolation: every guest memory
   operand masked or bounds-checked into the window, which costs on the hot path.

**Other gaps.**

- The cells and the lookup table are written by translated code (section 2): see above.
- AOT cache entries are written by the worker and run by later workers (90-known-defects.md,
  "缓存条目由 worker 写"): a worker that escaped can plant code for the next run.
- Descriptor-table and other informational instructions (`SGDT`, `SIDT`, `SLDT`, `STR`, `SMSW`,
  `LAR`, `LSL`, `VERR`, `VERW`, `RDPID`, `RDSSPQ`) run as they are: the host's answers, which under
  Linux are the same as for any process.
- Deviations from Linux that are deliberate or not done: `SYSENTER` is #GP (Linux on Intel enters
  its 32-bit entry and, without IA32 emulation, kills with `SIGSEGV` too, but on AMD it is #UD);
  a far branch to the 32-bit code segment `0x23` is #GP (Linux runs compatibility mode, which the
  engines cannot translate); the virtual PKRU is not enforced on guest memory accesses (pkeys are
  not otherwise implemented); the guest's own `XSAVE`, `XSAVEOPT`, `XSAVEC` store the host's PKRU;
  the emulated `XRSTOR` does not load MPX and AMX state (the thread state does not keep them), and
  an area that passes its checks but holds a value the CPU still refuses (an MXCSR bit the mask
  allows, a reserved bit of a component) ends the process instead of raising the guest's #GP.
- Control-flow enforcement: if the worker ever runs with a user shadow stack and `WRSS` enabled,
  guest `WRSSQ` would write the worker's shadow stack; neither is enabled today.
- The seccomp filter allows every x86-64 system call.

**Mirror: the aarch64 engine** (`engine/shadow/aarch64.c`, `arch/aarch64/shadow_emit.c`, the
Windows ARM64 and macOS workers). Not changed here:

- Mirror: code banks are read-write-execute (`windows/aarch64_worker.c`, `VirtualAlloc` with
  `PAGE_EXECUTE_READWRITE`; macOS `MAP_JIT` with per-thread write toggling, which is W^X per thread
  but not per process): needs the same two-view banks.
- Mirror: check the translator's system instructions (`SVC` with an immediate other than 0, `HVC`,
  `SMC`, `BRK`, `HLT`, `MSR`/`MRS` of `TPIDR_EL0`, `TPIDRRO_EL0`, `NZCV`, `FPCR`, `DAIF`, cache and
  TLB maintenance, `SYS`) against the same rule: each does what Linux does for an EL0 process, and
  nothing changes the host's thread registers (`x18` on Windows and macOS, `TPIDR_EL0`).
- Mirror: guest pages of the native (in-place) engine are executable by design; it is outside this
  isolation model.
- Mirror: no seccomp on macOS (the App Sandbox is the boundary) and no Linux aarch64 worker yet.

## 7. Tests and measurements

- `tests/linux/escape.c`: every case of section 3, `fork_code` of section 4; run on the host
  kernel, under the Linux worker (shadow, AOT, the `x86-64-v2` baseline; `tests/linux/run.sh`, check
  L) and under the Windows worker in wine (both engines; `runtime/tools/wine_smoke.sh`, check S).
  Against the engine before this step: `int_0x80` returned the worker's host pid, `rdfsbase` the
  worker's TLS address, `far_jmp` ran guest code natively, and `wrgsbase`, `mov_gs`, `gs_store`,
  `mov_fs`, `sysenter`, `far_call` and `far_jmp_compat` crashed the worker; under the Windows worker
  `int_0x80` returned the host pid too (wine's Linux kernel answered it).
- `tests/linux/syscall_filter.c`: the filter in a host process (`int 0x80` and x32 calls end it with
  `SIGSYS`, on the installing thread and on one already running), and `ELFRUN_UNSAFE_NO_SECCOMP=1`;
  `tests/linux/run.sh` checks that the broker and the worker run with mode 2.
- `tests/perf/run.sh` (fastest of 5, ms; same machine, before and after this step):

  | | fib | dispatch | interp | unwind | py-calls | py-dicts |
  | --- | --- | --- | --- | --- | --- | --- |
  | shadow before | 36.8 | 225.4 | 160.7 | 100.4 | 12.2 | 114.8 |
  | shadow after | 36.1 | 214.8 | 154.2 | 101.5 | 11.9 | 100.8 |
  | aot before | 37.1 | 217.8 | 161.2 | 102.4 | 12.1 | 107.3 |
  | aot after | 34.6 | 211.7 | 155.4 | 100.1 | 12.0 | 102.5 |

  No measurable cost: the differences are the machine's noise (native moved as much). Memory of 16
  forked children and of 4 python3 instances: the same PSS (forks_dynamic aot 31354 and 31384 KiB,
  python3 aot 345696 and 346076 KiB); the AOT python3 instances' commit charge fell from 546932 to
  210152 KiB, as cache entries are no longer writable private mappings.
