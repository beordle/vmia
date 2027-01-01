#!/bin/sh
# Build checks that run on any Linux machine. Every refactoring step must pass them.
#
#   sh runtime/tools/check_build.sh [--full | --all-quick | --only A,B,...] [--require A,B,...] [OUT_DIR]
#
# --require names letters that must run here: one that would say it skipped (a tool or a browser
# missing on the machine) fails instead. The project's runners require what they are set up for,
# so that a gate cannot pass on a check that did not run (runtime/refactor/53-merge-queue.md, 6.7).
#
# Levels. The default checks what the changes call for: the letters that the table "scenarios"
# below gives the paths changed since the merge base with CHECK_BASE (committed or not, and new
# files), with one line that says which letters and for which paths; a path the table does not
# know checks the development level. --all-quick is the development level: everything builds on
# every host (A B C D G W), vmia.wasm builds and runs its guests in Node (V) and in the browser
# page (H), the unit tests pass (E X), the Linux worker runs its guests (L), and
# the retired snapshot format is rejected (R). --full adds the slow checks that run guests under wine (S N M)
# and the external conformance suites (U), and it is the level for merging into the main branch.
# CI runs letters at once on GitHub's hosted runners (the short ones several to a job, X alone, L in
# shards: .github/workflows/ci.yml) and the suites on the project's own (refactor/53-merge-queue.md, section 6).
# --only picks letters.
#
# Every C compilation goes through a cache of objects that all runs share (tools/objects.sh:
# keyed on the compiler, its arguments and the preprocessed source), and every zig through zig's
# own cache (ZIG_GLOBAL_CACHE_DIR): a second run recompiles only what changed.
#
# A  the source layout holds (tools/check_layout.sh: include directions, no host system headers in
#    core/, abi/, arch/ and engine/, every compilation unit in sources.txt, no committed
#    executables), every GitHub workflow parses (tools/check_workflows.sh: and actionlint passes,
#    where it is installed), and core/ compiles with the host C compiler (Linux); and the capability results'
#    tools pass their unit tests on synthetic reports (tests/results/test_results.py: collection,
#    the regression diff, the results branch's store and tables; tests/elf-runtime/test_baseline.py;
#    tests/external/test_stage.py: U's stage and launches under umask 0077;
#    refactor/49-results.md), the performance matrix's records, retention and tables
#    (tests/perf/test_matrix.py; refactor/55-perf-matrix.md), the runners' job-start hook admits what it
#    should on synthetic events (tests/release/runner_policy.py: guard.sh), and the release notes come
#    out of CHANGELOG.md (tests/release/test_changelog.py: tools/changelog.py; refactor/51-release.md),
#    and the wisp.me homepage builds, both its languages well formed, with README.md's install
#    commands and its links, and its routes apart from the mirror's (tests/website/test_home.py:
#    website/build.py; refactor/51-release.md, section 4.3), and the migration matrix the homepage
#    draws names tests that exist (tests/migrate/test_migration_matrix.py: tests/migrate/MATRIX.json),
#    and the native bridge's generated files are what tools/gen_bridge.py makes of its tables,
#    with python3, else A says it skipped them
# B  core/, display/ (but its Windows display, C's), arch/aarch64/, the aarch64 engine and host/darwin/
#    compile for aarch64-macos (zig)
# C  Windows x64 worker links (zig)
# D  Windows ARM64 worker links (zig)
# G  macOS's vmia links, AArch64 and x86-64 for Rosetta, each also its instances' worker (zig;
#    unsigned, catches missing symbols but those of the frameworks and libobjc zig has no SDK for,
#    and those the Objective-C units it cannot compile define); the iOS
#    worker (target ios-aarch64-worker) compiles for aarch64-ios into a static
#    library, and its files link for aarch64-macos with a caller of its interface (check_ios). Build the
#    Linux AArch64 thread and no-JIT guests and run them natively on Linux AArch64. The release's
#    macOS vmia, without Objective-C, links whole against the framework stubs, its arm64 and x86_64
#    slices joined into one universal executable (tools/build_macos_cross.sh --no-sign,
#    tools/macho_fat.py; refactor/51-release.md), the x86_64 slice laid out for a guest's low addresses
#    (tools/macho_low.py, refactor/06-hosts.md section 6.4.7).
# I  the native Darwin tracer runs protected system commands, exercises LLDB and checks
#    pthread and child process writes and the Metal proxy (Apple Silicon macOS with LLDB and python3). With Zig,
#    it also runs a fixed-address Linux ELF on the native Hypervisor backend.
# E  core/ unit tests, display/'s with them, and the command line's (tests/cli) build and pass (host C compiler), and the
#    self-test of the reruns and the registry of known intermittent failures (tests/flaky/selftest.sh);
#    the descriptor table's test links from [fd-table-test] of sources.txt (tests/elf-runtime/suite.py);
#    on Linux the state a virgl context's snapshot holds is compared with virglrenderer's (tests/gpu)
# W  Windows host layer tests (tests/windows) build (zig); tests/windows/run.sh also runs them under Wine
# X  the IR block cache: read-only reuse and the keys of links (tests/arch/x86_64/test_ir_cache.c), x86-64 and aarch64 translator (arch/*/) unit tests build and pass (host C compiler; x86-64
#    Linux host); with qemu-aarch64, aarch64 guest code translated by arch/aarch64/ also runs on
#    several emulated CPUs (zig builds it). On an AArch64 Linux host the aarch64 ones alone, its
#    guests on this CPU and its IR against the CPU (tests/arch/aarch64/test_ir_diff.c); skipped on
#    other machines. The AArch32 front end (arch/aarch32/) against qemu-arm: on x86-64 through the
#    IR interpreter and the x86-64 IR JIT (tests/arch/aarch32/test_a32_diff.c), and on both hosts
#    built for ARM, its interpreter beside the CPU's own run (tests/arch/arm/run.sh); each says that
#    it was skipped without zig or qemu-arm
# J  static analysis (tools/static_analysis.sh; refactor/55-static-analysis.md): the Clang Static
#    Analyzer (clang --analyze, with unix.Malloc, security.insecureAPI and alpha checkers) and
#    clang-tidy (the checks of .clang-tidy) over every unit of the Linux x86-64 worker and of the
#    core and command line unit tests, through the shared cache of objects; fails on any finding,
#    printing each, and on a unit that does not compile for them. runtime/third_party/ is not
#    analysed. Skipped, saying which, without clang (CLANG, default clang-18) or clang-tidy
#    (CLANG_TIDY, default clang-tidy-18). Not in the development level: a cold run analyses every
#    unit (about an hour on four CPUs); the changes to C paths choose it.
# L  Linux x86-64 worker builds and runs guest programs (x86-64 Linux host; zig builds the guest
#    programs), tools/globals.txt says whose each of its writable globals is
#    (tools/check_globals.sh), and gdb and lldb debug guests through --debug gdb=PORT
#    (tests/vdebug/run.sh; with VMIA_TEST_ROOTFS and either, else it says it skipped); and the
#    by-hand migration between hosts (tests/migrate/hosts.sh) freezes and restores its guests with
#    this worker on both sides, as a Mac carries them to and from the Rosetta worker.
#    AArch64 code on the threads of an x86-64 process through /dev/vmia-isa (vmia run --isa aarch64;
#    tests/linux/isa_call.c, refactor/60-native-bridge.md), its functions' values against
#    qemu-aarch64's when it is there; and the native bridge over it (runtime/guest/bridge/) under a
#    program that plays Android's runtime (tests/linux/isa_bridge.c; with VMIA_TEST_ROOTFS).
#    The sound card (--audio) plays what a guest wrote, sample for sample, and at its place over a
#    snapshot (tests/linux/sound.c, tests/linux/audio_file.py; refactor/62-audio.md).
#    examples/coding-agent runs checkpoint and TCP post-copy against native Python. install.sh
#    installs that vmia from a release directory and refuses a tampered one
#    (tests/release/installer.sh). LINUX_TEST_SHARD=I/N runs the I-th of N shards of all that
#    (tests/linux/shard.sh), each building the worker and the guests. On an AArch64 Linux host,
#    the Linux AArch64 worker's guests against the native run instead (tests/linux/aarch64.sh;
#    VMIA_TEST_ROOTFS_AARCH64 an Alpine aarch64 root). Skipped on other machines.
# V  Test the external kernel CPU boundary (offline, no Linux image needed).
#    vmia.wasm builds (tools/build_wasm.sh, zig; refactor/34-wasm.md, M2), with -Werror, and runs guest
#    commands of VMIA_TEST_ROOTFS in Node through runtime/embed/js/ with the native answers
#    (tests/wasm/run.sh), OCI image packaging and file-backed execution (tests/wasm/image_tool.py),
#    adaptive and path-guided JIT, translation cache sizing and executable
#    fetch boundaries (tests/wasm/jit_policy.c), bounded JIT tiers, first-use L2, archive pruning and invalidation
#    (tests/wasm/jit_reuse.mjs), the live JIT's memory bounded while a guest keeps making code
#    hot, its modules let go of and their table slots used again (tests/wasm/jit_churn.c,
#    tests/wasm/jit_churn.mjs), equal read-only chunks made one and the replaced ones used again
#    (tests/wasm/replaced_chunks.c, tests/wasm/replaced_chunks.mjs) once no slice of then runs
#    (tests/wasm/chunk_pool.sh, tests/wasm/chunk_pool.c), the blocks of a lazy source kept once for all
#    workers (tests/wasm/range_blocks.mjs), large restored AOT windows and hot profile export
#    (tests/wasm/aot_large_mapping.mjs, tests/wasm/aot_large_mapping.c), direct memory spans
#    (tests/wasm/direct_span.c), musl fast paths including sscanf, fallback and SSE in both tiers
#    (tests/wasm/decimal.c, tests/wasm/libc.c, tests/wasm/simd.c), snapshot pack identity (tests/wasm/snapshot_digest.mjs),
#    a second snapshot of a guest that was restored lazily (tests/wasm/snapshot_again.mjs),
#    the WASI calls of the helper workers above 2 GiB (tests/wasm/worker_wasi.mjs),
#    47-bit AOT restore (tests/snapshot-lazy/test_wasm_aot_47bit.mjs), the interpreter's links between
#    blocks with two processes' other code at one address (tests/linux/chain_owner.c),
#    the sound card as the browser page would hear it (tests/wasm/sound.mjs),
#    each command again recording a profile and again with the image of code made ahead
#    of time of those profiles (vmia-aot-build, the host's C compiler), and guests whose network
#    goes through a Wisp relay on this machine, with the relay's own checks (tests/wisp/run.sh;
#    refactor/40-wisp.md); without Node (NODE, else node
#    on PATH) or a root file system it only builds; and the IR's WebAssembly back end agrees with the
#    IR interpreter on random IR and on x86-64 blocks lifted from VMIA_TEST_ROOTFS's busybox
#    and checks SSE arithmetic, comparisons, shuffles, conversions, dot products and square roots,
#    mixed-module calls (also of the live JIT's detached modules), returns, shared memory-access code, edge registers, measured branch
#    specialization, profile isolation, scratch-only helper writes, cold SSA recovery, flags left pending
#    between blocks and code size
#    (tests/wasm/ir_diff.sh, tests/wasm/ir_wasm_diff.c,
#    refactor/39-aot.md). With Node 22+ and npm, install the SDK offline
#    and run a Linux ELF under its single-threaded and threaded modules.
# H  the browser page (runtime/embed/web/; refactor/39-terminals.md, section 6): tools/build_web.sh
#    makes its static directory from VMIA_TEST_ROOTFS, and headless Chromium, Firefox and WebKit
#    (each Playwright has; one missing is said, "ENGINE: skipped: ENGINE not installed"), driven by Playwright,
#    opens a login shell in it, cross-origin isolated and not, types, interrupts, pastes and resizes,
#    fetches through a Wisp relay (?wisp=) (tests/web/run.sh), and takes a screenshot
#    (OUT_DIR/H/page.png); a busybox workload runs mostly in the shipped code made ahead of time and
#    in what the page translated itself, and a second visit translates nothing and asks the server for no module again
#    (refactor/39-aot.md, section 10); the cover of a one-program page on a slow line (tests/web/cover.mjs); Save and Load carry the page's shell and a counter to the
#    native vmia and back (section 6.5); Share link uploads to the shared sessions' endpoint
#    (embed/web/cloudflare/snapshots.mjs, its unit test first), the link restores the shell in another
#    context and natively (section 6.7); the instance's screen (?gui-settings=screen=WxH,wayland=off,
#    refactor/40-display.md section 8) shows tests/android/screen.c's framebuffer, a click and two
#    touches reach its touchscreen (OUT_DIR/H/screen.png); a guest's tone is recorded where Chromium
#    plays it, unbroken and of its pitch and length (tests/web/sound.mjs; the mixer alone first,
#    tests/web/mixer_unit.mjs). First, the wisp.me homepage (website/, through its Worker)
#    in Chromium at 390 and 1280 px, both languages, with no console error and nothing off its own
#    origin (tests/website/home.mjs; it needs no VMIA_TEST_ROOTFS). Skipped without Node,
#    VMIA_TEST_ROOTFS, Playwright (PLAYWRIGHT, default: Node's global playwright) or any of its browsers.
# K  the worker's sanitizers. Leak checks (tests/leak/run.sh): the Linux x86-64 worker built with
#    LeakSanitizer runs L's guest programs, and every process it is checks its heap as it ends;
#    fails on a leak. Then undefined behaviour checks (tests/ubsan/run.sh): the worker built with
#    UndefinedBehaviorSanitizer runs them again; fails on any report. Needs an x86-64 Linux host,
#    zig as L, and LEAK_CC (default: clang) with a LeakSanitizer that survives a fork of a process
#    with threads and with UBSan's runtime (LLVM 18's compiler-rt; Ubuntu: libclang-rt-18-dev);
#    skipped without one. In --full, not the development level: it runs L's programs twice more.
# F  fuzzing of the parsers that read what others send (tests/fuzz/run.sh; refactor/54-fuzzing.md):
#    libFuzzer harnesses of the snapshot reader, the rootfs pack, the archive unpacker, the ELF
#    loader and the HTTP/1.1 response reader, built with clang's AddressSanitizer and
#    UndefinedBehaviorSanitizer, replay their seeds (made by the project's own tools) and the
#    regression inputs, then each fuzzes FUZZ_SECONDS (default 30); fails on any finding, naming
#    the input under OUT_DIR/F/findings. Needs FUZZ_CC (default: clang) with libFuzzer (Ubuntu:
#    libclang-rt-18-dev) and python3; skipped without them. In --full and chosen by the parsers'
#    paths, not the development level.
# S  Windows x64 worker runs the guest smoke test under wine (tools/wine_smoke.sh), with
#    the failures tests/windows/smoke_expected_failures.txt lists, the shared translation tests
#    (tools/wine_share.sh), and the Windows host layer tests (tests/windows) run under wine; where
#    Xvfb is, the instance's screen (--gui=screen=) in a Win32 window, clicked through XTest
#    (tests/windows/xscreen.py). Skipped where wine is missing.
# N  Windows x64 worker sends guest sockets through SOCKS5 and HTTP CONNECT proxies under wine
#    (tests/net/run.sh; L runs the same cases with the Linux worker). Skipped where wine or
#    python3 is missing.
# M  Snapshots cross hosts: the Linux x86-64 worker's go on in the Windows x64 worker under
#    wine and the other way (tests/migrate/run.sh). Needs an x86-64 Linux host; skipped where wine
#    is missing.
# R  Retired snapshot formats (tests/snapshot-compat): the Linux x86-64 worker and, under Wine,
#    the Windows x64 shadow worker reject a synthetic v1 header before running guest code.
#    Runs after M with its workers. Without Wine, the Linux worker runs alone.
# Z  Lazy / multi-process / live-migration snapshots (tests/snapshot-lazy/run_multiprocess.sh and
#    tests/snapshot-lazy/run_live_migration.sh): runs on Apple Silicon macOS with Node and Zig;
#    skipped on other hosts.
# Q  QEMU real-kernel regressions for Linux x86-64 (tests/snapshot-lazy/run_linux_qemu.sh, via
#    qemu-system-x86_64) and ESP32-S3 (tests/snapshot-lazy/run_esp32_qemu.sh, via Espressif
#    qemu-system-xtensa + ESP-IDF). Each sub-suite skips cleanly when its QEMU/SDK is absent.
# U  External conformance suites (tests/external): the vendored trees match their UPSTREAM.txt digests,
#    and the smoke subsets of LTP and gVisor, built with zig, run on x86-64 linux-native (the
#    oracle), the Linux worker and, where wine is present, the Windows x64 worker
#    under wine, against the expectation files; the smoke subsets also build for aarch64. gVisor's
#    guard subset (about 1200 cases across the syscall families) runs on linux-native and the Linux
#    worker only, and its root guard (about 340, the guest as root: "Identities" in
#    tests/external/README.md) on the same two as root. Needs an x86-64 Linux host and python3;
#    skipped on other machines. Builds and the native results are kept in OUT_DIR/U, so a rerun with the same OUT_DIR is faster. In --full,
#    not the development level: a cold run builds both suites (minutes). The full matrix (every
#    case of both suites) is sh tests/external/nightly.sh OUT.
# P  performance gate (tests/perf/bench.py gate): a fixed subset of the benchmark suite, native
#    and the Linux worker, each case's ratio to native compared with
#    tests/perf/baseline/linux-x86_64.json; fails above 1.75x the baseline ratio after a retry,
#    warns above 1.25x. Skipped where L is, and when not root (native cases run in a chroot).
#    Not in the default set: run it with --only P (tests/perf/README.md says why).
# T  application matrix (tests/apps/apps.py run): real applications from Alpine packages (Go,
#    Java, sqlite, redis, nginx, pip, apk, PostgreSQL, npm, gcc) each run a workload under the
#    Linux worker, whose RESULT lines are compared with the references made natively
#    (tests/apps/reference/, for the rootfs of tests/apps/packages.lock); fails, naming them, when
#    one that has a reference fails under the worker or answers differently. Needs an x86-64 Linux
#    host and the network (Alpine's mirror for a rootfs not yet built, PyPI and npm for their
#    workloads), not root: the rootfs is built by apk under the worker. Minutes with the rootfs
#    cached, about 20 more to build it, up to a workload's time limit when one hangs: in no
#    level, not even --full, and never chosen by the changes; run it with --only T. APPS_CACHE
#    keeps its rootfs (default ~/.cache/vmia-apps). tests/apps/README.md says what each workload
#    does.
# U  shared Go preemption and stress ELFs (tests/elf-runtime): Linux native reference or the
#    macOS worker, plus the Windows engine-test build when a CrossOver bottle is configured.
#    Run with --only U. Needs Go, Zig and Python on supported hosts.
#
# Environment:
#   ZIG        zig executable (default: zig on PATH). Version 0.15.2 is known to work:
#                pip download ziglang==0.15.2 -d "$tmp/whl" --no-deps
#                pip install --target "$tmp/zigpkg" "$tmp"/whl/*.whl
#   CC         host C compiler for checks A, E, X and L (default: cc)
#   LEAK_CC    C compiler with LeakSanitizer for check K (default: clang)
#   FUZZ_CC    clang with libFuzzer for check F (default: clang); FUZZ_SECONDS how long F fuzzes
#              each harness (default 30; 0 builds and replays only)
#   MACOS_SDK  path to a macOS SDK; when unset, checks B and G use the declaration stubs in
#              tools/macos-sdk-stubs for the few SDK headers zig does not ship
#   IOS_SDK    path to an iOS SDK (iPhoneOS.sdk) for G's iOS worker; when unset, zig's macOS headers
#              with the stubs, compiled for aarch64-ios
#   WINE       wine executable for checks S, N, M and R (default: wine on PATH); WINEPREFIX as for wine
#   VMIA_CROSSOVER_BOTTLE  CrossOver bottle name or absolute path for check U on macOS
#   VMIA_CROSSOVER_WINE    CrossOver Wine executable (default: the executable in /Applications/CrossOver.app)
#   MIGRATE_ROOTFS  an Alpine root directory: check M also moves a busybox shell (tests/migrate/run.sh)
#   CHECK_BASE the branch the default level compares with (default: origin/main)
#   VMIA_OBJECT_CACHE  the cache of objects (default: ~/.cache/vmia/objects; off turns it off)
#   BUILD_JOBS how many compilations one build runs at once (default: the CPU count)
#   JOBS       how many checks run at once (default: the CPU count; 1 runs them one by one). The
#              build checks run first, then L, S, N, M, H and U, then R, then P alone; each verdict
#              line ends with its time
#
# A test case that fails (tests/linux, tests/core, tests/arch, the external suites) runs again alone,
# and one that then passes is a flake: its check fails unless tests/flaky/known.txt registers it.
# The last lines list the failures, the flakes and the registered flakes that fired, each with a
# command that reproduces it (tests/flaky/flaky.py report; runtime/refactor/50-flaky.md).
set -eu

runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
quick=ABCDEGHIVWXLR
full=ABCDEGHIVWXLKJFSNMRU

# What a changed path makes the default level check: the first pattern that matches it decides,
# "*" being the development level (--all-quick) and "-" none. Patterns are the shell's, on paths
# relative to the repository; a path that none matches checks the development level. The letters
# follow the builds' sections (sources.txt) and what each test script reads. A header counts for
# every build that can include it: abi/ and core/ include headers of arch/ and engine/, and every
# build has core/, so those headers check everything.
scenarios='
CHANGELOG.md                        A
website/*                           AH
tests/website/*                     AH
*.md                                -
runtime/refactor/*                  -
.github/*                           A
runtime/tools/changelog.py          A
tests/release/test_changelog.py     A
tests/release/runner_policy.py      A
tests/release/runner_clean.sh       A
runtime/tools/check_workflows.sh    A
tests/results/*                     A
tests/elf-runtime/baseline*.py      A
tests/elf-runtime/test_baseline.py  A
tests/elf-runtime/backends.py       AU
tests/elf-runtime/suite.py          EU
tests/elf-runtime/hv_fixed_elf.sh    I
tests/elf-runtime/fixtures/hv_fixed_aarch64.* I
tests/elf-runtime/fixtures/hv_fault_range.c I
tests/elf-runtime/fixtures/hv_group_exit.c I
tests/elf-runtime/fixtures/hv_map_range.c I
tests/elf-runtime/fixtures/hv_vma.c I
tests/elf-runtime/fixtures/hv_sched_wake.c I
tests/elf-runtime/fixtures/hv_sched_clock.c I
tests/elf-runtime/fixtures/hv_poll_local.c I
tests/elf-runtime/ios_framebuffer.py I
tests/elf-runtime/ios_navigation.py I
tests/elf-runtime/test_ios_navigation.py I
tests/elf-runtime/ios_icon_agent.py I
tests/elf-runtime/test_ios_icon_agent.py I
tests/elf-runtime/test_darwin_hid_click.py I
tests/elf-runtime/fixtures/ios_framebuffer.* I
tests/elf-runtime/fixtures/ios_metal.m I
tests/elf-runtime/fixtures/ios_metal_async.swift I
runtime/guest/darwin/VMIAMetal/*    I
tests/elf-runtime/fixtures/darwin_gpu_proxy.m I
tests/elf-runtime/fixtures/darwin_metal_schedule.m I
tests/elf-runtime/fixtures/darwin_gpu_guest.c I
runtime/guest/darwin/VMIASurfaceRemote/* I
runtime/guest/darwin/VMIASimFramebuffer/* I
runtime/guest/darwin/VMIASimHID/*    I
runtime/guest/darwin/sim_screen.h   I
tests/elf-runtime/fixtures/ios_hid.m I
tests/elf-runtime/fixtures/ios_swipe.c I
runtime/host/darwin/boot_ios.* BGI
runtime/host/darwin/darwin_display.* BGI
runtime/host/darwin/launch.* BGI
tests/elf-runtime/fixtures/darwin_net_accounting.c I
tests/elf-runtime/fixtures/darwin_volume_attrs.c I
tests/elf-runtime/darwin_overlay_refresh.py I
tests/elf-runtime/fixtures/darwin_gui_qos.c I
runtime/host/darwin/gui_qos.h       BGI
tests/elf-runtime/fixtures/darwin_sha256.c I
runtime/third_party/mbedtls/vmia/mbedtls/mbedtls_config.h I
tests/elf-runtime/fixtures/darwin_iokit_child.c I
tests/elf-runtime/fixtures/darwin_mach_destination.c I
tests/elf-runtime/fixtures/darwin_calendar.c I
tests/elf-runtime/fixtures/darwin_vp_store.c I
tests/elf-runtime/fixtures/darwin_worker_stdio.c I
tests/elf-runtime/fixtures/darwin_featureflags_shm.c I
tests/elf-runtime/fixtures/darwin_shm_child.c I
tests/elf-runtime/fixtures/darwin_notify_child.c I
tests/elf-runtime/darwin_boot_storage.sh I
tests/elf-runtime/darwin_boot_identity.sh I
tests/elf-runtime/fixtures/darwin_disk_description.c I
tests/elf-runtime/darwin_finder_paths.sh I
tests/elf-runtime/fixtures/darwin_finder_paths.c I
tests/elf-runtime/darwin_abi_smoke.sh I
tests/elf-runtime/darwin_account_events.py I
tests/elf-runtime/darwin_desktop.py I
tests/elf-runtime/darwin_auth.py I
tests/elf-runtime/darwin_vp_report.py I
tests/elf-runtime/claude_desktop_frame.py I
tests/elf-runtime/test_darwin_desktop.py I
tests/perf/darwin_ipc.c I
tests/perf/darwin_ipc.py I
tests/perf/darwin_bench.py I
tests/perf/darwin_mach_rpc.py I
tests/perf/test_darwin_mach_rpc.py I
tests/elf-runtime/fixtures/darwin_dispatch_read.* I
tests/elf-runtime/fixtures/darwin_task_threads.* I
tests/elf-runtime/fixtures/darwin_task_name.c I
tests/elf-runtime/fixtures/darwin_cs_identity.* I
tests/elf-runtime/fixtures/darwin_guarded_db.* I
tests/elf-runtime/fixtures/darwin_thread_ids.c I
tests/elf-runtime/fixtures/darwin_host_info.c I
tests/elf-runtime/fixtures/darwin_channel_wake.c I
tests/elf-runtime/fixtures/darwin_vault_owner.c I
tests/elf-runtime/fixtures/darwin_kevent_exit.c I
tests/elf-runtime/fixtures/darwin_kevent_memory.c I
tests/elf-runtime/fixtures/darwin_engine_contention.c I
tests/elf-runtime/fixtures/darwin_thread_exit.c I
runtime/host/darwin/fixed_native.* BGI
tests/elf-runtime/fixtures/darwin_kevent_close.c I
tests/elf-runtime/fixtures/darwin_task_policy.c I
tests/elf-runtime/fixtures/darwin_kevent_proc.c I
tests/elf-runtime/fixtures/darwin_signal_wait.c I
tests/elf-runtime/fixtures/darwin_spawn_cwd.m I
tests/elf-runtime/darwin_concurrent.py I
tests/elf-runtime/darwin_shell_env.py I
tests/elf-runtime/fixtures/darwin_workqueue_slots.c I
tests/elf-runtime/fixtures/darwin_bootstrap_retry.* I
tests/elf-runtime/fixtures/darwin_appkit_child.* I
tests/elf-runtime/fixtures/darwin_shared_entry.c I
tests/elf-runtime/fixtures/darwin_fixed_remap.c I
tests/elf-runtime/fixtures/darwin_authenticated_load.c I
tests/elf-runtime/fixtures/tcp_connect_state.c I
tests/elf-runtime/fixtures/tcp_inq.c I
tests/elf-runtime/fixtures/tcp_queued_bytes.c I
tests/elf-runtime/fixtures/tcp_recvmmsg.c I
tests/elf-runtime/fixtures/tcp_timestamp.c I
tests/elf-runtime/*                 -
tests/perf/matrix.py                A
tests/perf/test_matrix.py           A
tests/perf/*                        -
tests/apps/*                        -
runtime/cli/command.*               EJ
runtime/cli/embed.*                 VH
runtime/cli/*                       BCDGJLR
runtime/tools/macos-sdk-stubs/*     BG
runtime/tools/wine_smoke.sh         S
runtime/tools/wine_share.sh         S
runtime/tools/check_layout.sh       A
runtime/tools/static_analysis.sh    J
runtime/tools/static_analysis_known.txt J
.clang-tidy                         J
runtime/tools/layout_*              A
runtime/core/snapshot/*             *JMF
runtime/core/audio/*                *JVH
runtime/core/fetch/*                *JF
runtime/core/fs/imagefs*            *JF
runtime/core/util/archive*          *JF
runtime/core/util/inflate*          *JF
runtime/core/task/elf*              *JF
runtime/core/*                      *J
runtime/personality/*               *J
runtime/abi/*                       *J
runtime/arch/*.h                    *J
runtime/arch/x86_64/*               CJLRVX
runtime/arch/emit/*                 AX
runtime/arch/ir/*                   *J
runtime/arch/aarch64/*              BDGIJLX
runtime/arch/aarch32/*              BCDGIJLSVX
runtime/engine/*.h                  *J
runtime/engine/shadow/aarch64*      BDGX
runtime/engine/aot/*                VX
runtime/engine/wasm_jit/*           AX
runtime/host/nommu/paged_space.*    V
runtime/host/nommu/chunk_runs.*     JV
runtime/engine/*                    CJLR
runtime/host/linux/leak_check.*     AJLK
runtime/host/common/offline_net.*   ABEGJLRVH
runtime/host/common/handoff.h       ABEGJLRW
runtime/host/common/*               *J
runtime/host/gles/*                 *J
runtime/host/vulkan/*               *J
runtime/host/virgl/*                EHV
runtime/host/posix/*                ABEGJLR
runtime/host/linux/*                AEJLR
runtime/host/darwin/hv_aarch64*      BGI
runtime/host/darwin/gpu_*           BGI
runtime/host/darwin/instance_shared.* BGI
runtime/host/darwin/instance_jobs.*  BGI
runtime/host/darwin/instance.*       BGI
runtime/host/darwin/guest_primitives.* BGI
runtime/host/darwin/proxy_fs.*      BGI
runtime/host/darwin/rootfs.*        BGI
runtime/host/darwin/*               BG
runtime/host/wasm/*                 VH
runtime/tools/build_wasm.sh         VH
runtime/tools/wasm_sdk.py           VH
runtime/tools/build_guest_wasm_sdk.sh V
runtime/guest/bridge/*              AL
runtime/tools/gen_bridge.py         A
runtime/tools/build_guest_bridge.sh L
runtime/tools/build_android_bridge.sh -
runtime/tools/wasm_objects.py       V
tests/release/*wasm_sdk*            V
tests/release/*distribution.py      V
tests/release/check_snapshot_refs.py V
tests/release/verify_archive.py     L
tests/release/installer.sh          L
install.sh                          L
install.ps1                         -
tests/release/installer.ps1         -
tests/release/macos_cross.sh        A
runtime/tools/build_macos_cross.sh  G
runtime/tools/macho_fat.py          G
runtime/tools/macho_low.py          G
runtime/tools/rcodesign.sh          G
runtime/tools/collect_notices.py    VH
runtime/tools/release_notices.txt   VH
LICENSES/*                          VH
runtime/worker/external_aarch64.*   V
runtime/worker/wasm_*               VH
runtime/embed/web/*                 H
runtime/embed/wisp/cloudflare/*     V
runtime/embed/*                     VH
runtime/third_party/xterm/*         H
runtime/third_party/virglrenderer/* DEGH
runtime/tools/build_web.sh          H
runtime/tools/build_html.py         VH
runtime/tools/oci2html.py           V
runtime/tools/vmia_image.py          V
tests/wasm/*                        V
tests/wisp/*                        V
tests/web/*                         H
runtime/host/win32/snapshot*        CDWSRM
runtime/host/win32/*                CDWS
runtime/worker/linux_*              JLR
runtime/worker/windows_*            CDWS
runtime/worker/cross_elf.*          JLRKXSDG
runtime/worker/cross_guest.*        JLRKXVSDG
runtime/worker/cross_a*_elf.*       JLRKXVSDG
runtime/worker/cross_x86_64_elf.*   BG
runtime/tools/build_linux.sh        LRK
runtime/tools/check_globals.sh      L
runtime/tools/globals.txt           L
runtime/tools/pack_rootfs.py        SMVHF
runtime/tools/snapshot_slim*        V
runtime/tools/trace_report.py       I
runtime/tools/build_windows.sh      CDNSRM
runtime/worker/darwin_*             BG
runtime/worker/ios_*                G
tests/ios/thread_contention.c       G
tests/ios/dispatch.c                G
tests/ios/fusion.c                  G
tests/ios/smoke.c                   G
tests/ios/atomic_pair.c             G
tests/ios/blocks.c                  G
tests/ios/memory.c                  G
tests/ios/bulk.c                    G
tests/ios/scan.c                    G
tests/ios/strcmp.c                  G
tests/ios/loops.c                   G
runtime/tools/build_macos.sh                    BGI
runtime/tools/build_macos_rosetta.sh      G
runtime/display/screen.*            BCJLHS
runtime/display/png.*               BJL
runtime/display/display_headless.*  BJL
runtime/display/gui_linux.*         BJL
runtime/display/gui.*               BCEJLHS
runtime/display/gui_win32.*         CS
runtime/display/display_win32.*     CS
runtime/display/display_wasm.*      BHV
runtime/display/*                   BEJ
tests/gpu/web.*                     H
tests/gpu/test_contents.c           H
tests/gpu/web_restore.*             H
tests/gpu/guest_stream.c           H
tests/gpu/*                         E
tests/core/*.c                      EJX
tests/core/*.h                      EJX
tests/core/*                        EX
tests/android/accounting.c          I
tests/android/xtables.c             I
tests/net/accounting.py             I
tests/net/uplink.c                  I
tests/net/routing.c                 I
tests/net/tcp_memory.c              I
tests/android/internet.c           I
tests/android/test_recording.py     I
tests/android/record_wait.c         I
tests/android/boot_kernel.c         I
tests/android/cold_boot.py          I
tests/android/boot_perf.py          I
tests/android/test_cold_boot.py     I
tests/android/screen.c              LHS
tests/android/run_bridge.sh         -
tests/android/bridge_app/*          -
tests/android/*                     L
tests/cli/*.c                       EJ
tests/cli/*                         E
tests/flaky/*                       ELXU
tests/arch/*                        X
tests/windows/*                     WS
tests/linux/inet_local.c            ILK
tests/linux/net.c                   LN
tests/linux/loopback.c              LN
tests/linux/scope*                  ILS
tests/linux/dlopen.c                LKS
tests/linux/share.c                 LS
tests/linux/big_reservation.c       V
tests/linux/known_failures.sh       LS
tests/linux/chain_owner.c           V
tests/linux/sound.c                 LKVH
tests/linux/compat.c                LV
tests/linux/compat_fuzz.c           LV
tests/linux/audio_file.py           L
tests/linux/fork_after_write.c      V
tests/linux/loop_memory.c           V
tests/linux/rep_strings.c           V
tests/linux/fast_calls.c            V
tests/linux/fsgsbase.c              LV
tests/linux/proc_peers.c            LV
tests/linux/thread_signals.c        LV
tests/linux/isa_*                   LK
tests/linux/*                       LK
tests/leak/*                        K
tests/ubsan/*                       K
tests/fuzz/*                        F
tests/net/*                         LN
examples/coding-agent/*             L
tests/matrix/managed_handoff.py     L
tests/matrix/handoff_soak.py        L
tests/matrix/handoff_bytes*.py      L
tests/matrix/crash_after_commit.py  L
tests/matrix/live_*                L
tests/matrix/counter*               L
runtime/tools/handoff.py            L
tests/migrate/MATRIX.json           AH
tests/migrate/test_migration_matrix.py A
tests/migrate/hosts.sh              L
tests/migrate/*                     M
tests/snapshot-compat/*             R
tests/snapshot-lazy/run_*_qemu.sh   Q
tests/snapshot-lazy/*               Z
runtime/host/esp32/*                Q
runtime/embed/esp32/*               Q
runtime/worker/esp32_*              Q
tests/external/test_stage.py        A
tests/external/matrix.py            AU
tests/external/*                    U
tests/vdebug/*                      L
runtime/tools/vtrace_darwin/*       I
'

# The default level: the letters that the changes since the merge base with CHECK_BASE (default:
# origin/main) call for, committed or not, with the files git does not
# track yet. Sets only, and prints one line that says which letters and for which paths.
choose_by_changes() {
    base_ref=${CHECK_BASE:-origin/main}
    top=$(CDPATH= cd -- "$runtime/.." && pwd)
    if ! base=$(cd "$top" && git merge-base HEAD "$base_ref" 2>/dev/null); then
        only=$quick
        printf 'checks: %s (no merge base with %s; set CHECK_BASE)\n' "$only" "$base_ref"
        return
    fi
    changed=$(cd "$top" && { git diff --name-only "$base" && git ls-files --others --exclude-standard; } | sort -u)
    only= why=
    for path in $changed; do
        letters='*' pattern='(unlisted)'
        # The table's lines are two words each, and its patterns stay patterns.
        set -f
        # shellcheck disable=SC2086
        set -- $scenarios
        set +f
        while [ "$#" -ge 2 ]; do
            # shellcheck disable=SC2254 # the table holds patterns
            case $path in $1) pattern=$1 letters=$2; break ;; esac
            shift 2
        done
        [ "$pattern" != '(unlisted)' ] || pattern=$path
        case $letters in -) continue ;; \**) letters="$quick${letters#\*}" ;; esac
        only="$only$letters"
        case " $why " in *" $pattern "*) ;; *) why="$why $pattern" ;; esac
    done
    only=$(printf '%s' "$only" | fold -w1 | sort -u | tr -d '\n')
    if [ -z "$changed" ]; then
        printf 'checks: none, nothing changed since %s (--all-quick or --full check anyway)\n' "$base_ref"
    else
        printf 'checks: %s, for what changed since %s:%s\n' "${only:-none}" "$base_ref" "$why"
    fi
}

only=
required=
while [ "$#" -gt 0 ]; do
    case "$1" in
        --require) required=$(printf '%s' "$2" | tr -d ', '); shift 2 ;;
        --full) only=$full; shift ;;
        --all-quick) only=$quick; shift ;;
        --only) only=$(printf '%s' "$2" | tr -d ', '); shift 2 ;;
        -h|--help) sed -n '2,/^set -eu/{/^set -eu/!p}' "$0"; exit 0 ;;
        -*) printf 'unknown option: %s\n' "$1" >&2; exit 2 ;;
        *) break ;;
    esac
done
[ -n "$only" ] || choose_by_changes
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    # Gone when every check passed; kept, with every log, when one failed.
    trap 'status=$?; if [ "$status" = 0 ]; then rm -rf "$out"; else printf "logs and outputs of the checks kept in %s\n" "$out"; fi' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)
zig=${ZIG:-zig}
cc=${CC:-cc}
failed=

. "$runtime/tools/sources.sh"
. "$runtime/tools/objects.sh"
objects_init "$runtime"

want() { case "$only" in *"$1"*) return 0 ;; esac; return 1; }
pass() { printf 'check %s: ok\n' "$1"; }
skip() {
    case "$required" in
    *"$1"*) fail "$1" "required here, but it would skip: $2" ;;
    *) printf 'check %s: skipped (%s)\n' "$1" "$2" ;;
    esac
}
fail() { printf 'check %s: FAILED (%s)\n' "$1" "$2"; failed="$failed $1"; }
need_zig() {
    if ! command -v "$zig" >/dev/null 2>&1; then
        fail "$1" "zig not found; set ZIG"
        return 1
    fi
}

# Files that cannot compile in a check yet, with the reason. Each entry is
# "check:path:reason". Remove an entry in the commit that fixes it.
known_failures='
'

known() { # check path -> prints reason or nothing
    printf '%s\n' "$known_failures" | awk -F: -v c="$1" -v p="$2" '$1 == c && $2 == p { sub(/^[^:]*:[^:]*:/, ""); print }'
}

# compile_each CHECK DIR COMMAND... : compiles each of $files separately, many at once and through
# the shared cache of objects (tools/objects.sh), so that one failure does not hide the others;
# known failures are reported but tolerated.
compile_each() {
    check=$1; dir=$2; shift 2
    # shellcheck disable=SC2086 # one path per word; paths contain no spaces
    objects_compile "$dir" "$@" -- $files >/dev/null || :
    errors=0
    for file in $files; do
        rel=${file#"$runtime"/}
        object=$(objects_name "$dir" "$file")
        if [ ! -f "${object%.o}.failed" ]; then
            if [ -n "$(known "$check" "$rel")" ]; then
                printf '  %s: listed as a known failure but compiles now; remove it from known_failures\n' "$rel"
                errors=$((errors + 1))
            fi
        else
            reason=$(known "$check" "$rel")
            if [ -n "$reason" ]; then
                printf '  %s: known failure (%s)\n' "$rel" "$reason"
            else
                printf '  %s: error\n' "$rel"
                sed 's/^/    /' "${object%.o}.log" | head -n 20
                errors=$((errors + 1))
            fi
        fi
    done
    return "$errors"
}

check_A() {
    # The layout first: it needs no compiler.
    if ! sh "$runtime/tools/check_layout.sh" >"$out/A.layout.log" 2>&1; then
        sed 's/^/  /' "$out/A.layout.log"
        fail A "source layout (tools/check_layout.sh)"
        return
    fi
    if ! sh "$runtime/tools/check_workflows.sh" >"$out/A.workflows.log" 2>&1; then
        sed 's/^/  /' "$out/A.workflows.log" | tail -n 40
        fail A "GitHub workflows (tools/check_workflows.sh)"
        return
    fi
    sed 's/^/  /' "$out/A.workflows.log"
    files="$(find "$runtime/core" "$runtime/personality" -type f -name '*.c' | LC_ALL=C sort) $(runtime_sources "$runtime" host-linux)"
    # core/fetch includes Mbed TLS through the [fetch] section's include path.
    # shellcheck disable=SC2046 # "-I DIR" pairs; paths contain no spaces
    if ! compile_each A "$out/A" "$cc" -std=c11 -D_GNU_SOURCE -O1 -Wall -Wextra -Werror -I "$runtime" \
            $(runtime_cflags "$runtime" host-linux fetch); then
        fail A "core/ does not compile on Linux"
        return
    fi
    if ! command -v python3 >/dev/null 2>&1; then
        printf '  %s\n' 'gen_bridge.py --check, tests/results, test_baseline.py, tests/perf/test_matrix.py, tests/external/test_stage.py, runner_policy.py, test_changelog.py, test_home.py, test_migration_matrix.py: skipped (no python3)'
    elif ! { python3 "$runtime/../tests/results/test_results.py" &&
             python3 "$runtime/../tests/elf-runtime/test_baseline.py" &&
             python3 "$runtime/../tests/perf/test_matrix.py" &&
             python3 "$runtime/../tests/external/test_stage.py"; } >"$out/A.results.log" 2>&1; then
        sed 's/^/  /' "$out/A.results.log" | tail -n 40
        fail A "results' unit tests (tests/results/test_results.py, tests/elf-runtime/test_baseline.py, tests/perf/test_matrix.py, tests/external/test_stage.py)"
        return
    elif ! { python3 "$runtime/../tests/release/runner_policy.py" &&
             python3 "$runtime/../tests/release/test_changelog.py"; } >"$out/A.release.log" 2>&1; then
        sed 's/^/  /' "$out/A.release.log" | tail -n 40
        fail A "the runners' hook or the release notes (tests/release/runner_policy.py, tests/release/test_changelog.py)"
        return
    fi
    if command -v python3 >/dev/null 2>&1 &&
            ! python3 "$runtime/tools/gen_bridge.py" --check >"$out/A.bridge.log" 2>&1; then
        sed 's/^/  /' "$out/A.bridge.log" | tail -n 40
        fail A "the native bridge's generated files (tools/gen_bridge.py)"
        return
    fi
    if command -v python3 >/dev/null 2>&1 &&
            ! python3 "$runtime/../tests/website/test_home.py" >"$out/A.website.log" 2>&1; then
        sed 's/^/  /' "$out/A.website.log" | tail -n 40
        fail A "the wisp.me homepage (tests/website/test_home.py)"
        return
    fi
    if command -v python3 >/dev/null 2>&1 &&
            ! python3 "$runtime/../tests/migrate/test_migration_matrix.py" >"$out/A.migration.log" 2>&1; then
        sed 's/^/  /' "$out/A.migration.log" | tail -n 40
        fail A "the migration matrix against its tests (tests/migrate/test_migration_matrix.py)"
        return
    fi
    if command -v python3 >/dev/null 2>&1 &&
            [ -f "$runtime/../tests/metal_vk_diff/shaders.metallib.gz" ] &&
            ! CC="$cc" python3 "$runtime/../tests/metal_vk_diff/verify_spirv.py" --route a >"$out/A.spirv.log" 2>&1; then
        sed 's/^/  /' "$out/A.spirv.log" | tail -n 40
        fail A "AIR->SPIR-V structural & golden-hash gate (tests/metal_vk_diff/verify_spirv.py)"
        return
    fi
    pass A
}

check_B() {
    need_zig B || return 0
    # The AArch64 vmia: the x86-64 one, which shares its Darwin files, is G's.
    darwin_files=$(runtime_target_sources "$runtime" darwin-vmia) || {
        fail B "macOS source manifest"
        return
    }
    files=$(
        printf '%s\n' "$darwin_files"
        find "$runtime/core" "$runtime/personality" "$runtime/display" -type f -name '*.c'
    )
    # display/'s Windows display includes <windows.h>: the Windows builds (C) compile it, not macOS.
    win32_files=$(runtime_sources "$runtime" display-win32) || {
        fail B "display-win32 source manifest"
        return
    }
    files=$(printf '%s\n' "$files" | LC_ALL=C sort -u | grep -vxF "$win32_files")
    # shellcheck disable=SC2046
    set -- "$zig" cc -target aarch64-macos -std=c11 -O2 -Wall -Wextra -Werror -I "$runtime" \
        $(runtime_target_cflags "$runtime" darwin-vmia)
    if [ -n "${MACOS_SDK:-}" ]; then
        set -- "$@" -isysroot "$MACOS_SDK" -isystem "$MACOS_SDK/usr/include"
    else
        set -- "$@" -isystem "$runtime/tools/macos-sdk-stubs"
    fi
    if compile_each B "$out/B" "$@"; then pass B; else fail B "macOS objects"; fi
}

check_G() {
    need_zig G || return 0
    mkdir -p "$out/G"
    if [ -n "${MACOS_SDK:-}" ]; then
        set -- -isysroot "$MACOS_SDK" -isystem "$MACOS_SDK/usr/include"
    else
        set -- -isystem "$runtime/tools/macos-sdk-stubs"
    fi
    g_failed=
    # zig has no macOS SDK to link the system's libraries with: their symbols are the only ones of
    # the system that may be undefined (`xcrun clang` links them in build_macos.sh). They are those
    # of CoreFoundation and CFNetwork (CF, kCF, and __CFConstantStringClassReference of CFSTR),
    # CoreGraphics and ImageIO (CG), Security (Sec), IOKit and IOSurface (IO, kIO), and the
    # Objective-C runtime, libobjc (objc_, sel_), which host/darwin/gles_eagl.c calls.
    frameworks='^_*k\{0,1\}\(CF\|CG\|Sec\|IO\)\|^\(objc\|sel\)_'
    # The Objective-C units (display-cocoa, darwin-metal) need the SDK's Foundation, Cocoa and Metal
    # to compile; build_macos.sh and build_macos_rosetta.sh link them beside the C files. What they
    # define at file scope may be undefined here too, and nothing else of VMIA.
    # shellcheck disable=SC2046 # one path per word; paths contain no spaces
    sed -n -e '/^static[^A-Za-z0-9_]/d' -e '/^typedef[^A-Za-z0-9_]/d' -e '/^extern[^A-Za-z0-9_]/d' \
        -e 's/^[A-Za-z_][A-Za-z0-9_ *]*[ *]\([A-Za-z_][A-Za-z0-9_]*\) *[(=].*/\1/p' \
        $(runtime_sources "$runtime" display-cocoa darwin-metal) | LC_ALL=C sort -u >"$out/G/objc-defined"
    files=$(runtime_target_sources "$runtime" darwin-vmia)
    cflags=$(runtime_target_cflags "$runtime" darwin-vmia)
    log="$out/G/vmia.log"
    # shellcheck disable=SC2086 # word lists; paths contain no spaces
    "$zig" cc -target aarch64-macos -O2 -Wall -Wextra -Werror -I "$runtime" "$@" $cflags $files \
        -o "$out/G/vmia" >"$log" 2>&1 || true
    sed -n 's/.*undefined symbol: _\{0,1\}\([A-Za-z0-9_]*\).*/\1/p' "$log" | grep -v "$frameworks" |
        LC_ALL=C sort -u >"$out/G/vmia-undefined"
    missing=$(LC_ALL=C comm -23 "$out/G/vmia-undefined" "$out/G/objc-defined")
    other=$(grep 'error:' "$log" | grep -v 'undefined symbol' || true)
    if [ -n "$missing$other" ]; then
        printf '%s\n' $missing "$other" | sed 's/^/    /' | tail -n 30
        g_failed="$g_failed vmia"
    fi
    # The x86-64 vmia that Rosetta runs, its assembly with it, the same way.
    files=$(runtime_target_sources "$runtime" darwin-x86_64-vmia)
    cflags=$(runtime_target_cflags "$runtime" darwin-x86_64-vmia)
    log="$out/G/x86_64-vmia.log"
    # shellcheck disable=SC2086
    "$zig" cc -target x86_64-macos -O2 -Wall -Wextra -Werror -I "$runtime" "$@" $cflags $files \
        -Wl,-headerpad,0x1000 -o "$out/G/x86_64-vmia" >"$log" 2>&1 || true
    sed -n 's/.*undefined symbol: _\{0,1\}\([A-Za-z0-9_]*\).*/\1/p' "$log" | grep -v "$frameworks" |
        LC_ALL=C sort -u >"$out/G/undefined"
    missing=$(LC_ALL=C comm -23 "$out/G/undefined" "$out/G/objc-defined")
    other=$(grep 'error:' "$log" | grep -v 'undefined symbol' || true)
    if [ -n "$missing$other" ]; then
        printf '%s\n' $missing "$other" | sed 's/^/    /' | tail -n 30
        g_failed="$g_failed x86_64-vmia"
    fi
    check_ios "$frameworks" "$@" || g_failed="$g_failed ios-worker"
    # The release archive's universal vmia (tools/build_macos_cross.sh): its two slices, each with
    # no Objective-C and the frameworks linked through the .tbd stubs, so a symbol missing from one
    # fails here, joined by tools/macho_fat.py; llvm-lipo, where there is one, reads the result
    # back. Unsigned: rcodesign is the release's (refactor/51-release.md). Its x86_64 slice is laid out
    # for a guest's low addresses by tools/macho_low.py, which fails the build when the result does
    # not have the layout or its rebases and binds name other segments than before.
    if ! ZIG="$zig" sh "$runtime/tools/build_macos_cross.sh" "$out/G/cross" --no-sign >"$out/G/cross.log" 2>&1; then
        sed 's/^/    /' "$out/G/cross.log" | tail -n 30
        g_failed="$g_failed cross-vmia"
    elif [ "$(python3 "$runtime/tools/macho_fat.py" --archs "$out/G/cross/vmia" 2>&1)" != 'x86_64 arm64' ] ||
            [ "$(python3 "$runtime/tools/macho_fat.py" --archs \
                "$out/G/cross/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker" 2>&1)" != arm64 ]; then
        printf '    %s\n' "the universal vmia is not x86_64 and arm64, or its worker not arm64 alone"
        g_failed="$g_failed cross-vmia-universal"
    else
        lipo=$(command -v llvm-lipo || command -v llvm-lipo-18 || true)
        if [ -z "$lipo" ]; then
            printf '  %s\n' 'G: universal vmia not read back by llvm-lipo (not installed)'
        elif ! "$lipo" "$out/G/cross/vmia" -verify_arch x86_64 arm64; then
            g_failed="$g_failed cross-vmia-lipo"
        fi
    fi
    if [ -z "$g_failed" ]; then pass G; else fail G "Darwin link:$g_failed"; fi
}

