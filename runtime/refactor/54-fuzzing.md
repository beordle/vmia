# Fuzzing the parsers of what others send

Status: implemented (`tests/fuzz/`, check F of `runtime/tools/check_build.sh`; `tests/ubsan/`,
in check K). Run on an x86-64 Linux host only (section 5).

## 1. Why

The browser page shares sessions by link (39-terminals.md section 6.7), and
`vmia restore https://...` reads the snapshot a stranger uploaded, then fetches the root pack its
`SNAPSHOT_ROOT_SOURCE` names (11-snapshot.md, "根从哪里来"). `vmia shell` and `vmia import`
unpack an archive from the network or from a file. `vmia run` loads whatever ELF the guest
names. Each of these reads bytes that someone else chose, in the worker or in the `vmia`
command, with the invoking user's rights. On Linux a guest address is a host address
(core/mm/mm.h), so a snapshot reader that writes "guest memory" where a snapshot says can write
the worker's own memory.

The worker cannot run under AddressSanitizer: its shadow memory lies in the guest's arena
(tests/leak/run.sh). So the parsers are fuzzed apart from the worker: each harness links the
core code it needs, built with AddressSanitizer and UndefinedBehaviorSanitizer, and libFuzzer
drives it.

## 2. What is fuzzed

`tests/fuzz/run.sh [OUT_DIR [HARNESS...]]` builds every harness, makes the seeds, replays the
seeds and the regression inputs, and fuzzes each harness `FUZZ_SECONDS` (default 30). Check F
runs it. Each harness links `libfuzzcore.a`, which is core/ and abi/ with the sources sections
`host-linux`, `archive`, `fetch`, `fetch-linux` and `ir-share-file` (sources.txt), compiled with
`-fsanitize=address,undefined -fno-sanitize-recover=all -fsanitize=fuzzer-no-link` and the
project's `-Wall -Wextra -Werror`. The linker takes only the objects a harness reaches.

