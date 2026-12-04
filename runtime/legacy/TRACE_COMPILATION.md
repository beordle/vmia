# Adaptive AArch64 trace compilation

The fixed-address worker has three distinct kinds of state. A **branch profile** is a bounded prediction of which edge an instruction will take. A **translated region** is executable code registered under Unicorn's current guest-to-physical code mapping. An **execution state** is the guest PC and register state at the current instruction or exit. The prediction selects a layout. The guest condition selects which code actually runs.

## Admission and training

A candidate is a genuine AArch64 `B.cond` whose two successors are forward and fit in the same guest page and aligned 256-byte window as the region entry. One conditional edge is admitted per region. The precise-count, single-step, breakpoint, BTI and block or instruction hook paths keep their ordinary translation. Set `ELFRUN_HOT_TRACES=1` on the launcher to enable training in the fixed-address translated worker without AOT callbacks. The default worker uses unconditional forward folding.

The profile key contains region entry PC, branch PC, branch instruction word and CPU translation flags. The per-engine table has 256 sets, four entries per set and least-recently-used replacement within each set. Profiles are allocated on an observed exit. Each candidate observes normal dispatcher exits before the direct jump linker patches them.

| Evidence | Action |
| --- | --- |
| Eight unanimous samples | Retranslate with the observed edge in the region |
| At least fourteen votes for one side after sixteen samples | Retranslate with that edge in the region |
| At least three votes for each edge | End training and link the ordinary exits |
| A specialized region reaches its side-exit budget | Retire it and resample the site |

The first dispatch already has to resolve an unlinked edge. Training only delays linking for the remaining probation exits. A published hot path runs the original conditional guard with fallthrough into the preferred successor. It does no profiling writes. The side-exit budget is an absolute count. Confirming the same direction doubles the budget from 16 up to 128, which spreads out rechecks when misses are sparse. A direction change resets it to 16. A generic site can train again if its profile is evicted and the block is translated again.

## Publication and retirement

Promotion retires the baseline block through Unicorn's existing translation-block invalidation. This unlinks inbound jumps and clears the jump cache entry. A subsequent lookup translates the region and publishes it through the same page registration used for an ordinary block. A specialization token identifies the profile decision to which a region belongs. On a side exit with a stale token, the region retires without updating the newer profile.

The region covers the entire byte span it traverses on its guest code page. A write to that span invalidates the region even when the branch instruction is unchanged and its profile can still guide a new translation. Mapping replacement uses the worker's existing unmap and code-cache invalidation. A predictor entry carries no host code address and confers no execute permission.

## Execution and recovery

The cold edge commits the exact successor PC and guest registers before returning to the dispatcher. The hot region records the guest PC of each translated instruction for synchronous fault recovery. Backedges, indirect entries, system calls and instruction synchronization barriers remain region boundaries. The 256-byte window and strictly forward rule bound the number of guest instructions between entry checks. The worker serializes emulated threads through the engine lock, which also serializes promotion, invalidation and lookup.

Multi-edge selection would need an explicit budget for total region size and for the number of cold exits. Cross-page publication would also need a dependency for every code page and virtual mapping represented in the region, with one invalidation able to retire all regions that depend on it. The same profile, publication and execution-state distinction applies in both cases.

## Cost of executing a hot region

The cost of finding a destination block and the cost of entering it have different lifetimes. Eligible cross-page direct branches and indirect branches share a generated lookup. Its cache key includes the execution mode and translation flags. A hit selects a valid destination, whose entry still accounts for scheduling and whose generated instructions still load guest registers from the engine state as needed.

Measure the number of block entries on the hot path, the guest registers moved between host registers and the engine state, and the number of independent address translations. Extending a region pays off when it eliminates some of these recurring operations.

A region can carry a register assignment across a hot edge by matching the destination's live-in guest registers against the source's host locations. Entry from the dispatcher can populate that assignment from the engine state. Each side exit must materialize dirty registers, and fault recovery needs the host locations and guest PC at the faulting instruction. This gives region selection a cost beyond branch frequency. An edge can save a block entry and still be expensive if it requires many register moves.

A shared page translation can serve a group of accesses when one guard proves permissions and bounds for the entire group. A load/store pair with both operands in ordinary RAM is a candidate. The slow path needs the original access order so that cross-page faults and writes to executable mappings preserve their existing semantics.

For AArch64 integer pairs, a separate TLB tag records which pages admit the fast access. The probe indexes the first address and compares that entry's tag with the end of the span. The out-of-line miss handler performs the two original element accesses in order and checks for a requested exit after each. Its recovery PC identifies the original guest pair instruction.

An interleaved Apple Silicon macOS comparison with the same Bun 1.3.10 ARM64 musl ELF and 18 runs per worker measured a median of 99.9 ns per warmed loop iteration before pair lowering and 91.2 ns with it. The workload checks the checksum, completed DFG compilation and Wasm result. [Bun workload and instructions](../../tests/legacy/elf-runtime/README.md)

Profile cold entry, JIT warmup and steady execution separately. In one diagnostic sample of the fixed worker running Bun's already optimized loop, 299 of 985 samples in generated code fell in software TLB probes, 225 in block entry prefixes, 141 in other engine-state loads and stores, and 104 in post-access exit checks. The sampled build emitted disassembly records for attribution. Timed comparisons use regular workers and the fixture checks that the DFG compilation count stays constant during the measured loop.

The [performance handoff](PERFORMANCE_HANDOFF.md) records the post-pair benchmark, unresolved attribution questions, and independent validation tasks.