# The iOS worker (target ios-aarch64-worker, refactor/06-hosts.md section 6.4), part of G. zig ships
# no iOS SDK: every file is compiled for aarch64-ios 18.0 (refactor/06-hosts.md section 6.4) against
# the Darwin headers zig ships for macOS (which carry the iOS availability of each declaration, so
# what iOS 18.0 lacks fails to compile), or against IOS_SDK when it is set, and archived into the
# static library an app links. zig has no iOS libSystem to link with, so the same files are also
# linked for aarch64-macos with a caller of every call of worker/ios_aarch64.h: nothing the library
# calls is missing from the runtime.
# Arguments: the pattern of the system's symbols that may be undefined, then the SDK options
# check_G uses for macOS.
check_ios() {
    frameworks=$1
    shift
    dir="$out/G/ios"
    mkdir -p "$dir"
    # The simulator harness checks callback order and exit status.
    "$zig" cc -target aarch64-macos -std=c11 -O2 -Wall -Wextra -Werror -I "$runtime" "$@" \
        -c "$runtime/../tests/ios/smoke.c" -o "$dir/ios_smoke.o" || return 1
    # live-ios-sim runs the same guests inside the threaded worker.
    for probe in thread_contention dispatch fusion atomic_pair blocks memory bulk scan strcmp loops; do
        "$zig" cc -target aarch64-linux-musl -mcpu=baseline -mno-outline-atomics -O2 -static -pthread \
            -Wall -Wextra -Werror -Wl,-z,max-page-size=16384 "$runtime/../tests/ios/$probe.c" \
            -o "$dir/$probe" || return 1
    done
    if [ "$(uname -s)-$(uname -m)" = Linux-aarch64 ]; then
        for probe in thread_contention dispatch fusion atomic_pair blocks memory bulk scan strcmp loops; do
            "$dir/$probe" || return 1
        done
    else
        echo "    SKIP native thread and no-JIT tests (needs Linux AArch64)"
    fi
    files=$(runtime_target_sources "$runtime" ios-aarch64-worker)
    cflags=$(runtime_target_cflags "$runtime" ios-aarch64-worker)
    if [ -n "${IOS_SDK:-}" ]; then
        sdk="-isysroot $IOS_SDK"
    else
        zig_lib=$("$zig" env | sed -n 's/.*lib_dir"\{0,1\} *[=:] *"\([^"]*\)".*/\1/p')
        # zig 0.15 keeps the Darwin headers in any-macos-any; later releases name it any-darwin-any.
        darwin=
        for name in any-macos-any any-darwin-any; do
            if [ -d "$zig_lib/libc/include/$name" ]; then darwin="$zig_lib/libc/include/$name"; break; fi
        done
        if [ -z "$darwin" ]; then
            echo "    no Darwin headers under $zig_lib/libc/include"
            return 1
        fi
        sdk="-isystem $darwin -isystem $runtime/tools/macos-sdk-stubs"
    fi
    # shellcheck disable=SC2086 # word lists; paths contain no spaces
    if ! objects=$(objects_compile "$dir" "$zig" cc -target aarch64-ios.18.0 -std=c11 -O2 -Wall -Wextra -Werror \
            -I "$runtime" $sdk $cflags -- $files); then
        # shellcheck disable=SC2086
        objects_failed "$dir" $files | tail -n 30
        return 1
    fi
    rm -f "$dir/libvmia-ios.a"
    # shellcheck disable=SC2086
    if ! "$zig" ar rcs "$dir/libvmia-ios.a" $objects >"$dir/ar.log" 2>&1; then
        sed 's/^/    /' "$dir/ar.log" | tail -n 10
        return 1
    fi
    cat >"$dir/shell.c" <<'EOF'
#include "worker/ios_aarch64.h"
static void output(void *context, int stream, const void *data, size_t size) {
    (void)context, (void)stream, (void)data, (void)size;
}
static void exited(void *context, int status) { (void)context, (void)status; }
int main(void) {
    RunSpec spec = {0};
    VmiaIosCallbacks callbacks = {.output = output, .exited = exited};
    VmiaIosInstance *instance;
    char message[256];
    if (vmia_ios_start(&spec, &callbacks, &instance, message, sizeof(message))) return 125;
    int status = 0;
    vmia_ios_write(instance, "", 0);
    vmia_ios_close_input(instance);
    vmia_ios_set_terminal_size(instance, 24, 80);
    vmia_ios_signal(instance, 2);
    vmia_ios_stop(instance);
    vmia_ios_wait(instance, &status);
    return status;
}
EOF
    # As for vmia, only the system's symbols may be undefined: zig has no SDK to link them with.
    # shellcheck disable=SC2086
    "$zig" cc -target aarch64-macos -O2 -Wall -Wextra -Werror -I "$runtime" "$@" $cflags $files "$dir/shell.c" \
        -o "$dir/link-probe" >"$dir/link.log" 2>&1 || true
    missing=$(sed -n 's/.*undefined symbol: _\{0,1\}\([A-Za-z0-9_]*\).*/\1/p' "$dir/link.log" |
        grep -v "$frameworks" | LC_ALL=C sort -u || true)
    other=$(grep 'error:' "$dir/link.log" | grep -v 'undefined symbol' || true)
    if [ -n "$missing$other" ]; then
        printf '%s\n' $missing "$other" | sed 's/^/    /' | tail -n 30
        return 1
    fi
}

