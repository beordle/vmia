# Process creation on the Linux worker

Goal: find where fork, fork+exec, vfork+exec and posix_spawn spend their time on the Linux worker
(runtime/linux/worker.c), on both engines, and cut it, biggest costs first, without weakening
fork, exec, signals, robust lists or snapshots.

The perf report had these ratios to native: fork+exit+wait 10x, fork+exec 21–25x, posix_spawn
38–44x.

The AOT engine has since been retired (05-engine.md, "AOT 退役"): the shadow engine is the only
one. The AOT columns and profiles below are a record of what was measured then.

## How it was measured

- **Per-op CPU time and page faults.** A guest program loops over one way of making a process,
  N times, and `perf stat -e task-clock,page-faults,context-switches` runs it for N = 301 and for
  N = 1. The difference divided by N − 1 is the cost of one op, summed over every process
  involved (parent, child, keeper, broker). Each op makes a child that exits with a status the
  parent waits for:
  - `fork`: fork, then `_exit` in the child;
  - `forkexec`: fork, then execve of a static hello in the child;
  - `vfork`: vfork, then execve;
  - `spawn`: musl's `posix_spawn`, which is clone(CLONE_VM | CLONE_VFORK) and execve.

  All programs are static musl, built with zig. CPU time is steadier than wall time on this
  machine, which other jobs share (load average 10–30 on 4 CPUs). Fault counts do not vary
  between runs.
- **Profiles.** `perf record -g` (cpu-clock; the VM exposes no hardware counters) of a worker
  built with frame pointers. Page faults by data symbol come from `perf record -e page-faults -d`.
- **System calls.** `strace -f -c` over N = 101 minus N = 1.
- **Wall time.** `tests/perf/bench.py run --matrix main --cases proc start app.compile app.git`,
  holding `flock /tmp/claude-0/check.lock` for each single run (`--lock`), for the base tree
  (`integ` at ac5255d) and for the result.

## Where the time went (base: integ at ac5255d)

CPU time and faults per op, over all processes:

| op | native CPU µs | native faults | aot CPU µs | aot faults | shadow CPU µs | shadow faults |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| fork | 50 | 4.0 | 672 | 121 | 562 | 127 |
| fork+exec | 91 | 9.4 | 1490 | 465 | 1290 | 439 |
| vfork+exec | 73 | 4.4 | 1383 | 505 | 1622 | 474 |
| posix_spawn | 77 | 4.4 | 1490 | 519 | 1485 | 501 |

Each op also made 7.3–9.4 context switches (native: 1–2) and these host system calls:
122 for fork, 218 for fork+exec and 336 for posix_spawn.

### fork

A guest fork is a host fork of the worker (`fork_child`), and the child then becomes a guest
process (`become_child_process`). The profile of fork+exit+wait under AOT:

| share | what |
| ---: | --- |
| 25% | the host fork itself (`_Fork`): copying page tables (`copy_page_range`, 8%) and flushing the TLBs of the CPUs the parent's other threads ran on (IPIs, 9%) |
| 30% | page faults, about 121 per op: copy-on-write in parent and child, and re-faults of file-backed pages, whose page tables fork does not copy |
| 14% | two threads and a process started in every child: the keeper (a CLONE_VM host process, started through a borrowed pthread and a futex handshake) and the thread polling the broker channel |
| 7% | the reaper thread that reports the child's death, and the parent's wait |
| 3% | `kernel_instance_process_gone`, which walks every slot of the pid table |

The faults in each child, by data symbol (about 78 of them):

| faults | where |
| ---: | --- |
| ~27 | libc and worker code and read-only data: file-backed, so the child faults them in again |
| ~11 | the instance's shared memory (the process table) |
| ~10 | the worker's own state (`worker`) |
| ~10 | the engine's bss, from the translations the child makes or records |
| ~9 | the engine's lookup table (`x86_shadow_table`, 1 MiB) |
| ~11 | the descriptor table (4096 slots, 64 KiB) and the signal queues (about 14 KiB each), written by vfork's save and restore, by `descriptions_with`, and by `kernel_signal_on_fork`'s memset |