Besides the sanitizers, each harness checks the promises its parser makes (`FUZZ_ASSERT`, "the
parser broke its promise"). Where a parser reads from a stream, the input is fed in pieces whose
sizes the input's length chooses (`fuzz.h`, `FuzzStream`), so the seeds stay real files.

| Harness | Parser | What it drives | Promises checked |
| --- | --- | --- | --- |
| `fuzz_snapshot_restore` | `kernel_snapshot_restore` and `kernel_snapshot_restore_source` (core/snapshot/snapshot.c, lazy.c) | every section a restore reads: header, clock, regions, pages, the tables of cold pages and the pool they name (LZ4 groups), compressed sections, process, process table, mounts, files, descriptors, threads, tmpfs, signal queues, DNS map, locks; into a small world (`restore_world.h`): a tmpfs root, a 4 MiB guest window, a process table; once from memory, once through a `SnapshotSource` that reads 4 KiB heads; each thread's registers decoded by the x86-64 ABI | restore releases what it made (`kernel_snapshot_restore_release`, the world's end: ASan's leak check) |
| `fuzz_snapshot_inventory` | `snapshot_inventory`, `snapshot_root_pack`, `snapshot_session_read*`, `snapshot_handoff_check`, `kernel_snapshot_machine` | what `vmia restore` reads before a worker starts: the members of a session, their kinds, the root pack and its SHA-256 | member spans and images lie in the file |
| `fuzz_lz4` | `snapshot_lz4_decompress` | the codec of the memory pool's groups and of compressed sections, into 1 to 64 pages | a success round-trips through the compressor |
| `fuzz_imagefs` | `kernel_imagefs_init`, `kernel_imagefs_open` (core/fs/imagefs.c) | a rootfs pack (ELFROOT2 and ELFROOT1), in place and through a copying source: a walk by getdents, stat, readlink, read and pread, `kernel_imagefs_contents`, `read_slice`, fixed paths, statfs, the pinned page index | a file reads its stat size |
| `fuzz_archive` | `archive_read`, `archive_decompress`, `gzip_decode` (core/util/archive.c, inflate.c) | tar (ustar, GNU, pax, V7; long names, links), plain or gzip or zstd framed (the vendored zstd decoder itself is upstream's), into a sink capped at 64 MiB | every path is relative, without `..` or an empty part; a file's data is its size; a mode has only 07777 |
| `fuzz_elf` | `elf_machine`, `elf_plan`, `elf_plan_executable`, `elf_plan_library` (core/task/elf.c), `kernel_exec_shebang` | program headers, PT_INTERP, PT_NOTE, PT_GNU_STACK, for x86-64, IA-32 and AArch64; `kernel_image_copy` into a guest memory of exactly the planned span | the plan lies in the file; segments in the span |
| `fuzz_http` | `http_reader` (core/fetch/http.c), `http_parse_content_range`, `url_parse`, `url_resolve` (url.c) | a response to a GET and to a CONNECT, in pieces; its fields; a 206's Content-Range; a redirection's Location resolved against a base; the input as a URL | a feed takes no more than given; a complete 2xx body is its Content-Length; resolved URLs are well formed |
| `fuzz_ir_share` | `ir_jit_share_file_open`, `ir_jit_share_file_blob`, `ir_jit_share_file_find`, `ir_jit_share_unpack` (arch/ir/ir_jit_share_file.c) | the file of the IR JIT's kept translations (30-persistent-translations.md, section 14), which a later instance maps: its tail, table, index and each blob's sizes, as it is and with the tail's size and check made right so that the fuzzer gets past them | every blob lies in the file with all its parts; a packed record unpacks within its bytes and packs again to the same words; a key the index leads to is the key asked for |

Not fuzzed:

- **Wisp.** `runtime/embed/wisp/` is JavaScript; there is no C decoder of it.
- **The engine's translated code**, and the instruction decoders (arch/): the input there is the
  guest's own program, which runs with the user's rights anyway. The decoders have their unit
  tests (check X).
- **What the IR JIT does with a kept block after the file's layer.** `fuzz_ir_share` stops where
  `ir_jit_share.c` makes a blob a block again (the operations' operands, the relocations in the
  host code): that needs a translator and an emitter, which the fuzzing library does not link.
  Check X changes single bytes of a file there (tests/arch/ir_jit_cross_arch.sh). The host code of
  a kept block is run as it is: the file is the user's own, in a directory only they can write,
  and whoever can write it can run code as them already (30-persistent-translations.md, section 6).
- **Hosts other than Linux.** The harnesses link core with host-linux; the Windows, Darwin and
  WebAssembly workers run the same core parsers, but their host halves (mapping restored
  memory, opening packs) are not fuzzed.
- **What restore does after the parse.** A restored process's threads are not run; a snapshot
  whose sections parse but whose registers are nonsense would fault in the guest, which is the
  guest's affair.
- **The fetching of a base snapshot.** A snapshot's `SNAPSHOT_BASE_REF` names a URL the restorer
  fetches (`snapshot_http_open_base_source`): a shared snapshot can make `vmia restore` fetch a
  URL of its choosing. That is a matter of policy, not of memory, and is noted in 11-snapshot.md
  ("分享的快照").

## 3. Seeds and regressions

No binary is committed. `tests/fuzz/seeds.py` makes the seeds with the project's own tools at
every run: the archive vectors of the unit tests (tests/core/archive_vectors.h, .py) and a tree
in each tar format, plain and gzip; that tree packed by `tools/pack_rootfs.py` and converted to
both pack formats; ELF files built by the host's compiler (a static PIE, a PIE with libc, a
shared library) and two scripts; HTTP responses as text; LZ4 blocks; files of kept translations
written by the script itself (three blobs, an index with two keys in one run); and three snapshots that
`make_snapshots.c` takes of the same small world the restore harness restores into (of one
process, plain and compressed, and a session of two members), which it restores itself before it writes them.

`tests/fuzz/regressions.py` makes each bug's input again, from a seed where the input is a seed
changed (it is given the seeds' directory), and says what the bug was. They are replayed on every
run, with the seeds, before any fuzzing.

## 4. What it found

| Where | Input | Consequence | Fix | Regression |
| --- | --- | --- | --- | --- |
| core/snapshot/snapshot.c, `restore_pages`, `restore_page_ref`, and the readers of the compressed page sections of the format of then (five places) | a run of pages that starts past the end of a restored mapping: `region.size - (start - region.start)` wrapped, so any length passed | the run was written at the address the snapshot named: on Linux, anywhere in the worker's memory (a write of chosen bytes at a chosen address); under `--lazy`, registered for a later fault to fill | `region_holds`: the offset must be within the region before the length is set against the rest | `pages_outside_mappings`, `cold_pages_outside_mappings` |
| core/fs/tmpfs.c, `restore_contents` and `resize`; core/snapshot/snapshot.c, `restore_darwin_backings` (found by check F on CI, as a timeout of `fuzz_snapshot_restore`) | a tmpfs file in a SNAPSHOT_TMPFS section whose size says 6 TiB (`0x05FFFFFF0017`) and whose run of bytes says 98 GiB, where the section holds 256 bytes | `resize` zeroed every byte the file grew by through a view of its object (6 TiB: under AddressSanitizer more than the 10 s an input may take, on a real host as much memory); then `snapshot_get_bytes`, out of input, zeroed the whole run (98 GiB). The same in a guest: `truncate -s 1T` on tmpfs wrote 1 TiB | `zero_tail`: only what the object held before it grew is zeroed, the rest reads as zero already (core/host_memory.h), so a sparse file costs what it holds (03-files.md, "稀疏文件"); `restore_bytes`: a run's bytes come from the input or the restore fails before writing, and a link's target is shorter than `KERNEL_PATH_MAX`; a Darwin backing's raw run likewise | `tmpfs_file_of_terabytes`, `tmpfs_run_past_the_snapshot`; check L's `shadow-sparse` |
| core/snapshot/snapshot.c, the reader of the table of cold pages, now `restore_cold_pages` (found by check F on CI, as out-of-memory of `fuzz_snapshot_restore`, 2026-12-16) | a table of 4 bytes whose count says 0x0D000001 entries | the restore asked for 6.5 GiB before reading any | a count the section's bytes cannot hold (21 an entry) is damage, as `restore_file_lock` does | `cold_pages_of_millions` |
| core/snapshot/snapshot.c, `snapshot_get_view` (found by check F on CI, UndefinedBehaviorSanitizer, 2026-12-16) | an empty SNAPSHOT_PROCESS_TABLE section, read streamed | a section of no bytes is read from a reader over no buffer (`payload` is NULL when `length` is 0), and its empty view was NULL plus nothing | the empty view of such a reader is a static byte: NULL stays the sign of damage | `empty_process_table` |
| core/task/clock.c, `kernel_clock_restore` (found by `fuzz_snapshot_restore`, UndefinedBehaviorSanitizer, 2026-12-31) | a snapshot whose clock says a time near INT64_MIN | the difference to the host's clock overflowed | `restore_clock` (core/snapshot/snapshot.c): a time before the clock's start is damage | `clock_before_time` |
| core/util/tar.c, `pax_records` (found by check F on CI, UndefinedBehaviorSanitizer, 2026-12-28) | a pax record whose length says 0, after one that ends in a newline | the byte before the record passed for its last, and the search for the key's end ran from behind the length to before it: a read of all memory after the text | a record is at least its length, the space and the newline | `pax_record_of_no_length` |
| core/fetch/fetch.c, `parse_content_range` | a 206's Content-Range with a sign, spaces in its numbers, or `first > last` or `last >= complete` (`strtoull` took them) | a range read accepted a reply that is not the range asked for; no memory error, the length checks after it held | `http_parse_content_range` (http.c): digits only, `first <= last < complete`; unit test in tests/core/test_http.c | the unit test |
| engine/shadow/x86_64.c, `continue_unlocked`; engine/shadow/x86_64_syscall.c, `lookup` (found by the UBSan worker, section 5, not by a fuzzer) | any guest whose translations are shared (kept below the table, at MM_ARENA_END) | a lookup-table entry is the block's distance from the table modulo 2^64, so the pointer sum `table + entry` overflowed: undefined behaviour the compiler may build on, though today's code gives the wrapped address | the sum in `uintptr_t` | check K's UBSan run |
| core/event/wake.c, `kernel_wake_forked` (found by the UBSan worker, section 5: `member access within null pointer` at `notify_watch`) | a guest process forks while another of its threads waits with a watch on its stack (the snapshot peer thread always does) | the child kept the parent's other threads' watches linked; glibc gives a dead thread's stack to the child's next thread, whose watch at the same address was then linked to itself: the relay spun in `fan_out` and no signal from another process reached the child (check L's `shadow-tty`, `orphaned-stopped-hangup`, with a glibc worker) | `kernel_wake_watch_call` marks a call's watch; the fork child unlinks them | `check_forked_calls` in tests/core/test_wake.c; check K's UBSan run |

The fuzzers' other reports were the harnesses' own: the HTTP harness expected a body for a 302,
whose body the reader rightly does not deliver; and the restore harness's world did not empty the
instance's list of object mappings at its end, as a host's teardown of a process does
(`kernel_objects_forget`), which LeakSanitizer reported for snapshots with shared mappings. Both
fixed in the harness.

## 5. Sanitizers beside the fuzzers

- **Core unit tests.** They already ran under AddressSanitizer and UndefinedBehaviorSanitizer
  (`tests/core/run.sh` with `CFLAGS='-fsanitize=address,undefined -fno-sanitize-recover=all'`,
  moon's `unit-core-asan`).
- **The worker under UndefinedBehaviorSanitizer** (`tests/ubsan/run.sh`, in check K after the
  leak checks; `build_linux.sh SANITIZE=undefined`). UBSan keeps no shadow memory, so unlike
  AddressSanitizer it can share the address space with the guest's arena: its checks are inline
  compares, and its runtime takes a little memory wherever the host gives it. It runs check L's
  guest programs, and each process writes its reports to a file; any report fails. Two things are
  off: `-fsanitize=function` (the worker calls the code its engine generates through function
  pointers, and that code carries no type signature before it to check) and the runtime's
  handlers of deadly signals (a guest's fault is the worker's SIGSEGV handler's, not a crash). The
  no-vector zone (core/no_vector.h: core/syscall_fast.c, engine/shadow/x86_64_syscall.c) runs with
  the guest's vector registers live and may call nothing outside it, so its two sources are built
  with `-fsanitize-trap=undefined`: the same checks, each an inline `ud2` that stops the worker
  with SIGILL rather than a report. Its findings are a crash of a guest test, not a report line.
  The engine's generated code is not instrumented: UBSan checks the worker's C only.

## 6. A long campaign

Check F fuzzes each harness 30 s, which finds only what is shallow. A longer run, on any x86-64
Linux machine with clang and its compiler-rt (Ubuntu: `libclang-rt-18-dev`):

```sh
FUZZ_SECONDS=3600 FUZZ_JOBS=4 sh tests/fuzz/run.sh /var/tmp/fuzz            # every harness, an hour each
FUZZ_SECONDS=86400 sh tests/fuzz/run.sh /var/tmp/fuzz fuzz_snapshot_restore  # one harness, a day
```

The corpus each harness grows is kept in `OUT_DIR/corpus/HARNESS` and the next run starts from it,
so a campaign can be stopped and resumed with the same OUT_DIR. A finding is written to
`OUT_DIR/findings/HARNESS-crash-...` (or `leak-`, `timeout-`, `oom-`), and the run fails naming
it. Reproduce one with `OUT_DIR/bin/HARNESS FILE`. A fix comes with a function in
`regressions.py` that makes the input again, and a line in section 4.

The `regression` workflow (`.github/workflows/regression.yml`) has a `fuzz_seconds` input that
runs check F with a longer time on the project's runners, when its policy lets it run.

What makes a harness slow: `fuzz_snapshot_restore` builds a fresh world for each input and
restores it twice, and a restore that reaches the process table copies the whole table: it callocs
a `KernelPidTable` (about 145 MB), formats it, reads the snapshot's into it and copies it over the
instance's (`restore_process_table`, core/snapshot/snapshot.c), some 84,000 pages written for a
snapshot of a few pages. So it runs about 25 inputs a second, against thousands for the others
(measured here, 4 vCPUs, under ASan). The real worker's restore pays the same; making it copy
only the records in use would speed both. A campaign should give this harness the most time.