check_C() {
    need_zig C || return 0
    if sh "$runtime/tools/build_windows.sh" "$out/C" --zig "$zig" >"$out/C.log" 2>&1; then
        pass C
    else
        sed 's/^/    /' "$out/C.log" | tail -n 30
        fail C "Windows x64 worker"
    fi
}

check_D() {
    need_zig D || return 0
    if sh "$runtime/tools/build_windows.sh" "$out/D" --arch aarch64 --zig "$zig" >"$out/D.log" 2>&1; then
        pass D
    else
        sed 's/^/    /' "$out/D.log" | tail -n 30
        fail D "Windows ARM64 worker"
    fi
}

check_wasm_sdk() {
    if ! command -v npm >/dev/null || ! node -e 'process.exit(parseInt(process.versions.node, 10) < 22 ? 1 : 0)' 2>/dev/null; then
        printf '%s\n' 'wasm: no Node 22+ or npm, skipped SDK install and execution'
        return 0
    fi
    ZIG="$zig" sh "$runtime/../tests/release/build_wasm_sdk.sh" dev "$out/V-sdk" &&
        ZIG="$zig" sh "$runtime/../tests/release/wasm_sdk.sh" dev "$out/V-sdk/vmia-runtime.tar.gz"
}

# Runs one step of a check with its output appended to LOG; a step that fails says which it was and
# its status in LOG, so a step that dies without a word (a signal, a limit on tasks) is still named.
check_step() {
    step_log=$1 step_name=$2
    shift 2
    "$@" >>"$step_log" 2>&1 && return 0
    step_status=$?
    printf '%s\n' "step $step_name failed with status $step_status" >>"$step_log"
    return "$step_status"
}

check_V() {
    need_zig V || return 0
    : >"$out/V.log"
    if check_step "$out/V.log" distribution python3 "$runtime/../tests/release/test_distribution.py" &&
        check_step "$out/V.log" external env ZIG="$zig" sh "$runtime/../tests/wasm/linux/build.sh" "$out/V-external" &&
        check_step "$out/V.log" run env ZIG="$zig" sh "$runtime/../tests/wasm/run.sh" "$out/V" &&
        check_step "$out/V.log" ir_diff env ZIG="$zig" sh "$runtime/../tests/wasm/ir_diff.sh" "$out/V-ir" &&
        check_step "$out/V.log" sdk check_wasm_sdk; then
        # What did not run says so in the verdict: each check a step skipped, and why (not one
        # that passed, as 'wasm: no program ok').
        grep -E '^(wasm|ir_diff): (no |.*skipped)' "$out/V.log" | grep -v ' ok$' | sed 's/^/    /' || :
        pass V
    else
        # A failed case's lines may be far above the end: those of the guests' checks that did not
        # end in ok (each prints "wasm: NAME ok" when it passed), then the end of the log.
        grep -E '^(wasm|wisp|ir_wasm_diff|step) |Error|FAILED' "$out/V.log" | grep -v ' ok$' | sed 's/^/    /' | tail -n 30
        printf '%s\n' '    ...'
        sed 's/^/    /' "$out/V.log" | tail -n 15
        fail V "vmia.wasm"
    fi
}

check_H() {
    need_zig H || return 0
    if ZIG="$zig" sh "$runtime/../tests/web/run.sh" "$out/H" >"$out/H.log" 2>&1; then
        # A run that skipped says so in its verdict: the page was not tried.
        reason=$(sed -n 's/^web: \(.*\): skipped$/\1/p' "$out/H.log" | head -n 1)
        if [ -n "$reason" ]; then
            skip H "$reason"
            return 0
        fi
        grep -E '^web: [a-z]+: ([0-9]|skipped:)|^web: .*(screenshot|aot: workload)|^home: [a-z].*px: ' "$out/H.log" | sed 's/^/    /' || :
        pass H
    else
        sed 's/^/    /' "$out/H.log" | tail -n 30
        fail H "browser page"
    fi
}

# The descriptor table's test links from its own section of sources.txt ([fd-table-test]), as main's
# platform probes build it: a file the section misses is found here, before the merge.
check_fd_table_section() {
    if [ "$(uname -s)" != Linux ] || ! command -v python3 >/dev/null 2>&1; then
        echo '    core.fd-table: skipped (Linux with python3)'
        return 0
    fi
    CC="$cc" python3 "$runtime/../tests/elf-runtime/suite.py" --backend linux-native --case core.fd-table |
        sed 's/^/    /' >"$out/E/fd-table.log"
    grep -q '^    1/1 passed' "$out/E/fd-table.log" || { cat "$out/E/fd-table.log"; return 1; }
}