### exec

fork+exec costs what fork does plus the execve in the child:

| share | what |
| ---: | --- |
| 31% | `kernel_exec_copy`: the whole ELF file read with `pread` into the heap (865 KB for the test's unstripped hello), and kept for the life of the process, so every later fork copies it |
| 11% | `image_translation` for the AOT cache: SHA-256 of every code range (6%) for the cache key, then validation |
| 10.5% | `linux_memory_reset`: the engine invalidates every block of the old program, writing the block headers, the patched jumps and the lookup table, all of them copy-on-write pages in a fork child |
| 13.6% | `fork_child` |

The vDSO costs little here: it is built once per worker and copied.

### vfork and posix_spawn

A vfork child runs on its parent's thread, in its parent's worker, until execve or `_exit`
(core/task/vfork.h). At execve, `exec_program` forks the host for real, and the child resets its
memory in place. The worker binary is never started again. So vfork+exec costs what fork+exec
does, plus giving the child a process of its own: registers, mask and dispositions saved, and a
copy of the 64 KiB descriptor table. posix_spawn is vfork+exec plus the child's file actions and its resetting of
signal dispositions.

After a vfork child is done, and after every execve, the core routes all 64 signals again
(`kernel_signal_route_all`), and the worker made one host `rt_sigaction` for each: about 60 per
op, nearly all setting what was already set.

## What was changed

Each line is measured on the same tree just before and just after the change, CPU time per op
under AOT.

1. **No keeper or broker thread for every fork** (linux/host_process.h, linux/broker.h).
   - The keeper exists to walk the robust lists of a SIGKILLed worker, so that a mutex in
     memory another process can see reads `EOWNERDEAD`. A process with no shared mapping takes
     its robust mutexes with it. A worker now starts its keeper only once its guest has a shared
     mapping: as it maps one, as it forks with one, or as it is restored (`keep_shared_memory`).
     A reaper that finds no keeper registered reaps at once, as before, so the guarantee holds:
     the mutex reads `EOWNERDEAD` by the time the parent's wait returns.
   - The broker watch is now a pipe whose only writer is the broker. Each member opens its own
     description of the read end (through `/proc/self/fd`, since the `O_ASYNC` owner belongs to
     a description) with `O_ASYNC`, `F_SETOWN` itself and `F_SETSIG` `SIGKILL`. The host kernel
     then kills the member when the broker goes, with no thread waiting. The poll thread stays
     as the fallback.
   - fork: 647 → 420 µs, 121 → 114 faults, 8.6 → 4.5 context switches. fork+exec:
     1597 → 1347 µs. posix_spawn: 1748 → 1499 µs.
2. **execve views the program file and lets go once it is loaded** (core/sys_file.h
   `KernelFileBytes`, `KernelFileOps.view`; `kernel_program_loaded`).
   - A host file maps its first bytes read-only, so the loader reads the page cache, and only
     the pages it looks at. A file of a rootfs pack held in memory (imagefs: the WebAssembly
     page's image, a mapped pack) is its bytes in the image. Other files are read as before.
   - The Linux worker releases the bytes as soon as it has installed the program, so no later
     fork copies them. The Windows and macOS workers keep them, since they translate from them
     later; for them, only the names changed.
   - fork+exec: 1347 → 1024 µs, 451 → 242 faults. vfork+exec: 1373 → 1024 µs, 495 → 286.
     posix_spawn: 1499 → 1077 µs, 507 → 306.
3. **Only the descriptors and signal entries in use are touched** (`guest_fd_next`;
   `kernel_signal_queue_clear`).
   - vfork's save and restore, `guest_fd_table_close_all` and the two `descriptions_with` walks
     of every fork now follow the bitmap of slots in use, not all 4096 slots.
   - Clearing a signal queue resets its counters and frees only the entries that are not free
     already, instead of a memset of the whole queue.
   - Faults: fork 114 → 109, vfork+exec 286 → 263, posix_spawn 306 → 283.
4. **The engine drops the old program at once at execve** (`x86_shadow_reset_all`, called through
   `LinuxEngine.exec` before `linux_memory_reset`; 05-engine.md, "execve 复位"). Measured on the
   shadow engine after the AOT engine was retired, two interleaved runs of tests/perf/bench.py
   each, medians:
   - The lookup table's empty entry is 0 (an entry is the header's distance from the table, whose
     address holds the empty header), and the table and the block buckets are memory the host
     empties without writing it (`MADV_DONTNEED`). The banks are unmapped whole.
   - posix_spawn: 850 and 1033 → 547 and 612 µs (24.1x and 23.7x → 16.1x and 17.2x native).
     fork+exec: 777 and 677 → 557 and 641 µs (14.9x and 13.8x → 11.3x and 12.0x).
   - Per op, outside the harness: posix_spawn 395 → 275 faults, about 1.7 → 1.35 ms of CPU;
     fork+exec 329 → 248 faults.
   - `start.*` and `cpu.*` are unchanged within the noise.
Tried and dropped: having `route_signal` remember what it last set for each signal, and skip
the host `rt_sigaction` when nothing changes. It cut posix_spawn from 291 to 175 host system
calls per op, about 3% of CPU and below this machine's noise. But it is wrong. glibc sets its own
handler for signal 33 (`SIGSETXID`) behind the worker's back when the worker starts its first
thread. Re-routing every signal is what puts the worker's handler back. With the record, smoke.c
hung at `mmap-shared-fork`: a guest signal 33 went to glibc's handler.

Altogether (base and result built from the same `integ`, measured one after the other):

| op | aot CPU µs | aot faults | shadow CPU µs | shadow faults | host syscalls |
| --- | ---: | ---: | ---: | ---: | ---: |
| fork | 672 → 326 | 121 → 107 | 562 → 311 | 127 → 112 | 122 → 73 |
| fork+exec | 1490 → 688 | 465 → 240 | 1290 → 611 | 439 → 211 | 218 → 167 |
| vfork+exec | 1383 → 702 | 505 → 265 | 1622 → 691 | 474 → 241 | |
| posix_spawn | 1490 → 804 | 519 → 287 | 1485 → 728 | 501 → 269 | 336 → 291 |

So the ratio of CPU time to native went from 13x to 6.5x for fork, from 16x to 7.6x for
fork+exec, and from 19x to 10x for posix_spawn. Context switches went from 7–9 per op to 4–7.

Wall time from bench.py (`--matrix main --repeat 5`, lock held per run), with the base at
integ fbbf5d7 and the result merged onto it. Each cell is the median ratio to native in that
run, with the time per op:

| case | aot before | aot after | shadow before | shadow after |
| --- | ---: | ---: | ---: | ---: |
| proc.fork-exit-wait | 22.2x (701 µs) | 15.5x (444 µs) | 21.9x (691 µs) | 14.0x (399 µs) |
| proc.fork-exec | 35.6x (2031 µs) | 23.3x (1243 µs) | 26.6x (1518 µs) | 14.7x (783 µs) |
| proc.posix-spawn | 62.1x (2251 µs) | 37.0x (1261 µs) | 48.5x (1758 µs) | 25.9x (884 µs) |

bench.py marks every result noisy: the VM shares its CPUs with other jobs.

## What is left

Profile of posix_spawn under AOT after the changes:

| share | what | whose |
| ---: | --- | --- |
| 19.6% | `linux_memory_reset` → engine `invalidate_range_locked`: 15% is copy-on-write faults from writing the old program's block headers, patched jumps, free lists and lookup-table slots in the child | the engine |
| 18.7% | `fork_child`, nearly all the host fork itself | host |
| 14.7% | `image_translation`, SHA-256 of the code ranges for the AOT cache key 8.8% | the AOT cache key |
| 9.8% | `linux_program_release` in the parent after the host fork: the frees write heap pages the child shares, so each costs a copy and a TLB flush across the parent's threads | worker |
| 7% | the reaper thread | worker |
| ~12% | TLB-shootdown IPIs (`smp_call_function_many_cond`, `native_write_msr`), counted in the rows above: the parent has other threads (the reaper), so every write-protect at fork and every copy-on-write fault in the parent flushes other CPUs | worker |

These are the levers, in order of size:

1. ~~**An engine exec reset that writes nothing of the old program.**~~ Done: "What was
   changed", item 4. The block and link records are still freed one by one; they are small heap
   blocks, a few hundred in the test programs.
2. ~~**The AOT cache key.**~~ `image_key` hashed every code range on every exec (8.8%). Resolved
   by removal: the AOT engine and its cache are retired.
3. **A worker with one thread.** The reaper thread is why fork and copy-on-write send IPIs. A
   reaper driven by the host's `SIGCHLD` (the worker catches it already) instead of
   a thread blocked in `waitid` would leave a parent that forks single-threaded, unless the
   guest has threads. It must keep the ordering the thread gives: the table learns of a death
   before the parent's wait can miss it (`collect`).
4. **Fewer writes in the parent after the host fork.** Releasing the prepared program allocates
   and frees on pages the child shares. Packing argv and envp into one allocation, or building
   them in memory the child alone keeps, would leave the parent's heap untouched.
5. **Guest memory out of the vfork+exec host fork.** The child of a vfork+exec drops all guest
   memory at once. Marking the guest's regions `MADV_DONTFORK` around that fork would spare
   copying their page tables. Two things stand in the way. The guest's own `MADV_DONTFORK` is
   passed to the host and not tracked by core/mm/mm.c, so it could not be put back. And
   `kernel_process_exec` walks the vfork child's robust list after the fork, reading guest
   memory, so that walk would have to move before the fork. A small static program has little
   guest memory, so this pays only for large parents (a JVM, a big Python).

Considered and not done:

- **A zygote**, a pre-started worker that forks for each spawn. A fresh worker costs about
  5 ms to start, much more than a fork of the current one. That is the role exec's reuse of the
  host process already plays.
- **Sharing translated code between processes with `MAP_SHARED`.** Banks are written per
  process; sharing them would need the persistent cache the project decided against
  (17-persistent-shadow.md).

## A defect found on the way

`vfork` in a process with other threads: while a vfork child runs on its parent's thread, it
holds the process's identity, not only that thread's. That covers `KernelProcess.pid`, the
descriptor table, the dispositions, the working directory and the umask. A sibling thread's
`waitpid` for its own child then fails with `ECHILD`. tests/linux/spawn.c saw this about one run
in ten when one thread forked while another called `posix_spawn`, with the base tree as well. It
was recorded in 90-known-defects.md and is fixed now: the vfork child is a process of its own
(core/task/vfork.c, `kernel_vfork_start`), and spawn.c's `threads` check runs vfork and posix_spawn
too.

## Windows

Windows fork (windows/fork.c) is a snapshot of the process restored in a new worker. None of the
Linux worker's per-fork threads exist there. What does carry over:

- **The descriptor table and signal queues.** The bitmap walks and the cheaper queue clear are
  core/ changes, so they apply as they are.
- **The program file.** `kernel_file_load` gets a view where the file offers one. The Windows
  worker keeps the contents for its translation, as before.
- **The exec engine reset** (`x86_shadow_reset_all`). It used to write the whole lookup table
  and the block buckets (1 MiB). Now it decommits and commits them again, which leaves them
  zero, and unmaps the banks (item 4 above).

## Tests

tests/linux/spawn.c runs on the host and on the worker (check L, `shadow-spawn`), 200 rounds of
each:

- fork, fork+exec, vfork+exec, and posix_spawn with file actions;
- nested fork+exec;
- two threads forking at once;
- a process-shared robust mutex in a file mapping, whose owner (a child that maps it only after
  its execve, started by posix_spawn, vfork and fork in turn) is killed with SIGKILL. The mutex
  must read `EOWNERDEAD` as soon as the wait returns, which needs the lazily started keeper.

smoke.c's `robust-mutex-process` and `robust-mutex-process-waiter` cover a mapping made before
the fork.