# The renderer is built for the host here and nowhere else: no GPU, a GL that writes down its draws.
check_virgl_ledger() {
    if [ "$(uname -s)" != Linux ]; then
        echo '    tests/gpu: skipped (Linux)'
        return 0
    fi
    CC="$cc" sh "$runtime/../tests/gpu/run.sh" "$out/E/gpu" 1 300 >"$out/E/gpu.log" 2>&1 || { cat "$out/E/gpu.log"; return 1; }
    sed 's/^/    /' "$out/E/gpu.log"
}

check_E() {
    if [ -x "$runtime/../tests/core/run.sh" ] || [ -f "$runtime/../tests/core/run.sh" ]; then
        if CC="$cc" sh "$runtime/../tests/core/run.sh" "$out/E" && CC="$cc" sh "$runtime/../tests/cli/run.sh" "$out/E/cli" &&
                sh "$runtime/../tests/flaky/selftest.sh" "$out/E/flaky" && check_fd_table_section && check_virgl_ledger; then
            pass E
        else
            fail E "core and command line unit tests"
        fi
    else
        fail E "tests/core/run.sh is missing"
    fi
}

check_W() {
    need_zig W || return 0
    if ZIG="$zig" sh "$runtime/../tests/windows/run.sh" --build-only "$out/W" >"$out/W.log" 2>&1; then
        pass W
    else
        sed 's/^/    /' "$out/W.log" | tail -n 30
        fail W "Windows host layer tests"
    fi
}

# The AArch32 front end of the IR against an ARM CPU, qemu-arm's (tests/arch/arm/run.sh).
check_arm_ir() {
    if ZIG="$zig" sh "$runtime/../tests/arch/arm/run.sh" >"$out/X/arm.log" 2>&1; then
        tail -n 1 "$out/X/arm.log" | sed 's/^/    /'
    else
        grep -vE '^ *[0-9]+ .*compared' "$out/X/arm.log" | tail -n 40 | sed 's/^/    /'
        grep FAILED "$out/X/arm.log" | sed 's/^/    /'
        return 1
    fi
}

check_X() {
    case $(uname -s)-$(uname -m) in
    Linux-x86_64)
        if CC="$cc" sh "$runtime/../tests/arch/run.sh" x86_64 "$out/X/x86_64" &&
            ZIG="$zig" CC="$cc" sh "$runtime/../tests/arch/run.sh" aarch64 "$out/X/aarch64" &&
            ZIG="$zig" CC="$cc" sh "$runtime/../tests/arch/run.sh" aarch32 "$out/X/aarch32" &&
            ZIG="$zig" CC="$cc" sh "$runtime/../tests/arch/host_emit_unified.sh" >"$out/X/host_emit.log" 2>&1 &&
            check_arm_ir; then
            pass X
        else
            [ -f "$out/X/host_emit.log" ] && tail -n 30 "$out/X/host_emit.log" | sed 's/^/    /'
            fail X "translator and host-emit unit tests"
        fi
        ;;
    Linux-aarch64)
        # The aarch64 translator's tests, its guests on this CPU, and its IR against the CPU
        # (tests/arch/aarch64/test_ir_diff.c); the x86-64 ones need an x86-64 host.
        echo "    x86_64 translator tests: skipped (need an x86-64 Linux host)"
        echo "    aarch32 front end against qemu-arm: skipped (it runs the x86-64 IR JIT: needs an x86-64 Linux host)"
        if ZIG="$zig" CC="$cc" sh "$runtime/../tests/arch/run.sh" aarch64 "$out/X/aarch64" &&
            ZIG="$zig" CC="$cc" sh "$runtime/../tests/arch/host_emit_unified.sh" >"$out/X/host_emit.log" 2>&1 &&
            check_arm_ir; then
            pass X
        else
            [ -f "$out/X/host_emit.log" ] && tail -n 30 "$out/X/host_emit.log" | sed 's/^/    /'
            fail X "translator and host-emit unit tests"
        fi
        ;;
    *) skip X "needs an x86-64 or AArch64 Linux host" ;;
    esac
}

# install.sh against a release directory made of L's vmia (refactor/51-release.md): the release
# workflow runs the same test on its own archives.
check_installer() {
    release=$out/L/release
    rm -rf "$release"
    mkdir -p "$release/vmia-linux-x86_64"
    cp "$out/L/vmia" "$release/vmia-linux-x86_64/"
    "$out/L/vmia" --version >"$release/vmia-linux-x86_64/BUILD-INFO"
    line=$(cat "$release/vmia-linux-x86_64/BUILD-INFO")
    tar -C "$release" -czf "$release/vmia-linux-x86_64.tar.gz" vmia-linux-x86_64
    rm -r "$release/vmia-linux-x86_64"
    (cd "$release" && sha256sum vmia-linux-x86_64.tar.gz >SHA256SUMS.txt)
    version=${line#vmia }
    version=${version%% *}
    commit=${line##*(}
    sh "$runtime/../tests/release/installer.sh" "$release" "$version" "${commit%)}"
}

# Check L's steps beside the guests of tests/linux/run.sh, each in one shard of LINUX_TEST_SHARD
# (tests/linux/shard.sh) by its own key, as the guests are by their names.
l_step() { linux_shard_has "$1"; }

check_L() {
    if [ "$(uname -s)-$(uname -m)" = Linux-aarch64 ]; then
        check_L_aarch64
        return
    fi
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip L "needs an x86-64 or AArch64 Linux host"
        return
    fi
    . "$runtime/../tests/linux/shard.sh"
    if ! linux_shard_init 2>"$out/L.shard.log"; then
        sed 's/^/    /' "$out/L.shard.log"
        fail L "LINUX_TEST_SHARD"
        return
    fi
    [ "$linux_shard_count" = 1 ] || echo "    shard $linux_shard_index of $linux_shard_count (LINUX_TEST_SHARD)"
    if need_zig L; then
        if ! ZIG="$zig" CC="$cc" sh "$runtime/../tests/linux/run.sh" "$out/L" >"$out/L.log" 2>&1; then
            sed 's/^/    /' "$out/L.log" | tail -n 40
            fail L "Linux worker guests"
        elif l_step globals && ! sh "$runtime/tools/check_globals.sh" "$out/L/obj" >>"$out/L.log" 2>&1; then
            grep '^check_globals' "$out/L.log" | sed 's/^/    /'
            fail L "the scope of the worker's globals (tools/globals.txt)"
        elif l_step migrate-hosts &&
             ! { rm -rf "$out/L/hosts" && ZIG="$zig" sh "$runtime/../tests/migrate/hosts.sh" prepare "$out/L/hosts" &&
                 sh "$runtime/../tests/migrate/hosts.sh" freeze "$out/L/vmia" "$out/L/hosts" &&
                 sh "$runtime/../tests/migrate/hosts.sh" restore "$out/L/vmia" "$out/L/hosts"; } >"$out/L.hosts.log" 2>&1; then
            sed 's/^/    /' "$out/L.hosts.log" | tail -n 40
            fail L "migration between hosts, by hand (tests/migrate/hosts.sh)"
        elif l_step coding-agent &&
             ! python3 "$runtime/../examples/coding-agent/run.py" all --vmia "$out/L/vmia" >"$out/L.agent.log" 2>&1; then
            sed 's/^/    /' "$out/L.agent.log" | tail -n 40
            fail L "coding agent checkpoint and TCP post-copy"
        elif l_step managed-handoff && ! { mkdir -p "$out/L/managed/usr/bin" &&
                 "$zig" cc -target x86_64-linux-musl -O2 -fPIE -static -pie -Wl,-z,max-page-size=4096 \
                     "$runtime/../tests/matrix/counter.c" -o "$out/L/managed/usr/bin/counter" &&
                 python3 "$runtime/tools/pack_rootfs.py" "$out/L/managed" "$out/L/managed.pack" &&
                 python3 "$runtime/../tests/matrix/handoff_bytes_test.py" "$out/L/managed.pack" &&
                 python3 "$runtime/../tests/matrix/managed_handoff.py" "$out/L/vmia" "$out/L/managed.pack" &&
                 python3 "$runtime/../tests/matrix/handoff_soak.py" "$out/L/vmia" "$out/L/managed.pack" --rounds 2; } \
                 >"$out/L.managed.log" 2>&1; then
            tail -n 40 "$out/L.managed.log"
            fail L "managed snapshot handoff"
        elif l_step installer && ! check_installer >"$out/L.installer.log" 2>&1; then
            tail -n 20 "$out/L.installer.log"
            fail L "the one-line installer, install.sh (tests/release/installer.sh)"
        elif ! l_step vdebug; then
            pass L
        elif [ -z "${VMIA_TEST_ROOTFS:-}" ]; then
            echo "    vdebug: skipped (no VMIA_TEST_ROOTFS)"
            pass L
        else
            vdebug_status=0
            sh "$runtime/../tests/vdebug/run.sh" "$out/L/vmia" "$VMIA_TEST_ROOTFS" "$out/L/vdebug" \
                >"$out/L.vdebug.log" 2>&1 || vdebug_status=$?
            if [ "$vdebug_status" -eq 0 ]; then
                pass L
            elif [ "$vdebug_status" -eq 77 ]; then
                sed 's/^/    /' "$out/L.vdebug.log"
                pass L
            else
                sed 's/^/    /' "$out/L.vdebug.log" | tail -n 40
                fail L "the debugger's server (tests/vdebug/run.sh)"
            fi
        fi
    fi
}

# Check L on a Linux AArch64 host: the Linux AArch64 worker's guests (tests/linux/aarch64.sh).
check_L_aarch64() {
    need_zig L || return 0
    l_status=0
    ZIG="$zig" sh "$runtime/../tests/linux/aarch64.sh" "$out/L" >"$out/L.log" 2>&1 || l_status=$?
    if [ "$l_status" = 0 ]; then
        grep -E '^(alpine|linux-aarch64)' "$out/L.log" | sed 's/^/    /' || :
        pass L
    else
        sed 's/^/    /' "$out/L.log" | tail -n 40
        fail L "Linux AArch64 worker guests"
    fi
}

check_K() {
    leak_cc=${LEAK_CC:-clang}
    probe=$out/K.probe
    mkdir -p "$out/K"
    printf 'int main(void) { return 0; }\n' >"$probe.c"
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip K "needs an x86-64 Linux host"
    elif ! "$leak_cc" -fsanitize=leak "$probe.c" -o "$probe" >/dev/null 2>&1; then
        skip K "$leak_cc has no LeakSanitizer; set LEAK_CC (clang needs its compiler-rt)"
    elif need_zig K; then
        if ! ZIG="$zig" CC="$leak_cc" sh "$runtime/../tests/leak/run.sh" "$out/K" >"$out/K.log" 2>&1; then
            sed 's/^/    /' "$out/K.log" | tail -n 40
            fail K "leaks in the Linux worker"
        elif ! ZIG="$zig" CC="$leak_cc" sh "$runtime/../tests/ubsan/run.sh" "$out/K-ubsan" >"$out/K-ubsan.log" 2>&1; then
            sed 's/^/    /' "$out/K-ubsan.log" | tail -n 40
            fail K "undefined behaviour in the Linux worker"
        else
            pass K
        fi
    fi
}

check_J() {
    status=0
    sh "$runtime/tools/static_analysis.sh" "$out/J" >"$out/J.log" 2>&1 || status=$?
    case $status in
        0)
            sed -n 's/^static analysis: \([0-9]* units\)/    \1/p' "$out/J.log"
            pass J
            ;;
        77) skip J "$(sed -n 's/^static analysis: skipped, //p' "$out/J.log" | head -n 1)" ;;
        1)
            sed 's/^/    /' "$out/J.log" | head -n 80
            fail J "static analysis findings (tools/static_analysis.sh; refactor/55-static-analysis.md)"
            ;;
        *)
            sed 's/^/    /' "$out/J.log" | tail -n 40
            fail J "static analysis did not run (tools/static_analysis.sh)"
            ;;
    esac
}

check_F() {
    mkdir -p "$out/F"
    status=0
    FUZZ_SECONDS="${FUZZ_SECONDS:-30}" sh "$runtime/../tests/fuzz/run.sh" "$out/F" >"$out/F.log" 2>&1 || status=$?
    case $status in
    0) pass F ;;
    77) skip F "$(sed -n 's/^fuzz: skipped: //p' "$out/F.log" | head -n 1)" ;;
    *)
        sed 's/^/    /' "$out/F.log" | tail -n 40
        fail F "the fuzzers found something, or did not build; see $out/F.log"
        ;;
    esac
}

check_S() {
    if ! command -v "${WINE:-wine}" >/dev/null 2>&1; then
        skip S "wine not found; set WINE"
    elif need_zig S; then
        # The Windows host layer tests too (W builds them), among them the instance broker's
        # refusal across instances (tests/windows/test_broker.c).
        wine_command="env -i HOME=$HOME PATH=/usr/bin:/bin WINEPREFIX=${WINEPREFIX:-$out/S/wineprefix} WINEDEBUG=-all $(command -v "${WINE:-wine}")"
        if ZIG="$zig" sh "$runtime/tools/wine_smoke.sh" "$out/S" >"$out/S.log" 2>&1 &&
                ZIG="$zig" WINEPREFIX="${WINEPREFIX:-$out/S/wineprefix}" sh "$runtime/tools/wine_share.sh" "$out/S/share" \
                    >>"$out/S.log" 2>&1 &&
                ZIG="$zig" WINE="$wine_command" sh "$runtime/../tests/windows/run.sh" "$out/S/host" >>"$out/S.log" 2>&1; then
            # Checks that pass now although they are listed are reported, not failed.
            grep 'passes now' "$out/S.log" | sed 's/^/  /' || true
            pass S
        else
            sed 's/^/    /' "$out/S.log" | tail -n 40
            fail S "wine smoke test"
        fi
    fi
}

check_N() {
    if ! command -v "${WINE:-wine}" >/dev/null 2>&1; then
        skip N "wine not found; set WINE"
    elif ! command -v python3 >/dev/null 2>&1; then
        skip N "python3 not found"
    elif need_zig N; then
        if sh "$runtime/tools/build_windows.sh" "$out/N/build" --zig "$zig" --engine-test >"$out/N.log" 2>&1 &&
                ZIG="$zig" sh "$runtime/../tests/net/run.sh" wine "$out/N/build/vmia-engine-test.exe" \
                    "$out/N" >>"$out/N.log" 2>&1; then
            pass N
        else
            sed 's/^/    /' "$out/N.log" | tail -n 40
            fail N "guest sockets under wine"
        fi
    fi
}

check_M() {
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip M "needs an x86-64 Linux host"
    elif ! command -v "${WINE:-wine}" >/dev/null 2>&1; then
        skip M "wine not found; set WINE"
    elif need_zig M; then
        if ZIG="$zig" sh "$runtime/../tests/migrate/run.sh" "$out/M" >"$out/M.log" 2>&1; then
            grep 'skipped' "$out/M.log" | sed 's/^/  /' || true
            pass M
        else
            sed 's/^/    /' "$out/M.log" | tail -n 40
            fail M "snapshots across hosts"
        fi
    fi
}

check_external_suites() {
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        return 0
    fi
    set -- --cell x86_64-linux-native --cell x86_64-linux-worker-shadow
    if command -v "${WINE:-wine}" >/dev/null 2>&1; then
        set -- "$@" --cell x86_64-windows-wine-shadow
    else
        printf '  U: wine not found; the windows-wine cell is skipped\n'
    fi
    # The two suites run side by side, each with a quarter of the CPUs: the build phase can use the other CPUs. Each builds for aarch64 after its x86-64 run.
    u_jobs=$(( ($(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4) + 3) / 4 ))
    suite=$runtime/../tests/elf-runtime/suite.py
    u_failed=
    python3 "$runtime/../tests/external/import.py" --check >"$out/U.log" 2>&1 || u_failed="$u_failed vendored-trees"
    for name in ltp gvisor; do
        (
            python3 "$suite" --suite "$name" --subset smoke "$@" --work "$out/U" --zig "$zig" --jobs "$u_jobs" \
                >"$out/U-$name.log" 2>&1 || echo "$name" >>"$out/U-$name.failed"
            if [ "$name" = gvisor ]; then
                # The guard (gvisor/subsets/guard.txt): about 1200 cases across the syscall families that
                # pass under the Linux worker, against the native run; x86-64 Linux only, no wine.
                python3 "$suite" --suite gvisor --subset guard --cell x86_64-linux-native \
                    --cell x86_64-linux-worker-shadow --work "$out/U" --results "$out/U/results-guard" \
                    --zig "$zig" --jobs "$u_jobs" >"$out/U-guard.log" 2>&1 || echo gvisor-guard >>"$out/U-$name.failed"
                # The root guard (gvisor/subsets/guard-root.txt): the guest as root, so that several
                # users' credentials and ownership are compared with Linux's. The native side runs as
                # root only on a root runner; elsewhere it is the committed oracle/x86_64+root.txt.
                python3 "$suite" --suite gvisor --subset guard-root --cell x86_64-linux-native+root \
                    --cell x86_64-linux-worker-shadow+root --work "$out/U" --results "$out/U/results-guard-root" \
                    --zig "$zig" --jobs "$u_jobs" >"$out/U-guard-root.log" 2>&1 ||
                    echo gvisor-guard-root >>"$out/U-$name.failed"
            fi
            python3 "$suite" --suite "$name" --subset smoke --cell aarch64-linux-native --build-only \
                --work "$out/U" --zig "$zig" --jobs "$u_jobs" >>"$out/U-$name.log" 2>&1 ||
                echo "$name-aarch64" >>"$out/U-$name.failed"
        ) &
    done
    wait
    for name in ltp gvisor; do
        cat "$out/U-$name.log" >>"$out/U.log"
        if [ -f "$out/U-$name.failed" ]; then
            u_failed="$u_failed $(tr '\n' ' ' <"$out/U-$name.failed")"
            rm -f "$out/U-$name.failed"
        fi
    done
    grep -E '^x86_64-[a-z0-9@-]+: [0-9]+/[0-9]+ valid' "$out/U.log" | sed 's/^/  /' || true
    grep -E '^x86_64-[a-z0-9@-]+: [0-9]+/[0-9]+ valid' "$out/U-guard.log" | sed 's/^/  gvisor guard: /' || true
    grep -E '^x86_64-[a-z0-9@+-]+: [0-9]+/[0-9]+ valid' "$out/U-guard-root.log" | sed 's/^/  gvisor root guard: /' || true
    cat "$out/U-guard.log" "$out/U-guard-root.log" >>"$out/U.log"
    if [ -n "$u_failed" ]; then
        sed 's/^/    /' "$out/U.log" | tail -n 40
        printf '  external suites:%s\n' "$u_failed"
        return 1
    fi
}

check_R() {
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip R "needs an x86-64 Linux host"
        return
    fi
    need_zig R || return 0
    # M's workers when M built them (R runs after it), else its own.
    linux=$out/M/linux/vmia windows=$out/M/windows/vmia-engine-test.exe
    if [ ! -x "$linux" ]; then
        linux=$out/R/linux/vmia
        if ! ZIG="$zig" sh "$runtime/tools/build_linux.sh" "$out/R/linux" >"$out/R.log" 2>&1; then
            sed 's/^/    /' "$out/R.log" | tail -n 40
            fail R "Linux worker build"
            return
        fi
    fi
    if ! command -v "${WINE:-wine}" >/dev/null 2>&1; then
        windows=
    elif [ ! -f "$windows" ]; then
        windows=$out/R/windows/vmia-engine-test.exe
        need_zig R || return 0
        if ! sh "$runtime/tools/build_windows.sh" "$out/R/windows" --zig "$zig" --engine-test >>"$out/R.log" 2>&1; then
            sed 's/^/    /' "$out/R.log" | tail -n 40
            fail R "Windows worker build"
            return
        fi
    fi
    if sh "$runtime/../tests/snapshot-compat/run.sh" --linux "$linux" ${windows:+--windows "$windows"} "$out/R" >>"$out/R.log" 2>&1; then
        [ -n "$windows" ] || printf '  tested on the Linux worker only: wine not found; set WINE\n'
        pass R
    else
        sed 's/^/    /' "$out/R.log" | tail -n 40
        fail R "retired snapshot format"
    fi
}

check_darwin_gpu_proxy() {
    # Exercise submission failures even when a real Metal device is unavailable.
    xcrun clang -O2 -Wall -Wextra -Werror -fobjc-arc -I "$runtime" \
        "$runtime/../tests/elf-runtime/fixtures/darwin_metal_schedule.m" \
        -framework Foundation -framework Metal -framework IOKit -framework IOSurface \
        -o "$out/I.metal-schedule" && "$out/I.metal-schedule" || return 1
    gpu_src=$(runtime_target_sources "$runtime" test-darwin-gpu-proxy) &&
    gpu_flags=$(runtime_target_cflags "$runtime" test-darwin-gpu-proxy) &&
    xcrun clang -O2 -Wall -Wextra -Werror -fobjc-arc -I "$runtime" $gpu_flags $gpu_src \
        -framework Foundation -framework Metal -framework IOSurface -o "$out/I.gpu-proxy" &&
    gpu_guest=$(runtime_target_sources "$runtime" test-darwin-gpu-guest) &&
    xcrun clang -O2 -Wall -Wextra -Werror -I "$runtime" "$gpu_guest" \
        -framework CoreFoundation -framework IOKit -o "$out/I.gpu-guest" || return 1
    "$out/I.gpu-proxy" || {
        status=$?
        if [ "$status" = 77 ]; then return 0; fi
        return "$status"
    }
    # Open two independent streams on the same broker, including a fork child.
    "$darwin_vm" run --engine shadow --egress deny --root /:ro \
        /bin/sh -c '"$1" & child=$!; "$1" && wait "$child"' check-gpu "$out/I.gpu-guest" &&
    python3 "$runtime/../tests/elf-runtime/ios_framebuffer.py" "$darwin_vm" --metal-only &&
    python3 "$runtime/../tests/elf-runtime/ios_framebuffer.py" "$darwin_vm" --remote-metal --icon-first &&
    python3 "$runtime/../tests/elf-runtime/ios_framebuffer.py" "$darwin_vm" --remote-metal --icon-first --auto-device
}

check_I() {
    if [ "$(uname -s)" != Darwin ] || [ "$(uname -m)" != arm64 ]; then
        skip I "needs Apple Silicon macOS"
    elif ! command -v lldb >/dev/null 2>&1 || ! command -v python3 >/dev/null 2>&1; then
        skip I "needs LLDB and python3"
    elif CC="$cc" bash "$runtime/tools/vtrace_darwin/test_vtrace_darwin.sh" >"$out/I.log" 2>&1; then
        sed 's/^/    /' "$out/I.log"
        if ! {
            src=$(runtime_target_sources "$runtime" test-darwin-sha256) &&
            cflags=$(runtime_target_cflags "$runtime" test-darwin-sha256) &&
            xcrun clang -O2 -Wall -Wextra -Werror -I "$runtime" $cflags $src -o "$out/I.sha256" &&
            "$out/I.sha256"
        } >"$out/I.sha256.log" 2>&1; then
            tail -n 20 "$out/I.sha256.log"
            fail I "Darwin SHA-256 page hashes"
            return
        fi
        printf '%s\n' '    Darwin SHA-256 page hashes match the portable implementation'
        if ! xcrun clang -Wall -Wextra -Werror -O2 -I "$runtime" \
            "$runtime/../tests/elf-runtime/fixtures/darwin_gui_qos.c" -o "$out/I.gui-qos" || ! "$out/I.gui-qos"; then
            fail I "Darwin host GUI child scheduling"
            return
        fi
        printf '%s\n' '    Darwin host GUI child scheduling: passed'
        volume_test=$out/I.volume-attrs
        darwin_vm=$out/I.worker/vmia
        if ! {
            xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/elf-runtime/fixtures/darwin_volume_attrs.c" -framework CoreFoundation -o "$volume_test" &&
            volume_native=$(mktemp -d "$out/volume-native.XXXXXX") &&
            "$volume_test" "$(cd "$volume_native" && pwd -P)" &&
            "$volume_test" --bulk-ids &&
            sh -n "$runtime/../tests/elf-runtime/darwin_boot_storage.sh" &&
            xcrun clang -arch arm64 -Wall -Wextra -Werror -fsyntax-only "$runtime/../tests/elf-runtime/fixtures/darwin_disk_description.c" &&
            sh -n "$runtime/../tests/elf-runtime/darwin_finder_paths.sh" &&
            xcrun clang -arch arm64 -Wall -Wextra -Werror -fsyntax-only "$runtime/../tests/elf-runtime/fixtures/darwin_finder_paths.c" &&
            sh -n "$runtime/../tests/elf-runtime/darwin_abi_smoke.sh" &&
            python3 -B "$runtime/../tests/elf-runtime/test_darwin_desktop.py" &&
            src=$(runtime_target_sources "$runtime" test-darwin-worker-stdio) &&
            cflags=$(runtime_target_cflags "$runtime" test-darwin-worker-stdio) &&
            xcrun clang -arch arm64 -O2 -Wall -Wextra -Werror -I "$runtime" $cflags $src -o "$out/I.worker-stdio" &&
            "$out/I.worker-stdio" &&
            xcrun clang -arch arm64 -O2 -Wall -Wextra -Werror -fsyntax-only \
                "$runtime/../tests/elf-runtime/fixtures/darwin_featureflags_shm.c" &&
            sh "$runtime/tools/build_macos.sh" "$out/I.worker" &&
            src=$(runtime_target_sources "$runtime" test-darwin-calendar) &&
            cflags=$(runtime_target_cflags "$runtime" test-darwin-calendar) &&
            xcrun clang -arch arm64 -O1 -Wall -Wextra -Werror -I "$runtime" $cflags -Wl,-dead_strip $src -o "$out/I.calendar" &&
            "$out/I.calendar" &&
            src=$(runtime_target_sources "$runtime" test-darwin-vp-store) &&
            cflags=$(runtime_target_cflags "$runtime" test-darwin-vp-store) &&
            xcrun clang -arch arm64 -O2 -Wall -Wextra -Werror -I "$runtime" $cflags $src -o "$out/I.vp-store" &&
            sh "$runtime/../tests/elf-runtime/darwin_boot_identity.sh" "$darwin_vm" "$out/I.vp-store" &&
            store_tmp=$(mktemp -d "$out/vp-store.XXXXXX") &&
            mkdir "$store_tmp/first" "$store_tmp/second" &&
            "$out/I.vp-store" "$store_tmp/first" "$store_tmp/second" &&
            xcrun clang -arch arm64 -O2 -Wall -Wextra -Werror "$runtime/../tests/elf-runtime/fixtures/darwin_mach_destination.c" \
                -framework IOKit -o "$out/I.mach-destination" &&
            "$out/I.mach-destination" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$out/I.mach-destination" &&
            (ulimit -c 0
             report_status=0
             "$darwin_vm" run --engine shadow --egress deny --root /:ro --debug darwin-diag-stderr \
                 "$out/I.mach-destination" --report >"$out/I.mach-report" 2>&1 || report_status=$?
             [ "$report_status" = 133 ] &&
             grep -Fq 'MACH_SEND_MISSING count=6 dest=0xffffffff id=0x30000000 options=0x500040011' "$out/I.mach-report" &&
             grep -Fq 'IOKIT_NO_MATCH class=VMIAAbsentService count=2' "$out/I.mach-report") &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$volume_test" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$volume_test" --mount-ids &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$volume_test" --bulk-ids &&
            xcrun clang -arch arm64 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations "$runtime/../tests/elf-runtime/fixtures/darwin_iokit_child.c" \
                -framework IOKit -framework CoreFoundation -framework IOSurface -o "$out/I.iokit" &&
            "$out/I.iokit" --registry &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$out/I.iokit" --registry &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$out/I.iokit" --vp-clients &&
            id_first=$("$darwin_vm" run --engine shadow --egress deny --root /:ro "$out/I.iokit" --identity) &&
            id_second=$("$darwin_vm" run --engine shadow --egress deny --root /:ro "$out/I.iokit" --identity) &&
            test "${id_first% *}" != "${id_second% *}" &&
            test "${id_first#* }" != "${id_second#* }" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$out/I.iokit" --storage &&
            volume_upper=$(mktemp -d "$out/volume-upper.XXXXXX") &&
            mkdir -p "$volume_upper/System" "$volume_upper/Users/vmia/Desktop" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --upper "$volume_upper" "$volume_test" --mount-ids &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --upper "$volume_upper" "$volume_test" --bulk-ids &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --upper "$volume_upper" "$volume_test" --measure-mounts &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --upper "$volume_upper" "$volume_test" --bookmark-volume &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --upper "$volume_upper" "$volume_test" --measure-bookmarks &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --upper "$volume_upper" "$volume_test" /Users/vmia/Desktop &&
            preboot=/System/Volumes/Preboot &&
            if [ -d "$preboot/Cryptexes" ]; then
                "$volume_test" --descendant "$preboot/Cryptexes" "$preboot" &&
                "$darwin_vm" run --engine shadow --egress deny --root /:ro --upper "$volume_upper" \
                    "$volume_test" --descendant "$preboot/Cryptexes" "$preboot"
            fi &&
            mkdir -p "$volume_upper/System/Volumes" &&
            touch "$volume_upper/System/Volumes/.wh.VM" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --upper "$volume_upper" "$volume_test" --hidden-volume &&
            python3 "$runtime/../tests/elf-runtime/darwin_overlay_refresh.py" "$darwin_vm" "$volume_test" &&
            merged=$(mktemp -d "$out/volume-merged.XXXXXX") &&
            mkdir -p "$merged/upper/System/Library/cross" "$merged/upper/usr/bin" "$merged/upper/bin" "$merged/mount/dir" &&
            touch "$merged/upper/bin/.wh.ls" "$merged/upper/usr/bin/.wh..wh..opq" "$merged/upper/usr/bin/upper-only" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --upper "$merged/upper" \
                -v "$merged/mount:/System/Library/cross:ro" "$volume_test" --merged &&
            mkdir -p "$merged/upper/locked" "$merged/upper/public" &&
            chmod 700 "$merged/upper/locked" &&
            chmod 755 "$merged/upper" "$merged/upper/public" &&
            touch "$merged/upper/locked/child" "$merged/upper/public/child" &&
            cp "$volume_test" "$merged/upper/volume-test" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --upper "$merged/upper" \
                --user 0:0 /volume-test --set-owner &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --upper "$merged/upper" \
                --user 12345:12345 /volume-test --permissions
        } >"$out/I.volume.log" 2>&1; then
            sed 's/^/    /' "$out/I.volume.log" | tail -n 40
            fail I "Darwin VFS volume attributes"
            return
        fi
        printf '%s\n' '    Darwin VFS volume attributes: passed on macOS and Shadow'
        if ! {
            xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/perf/darwin_ipc.c" -o "$out/I.ipc" &&
            "$out/I.ipc" --check >"$out/I.ipc.native" &&
            ipc_dir=$(mktemp -d "$out/mach.XXXXXX") &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --record "$ipc_dir/trace" "$out/I.ipc" --check >"$out/I.ipc.shadow" &&
            cmp "$out/I.ipc.native" "$out/I.ipc.shadow" &&
            "$darwin_vm" trace timeline "$ipc_dir/trace" --kind mach --json |
                python3 -B "$runtime/../tests/perf/test_darwin_mach_rpc.py" --timeline
        } >"$out/I.ipc.log" 2>&1; then
            tail -n 40 "$out/I.ipc.log"
            fail I "Darwin Mach IPC and pipe handoffs"
            return
        fi
        sed 's/^/    /' "$out/I.ipc.shadow"
        if ! check_darwin_gpu_proxy >"$out/I.gpu-proxy.log" 2>&1; then
            sed 's/^/    /' "$out/I.gpu-proxy.log" | tail -n 40
            fail I "Darwin GPU proxy"
            return
        fi
        sed 's/^/    /' "$out/I.gpu-proxy.log"
        if ! python3 -B "$runtime/../tests/android/test_cold_boot.py"; then
            fail I "Android cold boot evidence"
            return
        fi
        if command -v zig >/dev/null 2>&1; then
            if ! zig cc -target aarch64-linux-musl -std=gnu11 -Wall -Wextra -Werror -c -o "$out/I.internet.o" \
                "$runtime/../tests/android/internet.c"; then
                fail I "Android Internet probe"
                return
            fi
            if ! python3 "$runtime/../tests/net/accounting.py" "$darwin_vm"; then
                fail I "guest socket accounting"
                return
            fi
            if ! sh "$runtime/../tests/elf-runtime/darwin_abi_smoke.sh" "$darwin_vm" "$out/I.shm" shm; then
                fail I "Darwin POSIX shared memory"
                return
            fi
            if ! sh "$runtime/../tests/elf-runtime/darwin_abi_smoke.sh" "$darwin_vm" "$out/I.notify" notify; then
                fail I "Darwin notification check tokens and Mach port delivery"
                return
            fi
            if ! python3 "$runtime/../tests/android/test_recording.py" "$darwin_vm"; then
                fail I "VMIA recording on HV"
                return
            fi
        else
            printf '%s\n' '    Darwin shared memory, notification and HV recording tests skipped (need zig)'
        fi
        if ! python3 -B "$runtime/../tests/elf-runtime/test_darwin_hid_click.py" "$darwin_vm"; then
            fail I "Darwin viewer click delivery"
            return
        fi
        if ! xcrun swiftc -parse-as-library -O -warnings-as-errors \
                "$runtime/../tests/elf-runtime/fixtures/ios_metal_async.swift" -o "$out/I.icon-continuation" ||
           ! "$out/I.icon-continuation"; then
            fail I "Swift icon continuation delivery"
            return
        fi
        if ! python3 -B "$runtime/../tests/elf-runtime/ios_framebuffer.py" "$darwin_vm" --swift-delivery; then
            fail I "Simulator Swift continuation delivery and row redraw"
            return
        fi
        if ! python3 -B "$runtime/../tests/elf-runtime/test_ios_icon_agent.py"; then
            fail I "iOS icon service lifecycle"
            return
        fi
        if ! python3 -B "$runtime/../tests/elf-runtime/test_ios_navigation.py"; then
            fail I "iOS Settings navigation captures"
            return
        fi
        if ! python3 -B "$runtime/../tests/elf-runtime/ios_framebuffer.py" "$darwin_vm" --hid-only; then
            fail I "iOS Settings viewport and edge swipe"
            return
        fi
        if ! python3 "$runtime/../tests/elf-runtime/ios_framebuffer.py" "$darwin_vm"; then
            fail I "iOS Simulator framebuffer"
            return
        fi
        for probe in dispatch-read task-threads cs-identity sandbox-path mincore; do
            if ! {
                src=$(runtime_target_sources "$runtime" "test-darwin-$probe") &&
                xcrun clang -Wall -Wextra -Werror -O2 "$src" -o "$out/I.$probe" &&
                "$out/I.$probe" >"$out/I.$probe.native" &&
                "$darwin_vm" run --engine shadow --egress deny --root /:ro "$out/I.$probe" guest >"$out/I.$probe.shadow" &&
                cmp "$out/I.$probe.native" "$out/I.$probe.shadow" &&
                ! grep -q 'translated ARM64 stopped' "$out/I.$probe.log"
            } >"$out/I.$probe.log" 2>&1; then
                sed 's/^/    /' "$out/I.$probe.log" | tail -n 40
                fail I "Darwin $probe"
                return
            fi
            printf '    Darwin %s: passed on macOS and Shadow\n' "$probe"
        done
        if ! {
            src=$(runtime_target_sources "$runtime" test-darwin-guarded-db) &&
            xcrun clang -Wall -Wextra -Werror -O2 "$src" -lsqlite3 -o "$out/I.guarded-db" &&
            db_dir=$(mktemp -d "$out/guarded-db.XXXXXX") &&
            "$out/I.guarded-db" "$db_dir/native" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro -v "$db_dir:$db_dir" \
                "$out/I.guarded-db" "$db_dir/shadow" guest &&
            ! grep -q 'translated ARM64 stopped' "$out/I.guarded-db.log"
        } >"$out/I.guarded-db.log" 2>&1; then
            sed 's/^/    /' "$out/I.guarded-db.log" | tail -n 40
            fail I "Darwin guarded SQLite database"
            return
        fi
        printf '%s\n' '    Darwin guarded SQLite database: passed on macOS and Shadow'
        if ! {
            src=$(runtime_target_sources "$runtime" test-darwin-task-name) &&
            xcrun clang -Wall -Wextra -Werror -O2 "$src" -o "$out/I.task-name" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$out/I.task-name"
        } >"$out/I.task-name.log" 2>&1; then
            sed 's/^/    /' "$out/I.task-name.log" | tail -n 40
            fail I "Darwin task name send rights"
            return
        fi
        printf '%s\n' '    Darwin task name send rights: passed on Shadow'
        if ! {
            xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/elf-runtime/fixtures/darwin_host_info.c" -o "$out/I.host-info" &&
            "$out/I.host-info" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$out/I.host-info"
        } >"$out/I.host-info.log" 2>&1; then
            tail -n 40 "$out/I.host-info.log"
            fail I "Darwin Mach host_info replies"
            return
        fi
        printf '%s\n' '    Darwin Mach host_info: passed on macOS and Shadow'
        ids_upper=$out/I.thread-ids
        if ! {
            mkdir -p "$ids_upper" &&
            xcrun clang -Wall -Wextra -Werror -Wno-deprecated-declarations -O2 \
                "$runtime/../tests/elf-runtime/fixtures/darwin_thread_ids.c" -o "$ids_upper/thread-ids" &&
            "$ids_upper/thread-ids" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --upper "$ids_upper" --user 503:20 /thread-ids &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --upper "$ids_upper" --user 0:0 /thread-ids --guest
        } >"$out/I.thread-ids.log" 2>&1; then
            tail -n 40 "$out/I.thread-ids.log"
            fail I "Darwin per-thread IDs"
            return
        fi
        printf '%s\n' '    Darwin thread IDs: unprivileged native and guest checks, restricted guest worker'
        channel_wake=$out/I.channel-wake
        if ! {
            xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/elf-runtime/fixtures/darwin_channel_wake.c" -o "$channel_wake" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$channel_wake"
        } >"$out/I.channel-wake.log" 2>&1; then
            sed 's/^/    /' "$out/I.channel-wake.log" | tail -n 40
            fail I "Darwin Mach channel notifications"
            return
        fi
        printf '%s\n' '    Darwin Mach channel notifications: passed on Shadow'
        vault_upper=$out/I.vault-upper
        if ! {
            mkdir -p "$vault_upper/private/var/folders/xx/vmia/0" &&
            xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/elf-runtime/fixtures/darwin_vault_owner.c" -o "$vault_upper/vault-owner" &&
            "$darwin_vm" run --engine shadow --egress deny --user 0:0 --root / --upper "$vault_upper" /vault-owner
        } >"$out/I.vault-owner.log" 2>&1; then
            sed 's/^/    /' "$out/I.vault-owner.log" | tail -n 40
            fail I "Darwin user storage label checks"
            return
        fi
        printf '%s\n' '    Darwin user storage label checks: passed on Shadow'
        kevent_close=$out/I.kevent-close
        if ! {
            xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/elf-runtime/fixtures/darwin_kevent_close.c" -o "$kevent_close" &&
            "$kevent_close" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$kevent_close"
        } >"$out/I.kevent-close.log" 2>&1; then
            sed 's/^/    /' "$out/I.kevent-close.log" | tail -n 40
            fail I "Darwin kevent descriptor lifetime"
            return
        fi
        printf '%s\n' '    Darwin kevent descriptor lifetime: passed on macOS and Shadow'
        concurrent="$runtime/../tests/elf-runtime/darwin_concurrent.py"
        task_policy=$out/I.task-policy
        if ! {
            xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/elf-runtime/fixtures/darwin_task_policy.c" -o "$task_policy" &&
            python3 "$concurrent" "$darwin_vm" "$task_policy" "task category, suppression and QoS policies" 3
        } >"$out/I.task-policy.log" 2>&1; then
            sed 's/^/    /' "$out/I.task-policy.log" | tail -n 40
            fail I "Darwin task category, suppression and QoS policies"
            return
        fi
        printf '%s\n' '    Darwin task category, suppression and QoS policies: passed on macOS and Shadow'
        kevent_proc=$out/I.kevent-proc
        if ! {
            xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/elf-runtime/fixtures/darwin_kevent_proc.c" -o "$kevent_proc" &&
            python3 "$concurrent" "$darwin_vm" "$kevent_proc" "kevent process exit" 3
        } >"$out/I.kevent-proc.log" 2>&1; then
            sed 's/^/    /' "$out/I.kevent-proc.log" | tail -n 40
            fail I "Darwin kevent process exit"
            return
        fi
        printf '%s\n' '    Darwin kevent process exit: passed on macOS and Shadow'
        thread_exit=$out/I.thread-exit
        if ! {
            xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/elf-runtime/fixtures/darwin_thread_exit.c" -o "$thread_exit" &&
            python3 "$concurrent" "$darwin_vm" "$thread_exit" "pthread exit and stack reuse" 3
        } >"$out/I.thread-exit.log" 2>&1; then
            sed 's/^/    /' "$out/I.thread-exit.log" | tail -n 40
            fail I "Darwin thread exit and stack reuse"
            return
        fi
        printf '%s\n' '    Darwin thread exit and stack reuse passed on macOS and Shadow'
        contention=$out/I.engine-contention
        if ! {
            xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/elf-runtime/fixtures/darwin_engine_contention.c" -o "$contention" &&
            python3 "$concurrent" "$darwin_vm" "$contention" "Shadow engine and mprotect" 3
        } >"$out/I.engine-contention.log" 2>&1; then
            sed 's/^/    /' "$out/I.engine-contention.log" | tail -n 40
            fail I "Darwin engine and mprotect contention"
            return
        fi
        printf '%s\n' '    Darwin engine and mprotect contention: passed on macOS and Shadow'
        kevent_memory=$out/I.kevent-memory
        if ! {
            xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/elf-runtime/fixtures/darwin_kevent_memory.c" -o "$kevent_memory" &&
            python3 "$concurrent" "$darwin_vm" "$kevent_memory" "kevent64 concurrent mprotect" 3
        } >"$out/I.kevent-memory.log" 2>&1; then
            sed 's/^/    /' "$out/I.kevent-memory.log" | tail -n 40
            fail I "Darwin kevent guest memory"
            return
        fi
        printf '%s\n' '    Darwin kevent guest memory: passed on macOS and Shadow'
        kevent_exit=$out/I.kevent-exit
        if ! {
            xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/elf-runtime/fixtures/darwin_kevent_exit.c" -o "$kevent_exit" &&
            python3 "$concurrent" "$darwin_vm" "$kevent_exit" kevent64 6
        } >"$out/I.kevent-exit.log" 2>&1; then
            sed 's/^/    /' "$out/I.kevent-exit.log" | tail -n 40
            fail I "Darwin exit during concurrent Mach kevent scans"
            return
        fi
        printf '%s\n' '    Darwin concurrent kevent exit: passed on macOS and Shadow'
        spawn_cwd=$out/I.spawn-cwd
        if ! {
            xcrun clang -arch arm64 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations -fobjc-arc \
                "$runtime/../tests/elf-runtime/fixtures/darwin_spawn_cwd.m" -framework Foundation -o "$spawn_cwd" &&
            "$spawn_cwd" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$spawn_cwd"
        } >"$out/I.spawn-cwd.log" 2>&1; then
            tail -n 20 "$out/I.spawn-cwd.log"
            fail I "Darwin spawn working directories"
            return
        fi
        printf '%s\n' '    Darwin spawn working directories: passed on macOS and Shadow'
        signal_wait=$out/I.signal-wait
        if ! {
            xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/elf-runtime/fixtures/darwin_signal_wait.c" -o "$signal_wait" &&
            python3 "$concurrent" "$darwin_vm" "$signal_wait" "signal delivery" 3 signals &&
            python3 "$concurrent" "$darwin_vm" "$signal_wait" "spawn signal actions" 3 spawn &&
            python3 "$concurrent" "$darwin_vm" "$signal_wait" sigsuspend 3 sigsuspend &&
            python3 "$concurrent" "$darwin_vm" "$signal_wait" pselect 3 pselect &&
            python3 "$concurrent" "$darwin_vm" "$signal_wait" "wait4 during mmap" 3 mappings &&
            python3 "$concurrent" "$darwin_vm" /bin/zsh "zsh command substitution" 3 -fc 'v=$(/bin/echo done) && [[ $v == done ]]'
        } >"$out/I.signal-wait.log" 2>&1; then
            sed 's/^/    /' "$out/I.signal-wait.log" | tail -n 40
            fail I "Darwin signal return and concurrent wait4"
            return
        fi
        printf '%s\n' '    Darwin signal return and concurrent wait4: passed on macOS and Shadow'
        # Only in the guest: a child that redirects stderr must not lose its
        # diagnostic channel or receive SIGPIPE while reporting SIGABRT.
        if ! (ulimit -c 0 &&
              "$darwin_vm" run --engine shadow --egress deny --root /:ro --debug darwin-diag-stderr \
                  /bin/zsh -fc '/bin/zsh -fc "$1" 2>/dev/null; [[ $? == 134 ]]' zsh 'kill -ABRT $$' \
                  >"$out/I.diag.out" 2>"$out/I.diag.log" &&
              grep -q '^=== VMIA DARWIN CRASH sig=6 ' "$out/I.diag.log"); then
            fail I "Darwin redirected child signal and diagnostics"
            return
        fi
        printf '%s\n' '    Darwin redirected child signal and diagnostics: passed on Shadow'
        if ! python3 "$runtime/../tests/elf-runtime/darwin_shell_env.py" "$darwin_vm" >"$out/I.shell-env.log" 2>&1; then
            tail -n 12 "$out/I.shell-env.log"
            fail I "Darwin login shell environment"
            return
        fi
        cat "$out/I.shell-env.log"
        workqueue_slots=$out/I.workqueue-slots
        if ! {
            xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/elf-runtime/fixtures/darwin_workqueue_slots.c" -o "$workqueue_slots" &&
            "$workqueue_slots" --fault &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$workqueue_slots" --fault &&
            (ulimit -c 0
             fault_status=0
             "$darwin_vm" run --engine shadow --egress deny --root /:ro --debug darwin-diag-stderr \
                 "$workqueue_slots" --fault-report >"$out/I.fault-report" 2>&1 || fault_status=$?
             [ "$fault_status" = 133 ] &&
             awk '
                 /KEVENT_FAULT stage=change-read$/ && fault { found = 1 }
                 { fault = /RING.* kevent_id[(]375[)].* = -14 / }
                 END { exit !found }
             ' "$out/I.fault-report") &&
            "$workqueue_slots" --groups &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$workqueue_slots" --groups &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$workqueue_slots" &&
            (ulimit -c 0
             receipt_status=0
             "$darwin_vm" run --engine shadow --egress deny --root /:ro --debug darwin-diag-stderr \
                 "$workqueue_slots" --receipt-report >"$out/I.receipt-report" 2>&1 || receipt_status=$?
             [ "$receipt_status" = 133 ] &&
             awk '
                 /KEVENT_ERROR filter=-10 flags=0x4002 fflags=0 errno=2$/ && receipt { found = 1 }
                 { receipt = /RING.* kevent_id[(]375[)].* = 1 / }
                 END { exit !found }
             ' "$out/I.receipt-report") &&
            (ulimit -c 0
             guard_status=0
             "$darwin_vm" run --engine shadow --egress deny --root /:ro --debug darwin-diag-stderr \
                 "$workqueue_slots" --guard-report >"$out/I.guard-report" 2>&1 || guard_status=$?
             [ "$guard_status" = 133 ] &&
             awk '
                 /WORKLOOP_GUARD readable=0\/8 cause=unmapped$/ && receipt { found = 1 }
                 { receipt = /KEVENT_ERROR filter=-17 flags=0x4007 fflags=0x1 errno=14$/ }
                 END { exit !found }
             ' "$out/I.guard-report")
        } >"$out/I.workqueue-slots.log" 2>&1; then
            sed 's/^/    /' "$out/I.workqueue-slots.log" | tail -n 40
            fail I "Darwin workqueue slots, group notifications or error receipts"
            return
        fi
        printf '%s\n' '    Darwin workqueue groups passed on macOS and Shadow, slots and error receipts passed on Shadow'
        darwin_fixtures="$runtime/../tests/elf-runtime/fixtures"
        retry_test=$out/I.bootstrap-retry
        if ! {
            xcrun clang -Wall -Wextra -Werror -O2 "$darwin_fixtures/darwin_bootstrap_retry.c" -o "$retry_test" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --gui=host "$retry_test"
        } >"$out/I.bootstrap.log" 2>&1; then
            sed 's/^/    /' "$out/I.bootstrap.log" | tail -n 40
            fail I "Darwin bootstrap receive retry"
            return
        fi
        printf '%s\n' '    Darwin bootstrap receive retry passed on Shadow'
        if [ "$(stat -f %u /dev/console)" = "$(id -u)" ] && [ "$(id -u)" != 0 ]; then
            # An APPL bundle requires LaunchServices to allocate a real application serial number.
            appkit_bundle=$out/I.app/Contents
            appkit_test=$appkit_bundle/MacOS/AppKitSmoke
            if ! {
                mkdir -p "$appkit_bundle/MacOS" &&
                printf '%s\n' '<plist version="1.0"><dict>' \
                    '<key>CFBundleExecutable</key><string>AppKitSmoke</string>' \
                    '<key>CFBundleIdentifier</key><string>org.vmia.test.appkit</string>' \
                    '<key>CFBundlePackageType</key><string>APPL</string>' \
                    '<key>CFBundleVersion</key><string>1</string>' \
                    '</dict></plist>' >"$appkit_bundle/Info.plist" &&
                xcrun clang -O2 -fobjc-arc -DVMIA_APPKIT_SMOKE_EVENTS=1 -DVMIA_APPKIT_SMOKE_ONSCREEN=1 -DVMIA_APPKIT_SMOKE_FD=1 \
                    "$darwin_fixtures/darwin_appkit_child.m" -framework AppKit -framework CoreGraphics -o "$appkit_test" &&
                "$darwin_vm" run --engine shadow --egress deny --root /:ro --gui=host --debug darwin-mig-record "$appkit_test" &&
                grep -q '^vmia-mig .*"service":"WindowServer"' "$out/I.appkit.log"
            } >"$out/I.appkit.log" 2>&1; then
                sed 's/^/    /' "$out/I.appkit.log" | tail -n 40
                fail I "Darwin host display"
                return
            fi
            printf '%s\n' '    Darwin host display passed on Shadow'
        else
            printf '%s\n' '    Darwin host display skipped (no local GUI session)'
        fi
        for memory_case in shared_entry fixed_remap; do
            memory_test=$out/I.$memory_case
            if ! {
                xcrun clang -Wall -Wextra -Werror -O2 "$runtime/../tests/elf-runtime/fixtures/darwin_$memory_case.c" -o "$memory_test" &&
                "$memory_test" &&
                "$darwin_vm" run --engine shadow --egress deny --root /:ro "$memory_test" &&
                "$darwin_vm" run --engine shadow --egress deny --root /:ro --debug window=chunked:8 --debug window-fork=host "$memory_test"
            } >"$memory_test.log" 2>&1; then
                sed 's/^/    /' "$memory_test.log" | tail -n 40
                fail I "Darwin $memory_case"
                return
            fi
            printf '    Darwin %s: passed on macOS and both Shadow layouts\n' "$memory_case"
        done
        authenticated_load=$out/I.authenticated-load
        if ! {
            xcrun clang -O2 -Wall -Wextra -Werror -march=armv8.3-a "$runtime/../tests/elf-runtime/fixtures/darwin_authenticated_load.c" -o "$authenticated_load" &&
            "$authenticated_load" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro "$authenticated_load" &&
            "$darwin_vm" run --engine shadow --egress deny --root /:ro --debug window=chunked:8 "$authenticated_load"
        } >"$out/I.authenticated-load.log" 2>&1; then
            sed 's/^/    /' "$out/I.authenticated-load.log" | tail -n 40
            fail I "Darwin authenticated load"
            return
        fi
        printf '%s\n' '    Darwin authenticated load: passed on macOS and both Shadow layouts'
        if [ "$(sysctl -n kern.hv_support 2>/dev/null || printf 0)" != 1 ]; then
            printf '%s\n' '    fixed Linux ELF via HV: skipped (Hypervisor unavailable)'
        elif ! command -v "$zig" >/dev/null 2>&1; then
            printf '%s\n' '    fixed Linux ELF via HV: skipped (zig not found)'
        elif ! ZIG="$zig" sh "$runtime/../tests/elf-runtime/hv_fixed_elf.sh" "$darwin_vm" >"$out/I.hv.log" 2>&1; then
            sed 's/^/    /' "$out/I.hv.log" | tail -n 40
            fail I "fixed Linux ELF via HV"
            return
        else
            sed 's/^/    /' "$out/I.hv.log"
        fi
        pass I
    else
        sed 's/^/    /' "$out/I.log" | tail -n 40
        fail I "native Darwin tracer"
    fi
}

check_P() {
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip P "needs an x86-64 Linux host"
    elif [ "$(id -u)" != 0 ]; then
        skip P "needs root"
    elif ! command -v python3 >/dev/null 2>&1; then
        skip P "python3 not found"
    elif need_zig P; then
        if ZIG="$zig" CC="$cc" python3 "$runtime/../tests/perf/bench.py" gate --out "$out/P" >"$out/P.log" 2>&1; then
            grep '^gate: \(warning\|improved\)' "$out/P.log" | sed 's/^/  /' || true
            pass P
        else
            grep '^gate: ' "$out/P.log" | sed 's/^/    /'
            tail -n 20 "$out/P.log" | grep -v '^gate: ' | sed 's/^/    /'
            fail P "performance gate"
        fi
    fi
}

check_T() {
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip T "needs an x86-64 Linux host"
    elif ! command -v python3 >/dev/null 2>&1; then
        skip T "python3 not found"
    elif ZIG="$zig" python3 -u "$runtime/../tests/apps/apps.py" run --out "$out/T" \
            --cache "${APPS_CACHE:-$HOME/.cache/vmia-apps}" >"$out/T.log" 2>&1; then
        # Passed: every workload with a reference passed; those not compared are named.
        grep '^apps: \(pass\|n/a\|not compared\)' "$out/T.log" | sed 's/^/  /' || true
        pass T
    else
        # The verdicts, the workloads that failed and why, or why the matrix did not run.
        if grep -q '^apps: \(pass\|fail\|mismatch\|n/a\):' "$out/T.log"; then
            grep '^apps: \(pass\|fail\|mismatch\|n/a\|failed\|not compared\)' "$out/T.log" | sed 's/^/    /'
        else
            tail -n 20 "$out/T.log" | sed 's/^/    /'
        fi
        fail T "application matrix ($out/T/matrix.md)"
    fi
}

run_go_suite() {
    python3 "$go_tests/suite.py" --go-fixtures "$out/U/fixtures" \
        --case app.go-preempt --case app.go-stress "$@"
}

check_U() {
    go_tests=$runtime/../tests/elf-runtime
    go_host=$(uname -s)-$(uname -m)
    case $go_host in
        Linux-x86_64) go_backend=linux-native go_arch=x86_64 ;;
        Linux-aarch64|Linux-arm64) go_backend=linux-native go_arch=aarch64 ;;
        Darwin-arm64) go_backend=macos-runtime go_arch=aarch64 ;;
        *) skip U 'needs x86-64 or AArch64 Linux or Apple Silicon macOS'; return ;;
    esac
    if ! command -v go >/dev/null 2>&1 || ! command -v python3 >/dev/null 2>&1; then
        fail U 'Go and Python 3 are required'
        return
    fi
    need_zig U || return
    go_failed=0
    if ! python3 "$go_tests/go_fixtures.py" "$out/U/fixtures" --arch "$go_arch" --zig "$zig" ||
       ! run_go_suite --backend "$go_backend" --json "$out/U/$go_backend.json"; then
        go_failed=1
    fi
    if [ "$go_backend" = macos-runtime ]; then
        if [ -n "${VMIA_CROSSOVER_BOTTLE:-}" ]; then
            go_wine_command=${VMIA_CROSSOVER_WINE:-/Applications/CrossOver.app/Contents/SharedSupport/CrossOver/bin/wine}
            if ! go_wine=$(command -v "$go_wine_command"); then
                printf '  CrossOver Wine executable was not found: %s\n' "$go_wine_command"
                go_failed=1
            elif ! python3 "$go_tests/go_fixtures.py" "$out/U/fixtures" --arch x86_64 --zig "$zig" ||
                 ! sh "$runtime/tools/build_windows.sh" "$out/U/windows" --zig "$zig" --engine-test ||
                 ! run_go_suite --backend windows-runtime --windows-dir "$out/U/windows" \
                       --crossover-wine "$go_wine" --crossover-bottle "$VMIA_CROSSOVER_BOTTLE" \
                       --json "$out/U/windows-crossover.json"; then
                go_failed=1
            fi
        elif [ -n "${VMIA_CROSSOVER_WINE:-}" ]; then
            printf '  Set VMIA_CROSSOVER_BOTTLE to run the Windows regression\n'
            go_failed=1
        else
            printf '  Windows CrossOver skipped (VMIA_CROSSOVER_BOTTLE is unset)\n'
        fi
    fi
    external_failed=0
    check_external_suites || external_failed=1
    if [ "$go_failed" -ne 0 ]; then
        fail U 'shared Go workloads'
    elif [ "$external_failed" -ne 0 ]; then
        fail U 'external conformance suites'
    else
        pass U
    fi
}

check_Z() {
    if [ "$(uname -s)" != Darwin ] || [ "$(uname -m)" != arm64 ]; then
        skip Z 'requires Apple Silicon macOS (Rosetta + arm64 workers)'
        return
    fi
    if ! command -v "${NODE:-node}" >/dev/null 2>&1; then
        skip Z 'node not found'
        return
    fi
    if sh "$runtime/../tests/snapshot-lazy/run_multiprocess.sh" >"$out/Z.log" 2>&1 &&
       sh "$runtime/../tests/snapshot-lazy/run_live_migration.sh" >>"$out/Z.log" 2>&1; then
        pass Z
    else
        fail Z "see $out/Z.log"
    fi
}

check_Q() {
    ran=0
    : >"$out/Q.log"
    if command -v "${QEMU_X86_64:-qemu-system-x86_64}" >/dev/null 2>&1; then
        ran=1
        if ! sh "$runtime/../tests/snapshot-lazy/run_linux_qemu.sh" >>"$out/Q.log" 2>&1; then
            fail Q "linux qemu failed (see $out/Q.log)"
            return
        fi
    else
        echo "run_linux_qemu: skipped (qemu-system-x86_64 not found)" >>"$out/Q.log"
    fi
    if [ -f "${ESP_IDF:-$HOME/esp/esp-idf}/export.sh" ]; then
        ran=1
        if ! sh "$runtime/../tests/snapshot-lazy/run_esp32_qemu.sh" >>"$out/Q.log" 2>&1; then
            fail Q "esp32 qemu failed (see $out/Q.log)"
            return
        fi
    else
        echo "run_esp32_qemu: skipped (ESP_IDF not found)" >>"$out/Q.log"
    fi
    if [ "$ran" -eq 0 ]; then
        skip Q 'neither qemu-system-x86_64 nor ESP-IDF found'
    else
        pass Q
    fi
}

# The checks run in stages, each check of a stage in parallel: first those that only build or
# run unit tests, then those that run guest programs (L, K, S, N, M, U), so that the guests' timeouts do
# not compete with the builds for the CPU, then R, which restores with M's workers, and the
# fuzzers (F), which take every CPU they are given, then the
# performance gate (P) on its own, since it measures, and last the application matrix (T). JOBS
# bounds how many run at once (default: the CPU count; JOBS=1 runs them one after another). Each
# check writes its report to $out/<check>.report; the
# reports are printed in the order below as their stage ends, with how long each check took.
jobs=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
now() { date +%s; }

run_stage() {
    pids=
    for check in "$@"; do
        want "$check" || continue
        # POSIX sh cannot wait for whichever job ends first: when the stage is full, wait for the
        # oldest one still listed.
        set -- $pids
        if [ "$#" -ge "$jobs" ]; then
            wait "$1" || true
            shift
            pids=$*
        fi
        (
            began=$(now)
            "check_$check"
            printf '%s\n' "$(( $(now) - began ))" >"$out/$check.seconds"
        ) >"$out/$check.report" 2>&1 &
        pids="$pids $!"
    done
    wait
}

# Prints the reports of the checks given, in that order, and notes the failed ones.
report_stage() {
    for check in "$@"; do
        want "$check" || continue
        seconds=$(cat "$out/$check.seconds" 2>/dev/null || echo '?')
        # The verdict line gains the time; detail lines print as they are.
        sed "s/^\(check $check: .*\)\$/\1 [${seconds}s]/" "$out/$check.report"
        if grep -q "^check $check: FAILED" "$out/$check.report"; then
            failed="$failed $check"
        elif ! grep -q "^check $check: " "$out/$check.report"; then
            # The check stopped before its verdict (set -e in its subshell).
            printf 'check %s: FAILED (stopped before its verdict) [%ss]\n' "$check" "$seconds"
            failed="$failed $check"
        fi
    done
}

started=$(now)
run_stage A B G C D V E W X J
report_stage A B G C D V E W X J
run_stage L K S N M H
report_stage L K S N M H
run_stage R F I Z Q
report_stage R F I Z Q
run_stage P
report_stage P
run_stage T
report_stage T
run_stage U
report_stage U
# Every test case that failed an attempt, in any check (tests/flaky/flaky.py report).
if [ -n "$(find "$out" -name flaky-records.tsv -size +0 2>/dev/null | head -n 1)" ] && command -v python3 >/dev/null 2>&1; then
    python3 "$runtime/../tests/flaky/flaky.py" report "$out" | grep -v '^flaky: history' || :
fi
if [ -n "$failed" ]; then
    printf 'failed checks:%s [%ss]\n' "$failed" "$(( $(now) - started ))"
    exit 1
fi
printf 'all requested checks passed [%ss]\n' "$(( $(now) - started ))"
