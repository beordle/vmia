#!/bin/sh
# Builds the Linux x86-64 worker (runtime/tools/build_linux.sh) and runs guest programs with it.
#
#   sh tests/linux/run.sh [OUT_DIR]
#
# Needs an x86-64 Linux host, and zig to build the static musl guest programs (ZIG, default: zig on PATH).
# CC selects the compiler for the dynamically linked guest programs, which use the host's own C
# library and dynamic linker. The worker is built as runtime/tools/build_linux.sh builds it
# (against musl), or with WORKER_CC (WORKER_CC=cc: glibc's). VMIA_TEST_ROOTFS names an x86-64 Linux root file system
# (an unpacked Alpine minirootfs, for one) to also run its programs with it as the root (--root), and
# as the lower layer of an overlay (--upper).
#
# The tests run as two parts at once, each a run of this script in OUT_DIR/part-NAME on the one
# build: shadow (the tests named shadow-*) and shared (the others). A test's name says
# its part, so a new test needs nothing more, as long as it reads only files its own part wrote; a
# check written out by hand asks `selected NAME` first. LINUX_TEST_PARTS=all runs every test in one
# process. LINUX_TEST_RUN_OPTIONS adds options to every guest's `vmia run` (below, where $run is set).
# LINUX_TEST_ONLY="NAME ..." runs only the tests named (and builds everything): how a failure's
# reproduction command runs one test alone (a test that reads what another wrote needs both named).
# VMIA_PREVIOUS names the vmia of an earlier build (77d2a6b9b or before) for the snapshot tests
# that cross versions (shadow-snapshot-listing-previous-*); without it they say that they skipped.
# LINUX_TEST_SHARD=I/N runs only the I-th of N shards of the tests (and builds everything), so that
# N machines share them (tests/linux/shard.sh). A test's shard follows from its family, the first
# word of its name after the engine's prefix (shadow-compat-fuzz-smc, compat; park-native, park):
# the tests of one family are in one shard, so a test may read what another of its family wrote
# (the native run it is compared with, the snapshot it restores, the layers it reuses). A test that
# reads what another family wrote names a group for both: `shard_group NAME` before the first of
# them, `shard_group` after the last. OUT_DIR/selected.list names every test the run had, once: the
# lists of the N shards together name each test of a run without LINUX_TEST_SHARD exactly once.
#
# A test that fails runs again alone, at once, and one that then passes is a flake: it fails the
# run unless tests/flaky/known.txt registers it, and is labelled either way (tests/flaky/flaky.sh,
# runtime/refactor/50-flaky.md). OUT_DIR/part-*/flaky-records.tsv lists every test that failed an
# attempt, and NAME.attemptN.log keeps each failed attempt's output.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
fixtures=$(CDPATH= cd -- "$here/../elf-runtime/fixtures" && pwd)
zig=${ZIG:-zig}
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    # Gone when every test passed; kept, with every log, when one failed.
    trap 'status=$?; if [ "$status" = 0 ]; then rm -rf "$out"; else printf "logs and outputs of the tests kept in %s\n" "$out"; fi' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)
# A run outside expect (a native oracle's output, a probe of what this host or the worker has, a layer
# made for a guest) ends within LIMIT seconds too: timeout(1) ends one that has not, with its process
# group, and it fails by NAME, in this part's verdict (hung.list, read at the end and said there too,
# as the run's own output may go to /dev/null; a file, as the run may be in a pipeline's subshell)
# or, in the build, as the build's failure. A hang never holds the suite: a native oracle of check
# V's once looped for six hours (tests/wasm/run.sh). Only the limit makes a hang: a status of 124
# or 137 (SIGKILL, the OOM killer's too) before it is the command's own, and what fails or is
# tolerated stays the caller's.
LIMIT=300
limited() { # name command...: the command's status; a failure named NAME when it had to be ended
    limited_name=$1
    shift
    limited_status=0 limited_start=$(date +%s)
    timeout -k 10 "$LIMIT" "$@" || limited_status=$?
    if { [ "$limited_status" -eq 124 ] || [ "$limited_status" -eq 137 ]; } &&
        [ $(($(date +%s) - limited_start)) -ge "$LIMIT" ]; then
        printf '%s: failed (hung: still running after %s s, ended)\n' "$limited_name" "$LIMIT" >&2
        printf '%s\n' "$limited_name" >>"$out/hung.list"
    fi
    return "$limited_status"
}
rm -f "$out/hung.list"
. "$here/shard.sh"
. "$runtime/tools/sources.sh"
linux_shard_init || exit 2

part=${LINUX_TEST_PART:-}
built=$out
if [ -n "$part" ]; then
    built=$LINUX_TEST_BUILT
    # Every program the build made, so a new one needs no list. The parts' own logs are not the build's.
    for file in "$built"/*; do
        case $file in "$built"/part-*) continue ;; esac
        if [ -f "$file" ]; then ln -sf "$file" "$out/${file##*/}"; fi
    done
else
if [ -n "${WORKER_CC:-}" ]; then
    CC=$WORKER_CC ZIG=$zig sh "$runtime/tools/build_linux.sh" "$out"
else
    (unset CC; ZIG=$zig sh "$runtime/tools/build_linux.sh" "$out")
fi
# Two link forms of the same program: a fixed-address executable and a static PIE.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/smoke.c" -o "$out/smoke"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$here/smoke.c" -o "$out/smoke_pie"
# And one the host's dynamic linker loads, with the host's C library.
"${CC:-cc}" -O1 -pthread "$here/smoke.c" -o "$out/smoke_dynamic"
# Terminal job control on pseudo-terminals, for the guest and, to check its expectations, the host.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/tty.c" -o "$out/tty"
"${CC:-cc}" -O1 "$here/tty.c" -o "$out/tty_host"
# The line discipline of the instance's pseudo-terminals (core/tty), for the guest and the host.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/pty.c" -o "$out/pty"
"${CC:-cc}" -O1 "$here/pty.c" -o "$out/pty_host"
# Stops and continues of a process group that forks, for the guest and the host.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/stop_stress.c" -o "$out/stop_stress"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/x87.c" -o "$out/x87"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/kick_wait.c" -o "$out/kick_wait"
# SSE floating point (sse_float.c), whose native output is what every engine must print.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/sse_float.c" -o "$out/sse_float"
limited sse_float-native "$out/sse_float" >"$out/sse_float.want"
# INT n for every n, INT3, ICEBP and INTO (int_gates.c): the signal, si_code, trap number, error code,
# si_addr and rip the kernel gives each; the native output is what every engine must print.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/int_gates.c" -o "$out/int_gates"
limited int_gates-native "$out/int_gates" >"$out/int_gates.want"
# How an instruction is fetched (insn_fetch.c): one past 15 bytes is #GP(0) whatever its opcode, one
# cut short by memory that cannot be executed a page fault at the first byte that cannot.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/insn_fetch.c" -o "$out/insn_fetch"
limited insn_fetch-native "$out/insn_fetch" >"$out/insn_fetch.want"
"${CC:-cc}" -O1 "$here/stop_stress.c" -o "$out/stop_stress_host"
# The loopback and identity program, for the guest, and for the host to play a host process outside the instance.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/loopback.c" -o "$out/loopback"
"${CC:-cc}" -O1 "$here/loopback.c" -o "$out/loopback_host"
# TCP on the instance's loopback over its own transport (refactor/38-loopback.md): the host is the oracle.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/inet_local.c" -o "$out/inet_local"
"${CC:-cc}" -O1 -pthread "$here/inet_local.c" -o "$out/inet_local_host"
# Escapes from translation (runtime/refactor/05-engine.md, "Isolation"): fixed-address, for its far branches.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/escape.c" -o "$out/escape"
# 32-bit code in a 64-bit process (arch/x86_64/compat.h): fixed-address, below 4 GiB.
"$zig" cc -target x86_64-linux-musl -O1 -static -fno-PIE -no-pie "$here/compat.c" -o "$out/compat"
"$zig" cc -target x86_64-linux-musl -O1 -static -fno-PIE -no-pie "$here/compat_fuzz.c" -o "$out/compat_fuzz"
# Single steps with the guest's TF, in 64-bit and in 32-bit code: fixed-address, below 4 GiB.
"$zig" cc -target x86_64-linux-musl -O1 -static -fno-PIE -no-pie "$here/step.c" -o "$out/step"
# Faults inside the code a guest window rewrites an instruction into: fixed-address, and a static
# PIE, which the worker places where its RIP-relative operands are beyond a disp32 in a window.
"$zig" cc -target x86_64-linux-musl -O1 -static -fno-PIE -no-pie "$here/window_fault.c" -o "$out/window_fault"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$here/window_fault.c" -o "$out/window_fault_pie"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/tmpfile.c" -o "$out/tmpfile"
# mremap growing a private file mapping (tests/linux/remap_file.c): what the grown part reads.
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/remap_file.c" -o "$out/remap_file"
# A tmpfs directory made in a removed node's record, used by its handle (tests/linux/reused_node.c).
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/reused_node.c" -o "$out/reused_node"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/rw_whole.c" -o "$out/rw_whole"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/mount_race.c" -o "$out/mount_race"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/file_mount.c" -o "$out/file_mount"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/cloudfs.c" -o "$out/cloudfs"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/sparse.c" -o "$out/sparse"
"${CC:-cc}" -O1 "$here/copy.c" -o "$out/copy"
"${CC:-cc}" -O1 "$here/timers.c" -o "$out/timers"
# Clocks, sleeps, getrandom, pipe2, timerfd and sched_yield, which core answers on every host.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/clocks.c" -o "$out/clocks"
# Syscall User Dispatch (prctl PR_SET_SYSCALL_USER_DISPATCH, core/task/syscall_user_dispatch.c): how
# Wine's PE ntdll reaches its dispatcher (refactor/57-windows.md). Self-checking; the native kernel
# is its oracle.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/sud.c" -o "$out/sud"
# The address-size override (0x67) with an FS/GS override: the effective address is 32 bits, the
# segment base is added in full (mingw's TEB read under Wine 12, TEB above 4 GiB); MOV moffs, the
# string instructions and XLAT with FS/GS (the engine's). Self-checking; the native kernel is its
# oracle.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/seg_addr32.c" -o "$out/seg_addr32"
# Read-write-execute code above the worker's arena (MM_ARENA_END), as Wine maps a Windows program's
# image, calling into its next page: the hybrid engine runs no page natively there
# (refactor/44-hybrid-native.md). Self-checking; the native kernel is its oracle.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/hybrid_high.c" -o "$out/hybrid_high"
# SCM_RIGHTS of the files the instance generates (/etc/hosts and the other identity files, /proc's,
# /sys's) as of a regular file: one open file description, its offset shared. Wine's server passes
# a program's files so. Self-checking; the native kernel is its oracle.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/scm_files.c" -o "$out/scm_files"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/fd_paths.c" -o "$out/fd_paths"
# open(O_CREAT) at RLIMIT_NOFILE: EMFILE, and no file made. Self-checking; the native kernel is its
# oracle.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/emfile_create.c" -o "$out/emfile_create"
# The host's limit on threads and processes, met by an instance (host/linux/spawn_limit.h).
"$zig" cc -target x86_64-linux-musl -O1 -static -pthread "$here/spawn_limit.c" -o "$out/spawn_limit"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/nofile_many.c" -o "$out/nofile_many"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/overlay_race.c" -o "$out/overlay_race"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/readonly_fd.c" -o "$out/readonly_fd"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/nofile_inherit.c" -o "$out/nofile_inherit"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/memfd_many.c" -o "$out/memfd_many"
# mmap, mprotect, madvise and munmap among 32768 mappings cost what they cost among 64: the region
# list's and the engine's hooks find the mappings a change touches, not all of them. Self-checking
# (a ratio of its own times); the native kernel is its oracle.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/regions_many.c" -o "$out/regions_many"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/epoll_many.c" -o "$out/epoll_many"
# /proc/PID/syscall and /proc/PID/task/TID/syscall: the call a sleeping thread is in, with its
# arguments, stack pointer and program counter, of this process's threads and of another
# process's; "running" for one that runs. Self-checking; the native kernel is its oracle.
"$zig" cc -target x86_64-linux-musl -O1 -static -pthread "$here/proc_syscall.c" -o "$out/proc_syscall"
# PUSHF while signals come: the engine's TF of a step to a safe point is not in its image.
"$zig" cc -target x86_64-linux-musl -O1 -static -pthread "$here/pushf_steer.c" -o "$out/pushf_steer"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/segment_read.c" -o "$out/segment_read"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/shared_link.c" -o "$out/shared_link"
"$zig" cc -target x86_64-linux-musl -O1 -static -pthread "$here/pipe_wake.c" -o "$out/pipe_wake"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/pipe_parallel.c" -o "$out/pipe_parallel"
# connect(2) of an AF_INET6 datagram socket to an AF_INET address: its IPv4-mapped peer, as glibc's
# getaddrinfo needs to order its answers. Self-checking; the native kernel is its oracle.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/udp6_mapped.c" -o "$out/udp6_mapped"
# /dev/kmsg, the kernel's log (core/fs/kmsg.h).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/kmsg.c" -o "$out/kmsg"
# /proc/PID/root (core/fs/procfs.c).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/proc_root.c" -o "$out/proc_root"
# personality(2) and arch_prctl's CPUID codes (runtime/refactor/57-ia32.md, "personality").
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/personality.c" -o "$out/personality"
# Generic netlink's controller and sock_diag's inet_diag (runtime/refactor/10-network.md, "Generic
# netlink", "Socket diagnostics").
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/genetlink.c" -o "$out/genetlink"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/sock_diag.c" -o "$out/sock_diag"
# IA-32 programs in an x86-64 process (runtime/refactor/57-ia32.md): IA-32's own calls and
# structures (ia32.c), and park.c, spawn.c and exec_wait.c built for it.
"$zig" cc -target x86-linux-musl -O1 -static "$here/ia32.c" -o "$out/ia32"
"$zig" cc -target x86-linux-musl -O1 -static "$here/park.c" -o "$out/ia32_park"
"$zig" cc -target x86-linux-musl -O1 -static "$here/spawn.c" -o "$out/ia32_spawn"
"$zig" cc -target x86-linux-musl -O1 -static "$here/exec_wait.c" -o "$out/ia32_exec_wait"
# modify_ldt and LDT selectors (ART's x86 thread register), for both kinds of program.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/ldt.c" -o "$out/ldt"
"$zig" cc -target x86-linux-musl -O1 -static "$here/ldt.c" -o "$out/ia32_ldt"
# ptrace between IA-32 and x86-64 programs: each build traces both (ptrace_views.c).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/ptrace_views.c" -o "$out/ptrace_views_64"
"$zig" cc -target x86-linux-musl -O1 -static "$here/ptrace_views.c" -o "$out/ptrace_views_32"
# /proc/PID/cmdline and environ from the process's memory (zygote's renamed apps, setproctitle).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/cmdline.c" -o "$out/cmdline"
# /proc/PID/status (the signal lines, Linux's fields and order) and another process's maps and statm.
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror -pthread "$here/proc_status.c" -o "$out/proc_status"
# ashmem and binder from a 32-bit program: ashmem's compat ioctl numbers (no host kernel has
# ashmem to compare with, as for android-devices).
"$zig" cc -target x86-linux-musl -O1 -static "$here/../android/devices.c" -o "$out/ia32_android_devices"
# Blocking reads and writes that wait and are woken (runtime/refactor/34-wasm.md, section 7).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/park.c" -o "$out/park"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/net_park.c" -o "$out/net_park"
# execve while the process has other threads (runtime/refactor/35-exec-phases.md).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/exec_wait.c" -o "$out/exec_wait"
# Credentials, ownership and permissions (runtime/refactor/15-credentials.md).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/cred.c" -o "$out/cred"
# Supplementary groups up to NGROUPS_MAX (runtime/refactor/15-credentials.md, section 29).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/groups.c" -o "$out/groups"
# proc's mount options hidepid= and gid= (runtime/refactor/15-credentials.md, section 30).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/procmount.c" -o "$out/procmount"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/mount_namespace_exit.c" -o "$out/mount_namespace_exit"
# systemd's RestrictSUIDSGID=yes for a program, as the CI runner's service has it (restrict_suid.c).
"${CC:-cc}" -O1 "$here/restrict_suid.c" -o "$out/restrict_suid" ||
    printf 'restrict_suid: not built (the checks that use it say they skipped)\n'
# Process creation under load: fork, exec, vfork and posix_spawn, many times over.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/spawn.c" -o "$out/spawn"
# Processes that fork, exec, wait, signal and kill each other, natively, with host forks and with
# the processes of a guest window in one host process (refactor/22-single-process.md, section 15).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/inprocess.c" -o "$out/inprocess"
# What Linux keeps per process that such a host process has once: CPU time, signalfd readers, memory.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/process_state.c" -o "$out/process_state"
# What a fork child sees of private file mappings, and what a process sees of one that ended before it.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/fork_file.c" -o "$out/fork_file"
# Translations shared by the processes of one host process: two builds of one program, fixed at the
# same address, that differ in a value.
"$zig" cc -target x86_64-linux-musl -O1 -static -fno-PIE -no-pie -DSHARE_FORK_VALUE=1 "$here/share_fork.c" -o "$out/share_fork"
"$zig" cc -target x86_64-linux-musl -O1 -static -fno-PIE -no-pie -DSHARE_FORK_VALUE=2 "$here/share_fork.c" -o "$out/share_fork2"
# Fork while the other threads are blocked in system calls, one of each kind; check K's leak checks
# see what a call held that the child no longer has an owner for (core/task/call_memory.h).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/fork_blocked.c" -o "$out/fork_blocked"
# pidfds: pidfd_open, CLONE_PIDFD, poll, waitid(P_PIDFD), pidfd_send_signal, PIDFD_THREAD and
# PIDFD_GET_INFO (core/task/pidfd.h).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/pidfd.c" -o "$out/pidfd"
# ptrace: tracing set up and let go, signal-delivery-stops and what a restart passes on
# (core/task/ptrace.h).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/ptrace.c" -o "$out/ptrace"
# ptrace's system call stops and events: PTRACE_SYSCALL, GET_SYSCALL_INFO, a skipped or replaced
# call, fork, vfork, clone, execve and exit, the new task traced from its birth.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/ptrace_syscall.c" -o "$out/ptrace_syscall"
# A jobserver loop as GNU make's: waits with pselect6's, ppoll's and epoll_pwait's mask.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/jobserver.c" -o "$out/jobserver"
# The vDSO's clocks against the system calls (core/task/vdso.h).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/vdso_clock.c" -o "$out/vdso_clock"
# --debug tsc-hz=HZ ticks the emulated RDTSC at HZ (refactor/56-virtual-time.md).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/tsc_hz.c" -o "$out/tsc_hz"
# A program that loads a library with dlopen, and the library.
"${CC:-cc}" -O1 "$here/dlopen.c" -o "$out/dlopen" -ldl
"${CC:-cc}" -O1 -shared -fPIC -DLIBRARY_VALUE=2 "$here/dlopen.c" -o "$out/libdlopen.so"
"${CC:-cc}" -O1 -shared -fPIC -DLIBRARY_VALUE=3 "$here/dlopen.c" -o "$out/libdlopen3.so"
# Translations the instance's processes share, and two libraries of the same size to load in either
# order (runtime/refactor/27-shared-translations.md).
"${CC:-cc}" -O1 "$here/cache_links.c" -o "$out/cache_links"
"${CC:-cc}" -O1 -pthread "$here/share.c" -o "$out/share" -ldl
"${CC:-cc}" -O1 -shared -fPIC -DLIBRARY_VALUE=1 "$here/share.c" -o "$out/libshare_a.so"
"${CC:-cc}" -O1 -shared -fPIC -DLIBRARY_VALUE=2 "$here/share.c" -o "$out/libshare_b.so"
# A program built for x86-64-v3.
"${CC:-cc}" -O3 -march=x86-64-v3 "$here/march.c" -o "$out/march_v3"
# The guest's XSAVE family, the CPU's and emulated (xsave.c), static and with glibc's lazy binding.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/xsave.c" -o "$out/xsave"
"${CC:-cc}" -O1 -Wl,-z,lazy "$here/xsave.c" -o "$out/xsave_dynamic"
# Snapshots, FUSE and AF_UNIX sockets in the guest.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/snapshot.c" -o "$out/snapshot"
"${CC:-cc}" -O1 -pthread "$here/snapshot.c" -o "$out/snapshot_dynamic"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/snapshot_memory.c" -o "$out/snapshot_memory"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/fuse.c" -o "$out/fuse"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/jit_calls_shared.c" -o "$out/jit_calls_shared"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/unix.c" -o "$out/unix"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/rights.c" -o "$out/rights"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/../android/devices.c" -o "$out/android-devices"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror -pthread "$here/../android/binder_interrupt.c" -o "$out/android-binder-interrupt"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/binder_isolation.c" -o "$out/android-binder-isolation"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/binder_fd_reap.c" -o "$out/android-binder-fd-reap"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/clone_thread_files.c" -o "$out/android-clone-thread-files"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/stack_teardown.c" -o "$out/android-stack-teardown"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/thread_priority.c" -o "$out/android-thread-priority"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror -pthread "$here/../android/ioprio.c" -o "$out/android-ioprio"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/syslog.c" -o "$out/android-syslog"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/reboot.c" -o "$out/android-reboot"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror -pthread "$here/../android/cgroup.c" -o "$out/android-cgroup"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/tracefs.c" -o "$out/android-tracefs"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/debugfs_tracing.c" -o "$out/android-debugfs-tracing"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/memcg_events.c" -o "$out/android-memcg-events"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/memory_report.c" -o "$out/android-memory-report"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/psi_memory.c" -o "$out/android-psi-memory"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/clock_set.c" -o "$out/clock_set"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/clone_process_shared.c" -o "$out/android-clone-process-shared"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror -pthread "$here/../android/futex_private_process.c" -o "$out/android-futex-private-process"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/vfork_shared_files_exec.c" -o "$out/android-vfork-shared-files-exec"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/child_signal.c" -o "$out/android-child-signal"
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/../android/init_fs.c" -o "$out/android-init-fs"
"$zig" cc -target x86_64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/../android/screen.c" -o "$out/android-screen"
# Objects that Linux shares between processes (runtime/refactor/21-object-scope.md).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/scope.c" -o "$out/scope"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$fixtures/proc_fdinfo.c" -o "$out/proc_fdinfo"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$fixtures/eventfd_write_size.c" -o "$out/eventfd_write_size"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$fixtures/epoll_nested_edge.c" -o "$out/epoll_nested_edge"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$fixtures/epoll_exclusive_eventfd.c" -pthread -o "$out/epoll_exclusive"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$fixtures/poll_revents_copyout.c" -o "$out/poll_revents_copyout"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie -pthread "$fixtures/poll_normal_readiness.c" -o "$out/poll_normal_readiness"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$fixtures/select_fdset_words.c" -o "$out/select_fdset_words"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$fixtures/select_timeval.c" -o "$out/select_timeval"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$fixtures/madvise_discard.c" -o "$out/madvise_discard"
# Cross-architecture AArch64 guest + multi-segment PIC .so fixtures for Path B2 IR-JIT on x86-64 Linux.
"$zig" cc -target aarch64-linux-musl -O2 -static -fPIE -pie -pthread "$here/cross_aarch64.c" -o "$out/cross_aarch64"
"$zig" cc -target aarch64-linux-musl -O2 -shared -fPIC -nostdlib -DDSO_SEED=0x1111222233334444ULL -DDSO_PAD=16384 \
    -Wl,-e,dso_entry "$here/cross_aarch64.c" -o "$out/liba64_alpha.so"
"$zig" cc -target aarch64-linux-musl -O2 -shared -fPIC -nostdlib -DDSO_SEED=0x5555666677778888ULL -DDSO_PAD=32768 \
    -Wl,-e,dso_entry "$here/cross_aarch64.c" -o "$out/liba64_beta.so"
# AArch32 programs in ARM and in Thumb (refactor/58-aarch32.md): generic ARMv7-A with soft float
# (no VFP or NEON in the program or musl), and armhf for an ARMv8 core (VFP, NEON, crypto, CRC32;
# the program's float and NEON section).
for isa in arm thumb; do
    "$zig" cc -target arm-linux-musleabi -mcpu=generic+v7a -O2 -static -pthread -m$isa "$here/cross_aarch32.c" \
        -o "$out/cross_aarch32_$isa"
    "$zig" cc -target arm-linux-musleabihf -mcpu=cortex_a53 -O2 -static -pthread -m$isa "$here/cross_aarch32.c" \
        -o "$out/cross_aarch32_hf_$isa" -lm
done
# One program for AArch64 and for armhf that execs the other (cross_exec_a32.c).
"$zig" cc -target aarch64-linux-musl -O2 -static "$here/cross_exec_a32.c" -o "$out/cross_exec_a64"
"$zig" cc -target arm-linux-musleabihf -mcpu=cortex_a53 -O2 -static "$here/cross_exec_a32.c" -o "$out/cross_exec_a32"
# Every AArch64 FP and AdvSIMD word, run by the cross path and compared with qemu-aarch64's run.
"$zig" cc -target aarch64-linux-musl -O2 -static -fPIE -pie "$here/cross_aarch64_simd.c" -o "$out/cross_aarch64_simd"
# Darwin programs that need no file of macOS, in Mach-O files (macho_static.py): what a program sees
# of the CPU, signals and threads (darwin_bare.c), and of a fault amid a block (darwin_fault.c), and
# the calls the AArch64 host's tests check (darwin_calls.c, darwin_signal.c, aarch64.sh).
for name in darwin_bare darwin_fault; do
    "$zig" cc -target aarch64-linux-musl -O1 -ffreestanding -fno-stack-protector -fno-sanitize=all -fno-pie -nostdlib \
        -static -Wall -Wextra -Werror -Wl,--image-base=0x100010000 -Wl,-z,max-page-size=16384 "$here/$name.c" \
        -o "$out/$name.elf"
done
for name in darwin_calls darwin_signal; do
    "$zig" cc -target aarch64-freestanding-none -mcpu=generic+pauth -O1 -ffreestanding -fno-stack-protector -nostdlib \
        -static -Wall -Wextra -Werror -Wl,--image-base=0x100004000 -Wl,-z,max-page-size=16384 -Wl,-e,_start \
        "$here/$name.c" -o "$out/$name.elf"
done
"$zig" cc -target aarch64-linux-musl -O2 -static "$here/exec_format.c" -o "$out/exec_format_a64"
"$zig" cc -target x86_64-linux-musl -O2 -static "$here/exec_format.c" -o "$out/exec_format"
for name in darwin_bare darwin_fault darwin_calls darwin_signal; do
    python3 "$here/macho_static.py" "$out/$name.elf" "$out/$name"
    chmod +x "$out/$name"
done
# Linked blocks whose targets change or go away, and signals while linked code spins.
"$zig" cc -target aarch64-linux-musl -O2 -static -Wall -Wextra -Werror "$here/cross_aarch64_link.c" -o "$out/cross_aarch64_link"
# The condition flags at every place a guest can see them (cross_flags.c), for AArch64, ARM and Thumb.
"$zig" cc -target aarch64-linux-musl -O2 -static "$here/cross_flags.c" -o "$out/cross_flags_aarch64"
for isa in arm thumb; do
    "$zig" cc -target arm-linux-musleabihf -mcpu=cortex_a53 -O2 -static -m$isa "$here/cross_flags.c" -o "$out/cross_flags_$isa"
done
# A breakpoint instruction as the SIGTRAP handler sees it (cross_brk.c), for AArch64, ARM and Thumb.
"$zig" cc -target aarch64-linux-musl -O2 -static -Wall -Wextra -Werror "$here/cross_brk.c" -o "$out/cross_brk_aarch64"
for isa in arm thumb; do
    "$zig" cc -target arm-linux-musleabihf -mcpu=cortex_a53 -O2 -static -Wall -Wextra -Werror -m$isa "$here/cross_brk.c" \
        -o "$out/cross_brk_$isa"
done
# AArch64 functions an x86-64 program runs through /dev/vmia-isa (isa_call.c): a position-independent
# blob with its table first (isa_arm.ld), which the program embeds, and the same functions as an
# AArch64 program for qemu-aarch64 (isa_arm.c, ISA_ORACLE).
"$zig" cc -target aarch64-linux-musl -O2 -nostdlib -static -ffreestanding -fno-builtin -fPIE -fno-stack-protector \
    -Wall -Wextra -Werror -Wl,-T,"$here/isa_arm.ld" -Wl,--build-id=none -Wl,-e,0 "$here/isa_arm.c" -o "$out/isa_arm.elf"
"$zig" objcopy -O binary "$out/isa_arm.elf" "$out/isa_arm.bin"
"$zig" cc -target aarch64-linux-musl -O2 -static -Wall -Wextra -Werror -DISA_ORACLE "$here/isa_arm.c" -o "$out/isa_arm_oracle"
"$zig" cc -target x86_64-linux-musl -O1 -static -pthread -Wall -Wextra -Werror -I"$here/../../runtime/core/fs" \
    -DISA_BLOB="\"$out/isa_arm.bin\"" "$here/isa_call.c" -o "$out/isa_call"
# The native bridge without Android (isa_bridge.c): the bridge library itself, loaded by a program that
# plays Android's runtime; its AArch64 half is linked with musl and the test's native methods into one
# static position-independent program. libraries/ is what a class loader's path may name.
ZIG=$zig sh "$runtime/tools/build_guest_bridge.sh" "$out/bridge" >"$out/build_guest_bridge.log" 2>&1 || {
    cat "$out/build_guest_bridge.log"
    exit 1
}
mkdir -p "$out/bridge/libraries"
# shellcheck disable=SC2046 # one path per word; paths contain no spaces
"$zig" cc -target aarch64-linux-musl -O2 -static -fPIE -pie -Wall -Wextra -Werror -I "$runtime/guest/bridge" \
    "$here/isa_bridge_arm.c" $(runtime_target_sources "$runtime" guest-bridge-arm-static) -o "$out/bridge/arm64/vmia_bridge_arm"
cp "$out/bridge/arm64/vmia_bridge_arm" "$out/bridge/libraries/libarm.so"
"$zig" cc -target x86_64-linux-musl -dynamic -O1 -Wall -Wextra -Werror -I "$runtime/guest/bridge" \
    "$here/isa_bridge.c" -o "$out/bridge/isa_bridge"
# 32-bit ARM programs in an AArch64 process (runtime/refactor/58-aarch32.md), as A32 and as Thumb-2 code.
for arch in arm thumb; do
    "$zig" cc -target $arch-linux-musleabihf -mcpu=cortex_a15 -O1 -static -Wall -Wextra -Werror -pthread \
        "$here/arm32.c" -o "$out/arm32_$arch"
done
"$zig" cc -target aarch64-linux-musl -O1 -static -Wall -Wextra -Werror "$here/arm32.c" -o "$out/arm32_from64"
# Code that changes as it runs, as a JIT compiler's.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/jit.c" -o "$out/jit"
# Direct calls and returns, which a translation may follow into the callee (follow.c).
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/follow.c" -o "$out/follow"
# The instance broker and the worker's system call filter (host/linux/syscall_filter.h) in real host
# processes, against core/ and the Linux host layer (sources.txt, linux-host-tests); and the guest
# machine macOS's launcher reads before it starts an instance (host/posix/program_machine.h).
. "$runtime/tools/objects.sh"
objects_init "$runtime"
host_sources=$(runtime_target_sources "$runtime" linux-host-tests)
# shellcheck disable=SC2046,SC2086 # one path or flag per word; paths contain no spaces
if ! objects_compile "$out/broker-obj" "${CC:-cc}" -std=c11 -D_GNU_SOURCE -O1 -Wall -Wextra -Werror -I "$runtime" \
        $(runtime_target_cflags "$runtime" linux-host-tests) -- $host_sources "$here/broker.c" "$here/syscall_filter.c" \
        "$here/program_machine.c" >/dev/null; then
    # shellcheck disable=SC2086
    objects_failed "$out/broker-obj" $host_sources "$here/broker.c" "$here/syscall_filter.c" "$here/program_machine.c"
    exit 1
fi
objects=$(for source in $host_sources; do objects_name "$out/broker-obj" "$source"; done)
for test in broker syscall_filter program_machine; do
    # shellcheck disable=SC2086
    "${CC:-cc}" "$(objects_name "$out/broker-obj" "$here/$test.c")" $objects -lpthread -o "$out/$test"
done
fi
vmia=$built/vmia
# The state directory is this run's own: its instances' names and what it keeps are not the user's.
export VMIA_HOME=$out/home
# Translations kept for later instances (runtime/refactor/30-persistent-translations.md) only where a
# test asks for them (shadow-cache-*): every other test starts from what its own instance translates,
# as its statistics expect. LINUX_TEST_NO_SHARE=1 runs every guest with --debug shadow-no-share.
sharing=1
[ "${LINUX_TEST_NO_SHARE:-}" = 1 ] && sharing=0
# LINUX_TEST_RUN_OPTIONS: words put before every test's own options of `vmia run`, such as
# "--debug window=chunked" to run the whole suite with every guest process of an instance in one host
# process (runtime/refactor/22-single-process.md, section 15); a test's own setting of the same key
# comes later and holds. Tests that need a host fork or a single process can fail with it; the
# section lists what does.
run_options=${LINUX_TEST_RUN_OPTIONS:-}
# The words that run a guest and restore one; paths contain no spaces.
run="$vmia run $run_options --debug no-translation-cache"
restore="$vmia restore --debug no-translation-cache"
[ "$sharing" = 1 ] || run="$run --debug shadow-no-share" restore="$restore --debug shadow-no-share"
# A root's MODE for a cache policy's name.
root_mode() { case $1 in immutable) echo immutable ;; *) echo "cache=$1" ;; esac; }

# Every program is built before any part starts: the parts only run them.
# The run that built starts the parts, each in its own directory, and reports
# them together.
if [ -z "$part" ] && [ "${LINUX_TEST_PARTS:-}" != all ]; then
    parts=${LINUX_TEST_PARTS:-shadow shared}
    for name in $parts; do
        LINUX_TEST_PART=$name LINUX_TEST_BUILT=$out sh "$0" "$out/part-$name" >"$out/part-$name.log" 2>&1 &
        eval "pid_$name=\$!"
    done
    total=0 failed=
    for name in $parts; do
        eval "wait \$pid_$name" || failed="$failed part-$name"
        grep -v '^linux engine tests' "$out/part-$name.log" || true
        count=$(sed -n 's/^linux engine tests: \([0-9]*\) passed$/\1/p' "$out/part-$name.log")
        total=$((total + ${count:-0}))
        sed -n 's/^linux engine tests failed://p' "$out/part-$name.log" | tr ' ' '\n' | sed '/^$/d' >>"$out/failed.list"
    done
    for name in $parts; do cat "$out/part-$name/selected.list" 2>/dev/null || :; done >"$out/selected.list"
    if [ -n "$failed" ]; then
        # A part that stopped before its verdict names no test, so the parts that failed are named too.
        printf 'linux engine tests failed:%s%s\n' "$failed" "$(tr '\n' ' ' <"$out/failed.list" | sed 's/^/ /;s/ $//')"
        exit 1
    fi
    printf 'linux engine tests: %d passed\n' "$total"
    exit 0
fi
[ -n "$part" ] || part=all
# The group the tests that follow are in, for their shard (LINUX_TEST_SHARD; see above).
shard_group() { # [name]
    group=${1:-}
}
group=
: >"$out/selected.list"
listed=' '
# Whether this run's part and shard have the test NAME; the first time it has, NAME goes into
# selected.list.
selected() { # name
    if [ -n "${LINUX_TEST_ONLY:-}" ]; then
        case " $LINUX_TEST_ONLY " in *" $1 "*) ;; *) return 1 ;; esac
    fi
    if [ "$linux_shard_count" -gt 1 ]; then
        # The family: the name's first word, after the engine's prefix.
        family=${1#shadow-}
        linux_shard_has "${group:-${family%%-*}}" || return 1
    fi
    case $part in
        all) ;;
        *)
            case $1 in
                shadow-*) test "$part" = shadow || return 1 ;;
                *) test "$part" = shared || return 1 ;;
            esac
            ;;
    esac
    case $listed in
        *" $1 "*) ;;
        *) listed="$listed$1 " && printf '%s\n' "$1" >>"$out/selected.list" ;;
    esac
}

failed=
passed=0
. "$here/../flaky/flaky.sh"
flaky_init "$(CDPATH= cd -- "$here/../.." && pwd)" linux "$out" \
    "LINUX_TEST_ONLY={case}${VMIA_TEST_ROOTFS:+ VMIA_TEST_ROOTFS=$VMIA_TEST_ROOTFS} sh tests/linux/run.sh OUT"
host_tree() { # pid: the process and every process under it, one per line
    printf '%s\n' "$1"
    for child in $(cat /proc/"$1"/task/*/children 2>/dev/null); do host_tree "$child"; done
}
# A run that has not ended after EXPECT_HUNG seconds hung: it is ended and fails as such, so that a
# lost wake-up fails the check instead of leaving it running for ever. It says nothing of how long a
# guest may take: the limit is far above any test's run, and a test that waits for something to
# happen waits without one. The command may be a function of this script, so it runs in a subshell,
# and what is ended is that subshell's tree of host processes: stopped first, so that none forks
# out of it, then killed.
EXPECT_HUNG=1200
watched() { # stdout stderr command...: runs the command; sets hung=1 if it had to be ended
    watched_out=$1 watched_err=$2
    shift 2
    hung=
    rm -f "$out/.hung"
    # In a list with ||, as expect ran its command before it was watched: set -e does not end a
    # function at its first failing command.
    { "$@" || exit "$?"; } >"$watched_out" 2>"$watched_err" </dev/null &
    watched_job=$!
    (
        trap 'kill "$nap" 2>/dev/null; exit 0' TERM
        sleep "$EXPECT_HUNG" & nap=$!
        wait "$nap"
        : >"$out/.hung"
        # What they are doing, for the failed output kept: were they stuck or slow, and where.
        # shellcheck disable=SC2046 # one pid per word
        if command -v python3 >/dev/null 2>&1; then
            python3 "$here/../flaky/state.py" $(host_tree "$watched_job") >"$out/.hung" 2>&1 || :
        fi
        # shellcheck disable=SC2046
        kill -STOP $(host_tree "$watched_job") 2>/dev/null || :
        # shellcheck disable=SC2046
        kill -KILL $(host_tree "$watched_job") 2>/dev/null || :
    ) &
    watched_dog=$!
    watched_status=0
    wait "$watched_job" || watched_status=$?
    kill -TERM "$watched_dog" 2>/dev/null || :
    wait "$watched_dog" 2>/dev/null || :
    if [ -e "$out/.hung" ]; then
        cat "$out/.hung" >>"$watched_err"
        rm -f "$out/.hung"
        hung=1
        # For the failed output kept, and a registered hang's signature (tests/flaky/known.txt).
        printf 'harness: hung after %s s; last line: %s\n' "$EXPECT_HUNG" "$(tail -n 1 "$watched_out")" >>"$watched_err"
    fi
    return "$watched_status"
}
# One run of a test: its status is the expected one, and it did not hang.
expect_attempt() { # name expected-status command...
    attempt_name=$1 attempt_expected=$2
    shift 2
    status=0
    watched "$out/$attempt_name.out" "$out/$attempt_name.err" "$@" || status=$?
    [ -z "$hung" ] && [ "$status" -eq "$attempt_expected" ]
}
# The words, quoted for eval: expect keeps its test's command for a rerun that expect_line asks.
quoted() {
    for word in "$@"; do
        case $word in
            *\'*) printf "'%s' " "$(printf '%s' "$word" | sed "s/'/'\\\\''/g")" ;;
            *) printf "'%s' " "$word" ;;
        esac
    done
}
expect() { # name expected-status command...
    selected "$1" || return 0
    name=$1 expected=$2
    shift 2
    last_name=$name last_expected=$expected last_command=$(quoted "$@")
    if expect_attempt "$name" "$expected" "$@"; then
        passed=$((passed + 1))
        printf '%s: ok\n' "$name"
        return
    elif [ -n "$hung" ]; then
        printf '%s: attempt 1 failed (hung: still running after %s s; its last output below)\n' "$name" "$EXPECT_HUNG"
    else
        printf '%s: attempt 1 failed (status %s, expected %s)\n' "$name" "$status" "$expected"
    fi
    sed 's/^/    /' "$out/$name.out" "$out/$name.err" | tail -n 30
    if flaky_retry "$name" "$out/$name.out $out/$name.err" expect_attempt "$name" "$expected" "$@"; then
        passed=$((passed + 1))
    else
        failed="$failed $name"
    fi
}
# A rerun of the last test expect ran, then CHECK: for a check of its output that failed.
rerun_and() { # check...
    eval "expect_attempt \"\$last_name\" \"\$last_expected\" $last_command" && "$@"
}
# After a check of test NAME's output failed: whether a rerun of the test passes it (a registered
# flake), or the failure stands. Only the last test expect ran can run again.
recheck() { # name failure check...
    recheck_name=$1 recheck_failure=$2
    shift 2
    if [ "$recheck_name" = "${last_name:-}" ] &&
            flaky_retry "$recheck_name" "$out/$recheck_name.out $out/$recheck_name.err" rerun_and "$@"; then
        passed=$((passed + 1))
    else
        failed="$failed $recheck_failure"
    fi
}
# Whether the last run of test NAME wrote a line matching PATTERN to stdout or stderr.
has_line() { # name stdout|stderr pattern
    grep -qx -- "$3" "$out/$1.$(test "$2" = stdout && echo out || echo err)"
}
expect_line() { # name stdout|stderr pattern
    selected "$1" || return 0
    if has_line "$@"; then
        passed=$((passed + 1))
    else
        printf '%s: attempt 1 failed (no %s line "%s")\n' "$1" "$2" "$3"
        sed 's/^/    /' "$out/$1.out" "$out/$1.err" | tail -n 30
        recheck "$1" "$1-$2" has_line "$@"
    fi
}
# Whether the last run of test NAME wrote no line matching PATTERN.
lacks_line() { # name stdout|stderr pattern
    ! has_line "$@"
}
expect_no_line() { # name stdout|stderr pattern
    selected "$1" || return 0
    if lacks_line "$@"; then
        passed=$((passed + 1))
    else
        printf '%s: attempt 1 failed (a %s line "%s")\n' "$1" "$2" "$3"
        grep -x -- "$3" "$out/$1.$(test "$2" = stdout && echo out || echo err)" | sed 's/^/    /' | head -n 10
        recheck "$1" "$1-$2" lacks_line "$@"
    fi
}

# The program's expectations are Linux's: check them on the host kernel first.
for program in smoke smoke_pie smoke_dynamic; do
    expect "$program-host" 0 env SMOKE_ENV=yes "$out/$program"
done
expect lazy-readers-host 0 timeout 15 "$out/snapshot" lazy-readers
expect_line lazy-readers-host stdout 'readers done'
peer_clock_host() {
    rm -f "$out/peer-clock-host.time" "$out/peer-clock-host.time.spawn"
    "$out/snapshot" peer-clock "$out/peer-clock-host.time" &
    reader=$!
    "$out/snapshot" clock-now "$out/peer-clock-host.time"
    wait "$reader"
}
expect peer-clock-host 0 peer_clock_host
expect_line peer-clock-host stdout 'peer clock kept'
expect_line peer-clock-host stdout 'spawned clock kept'
expect spawn-host 0 "$out/spawn"
expect fork-blocked-host 0 timeout 60 "$out/fork_blocked"
expect exec-blocked-host 0 timeout 60 "$out/fork_blocked" exec
expect pidfd-host 0 timeout 60 "$out/pidfd"
expect ptrace-host 0 timeout 60 "$out/ptrace"
expect ptrace-syscall-host 0 timeout 60 "$out/ptrace_syscall"
expect proc-fdinfo-host 0 "$out/proc_fdinfo"
expect poll-normal-readiness-host 0 "$out/poll_normal_readiness"
expect clone-thread-files-host 0 timeout 30 "$out/android-clone-thread-files"
expect stack-teardown-host 0 timeout 30 "$out/android-stack-teardown"
expect thread-priority-host 0 timeout 30 "$out/android-thread-priority"
expect ioprio-host 0 timeout 30 "$out/android-ioprio"
# Root on the host mounts its own hierarchies (a named v1 one, cgroup2, cpuset); otherwise it skips.
expect cgroup-host 0 timeout 30 "$out/android-cgroup"
# Root on the host mounts tracefs of its own and writes markers into the machine's buffer; otherwise it skips.
expect tracefs-host 0 timeout 30 "$out/android-tracefs"
# Root on the host mounts debugfs of its own; its "tracing" is tracefs (the machine's buffer).
expect debugfs-tracing-host 0 timeout 30 "$out/android-debugfs-tracing"
expect memcg-events-host 0 timeout 30 "$out/android-memcg-events"
# lmkd's view of memory: meminfo, zoneinfo, vmstat and PSI triggers (a root without
# CAP_SYS_RESOURCE, a container's, is checked as unprivileged).
expect memory-report-host 0 timeout 30 "$out/android-memory-report"
expect psi-memory-host 0 timeout 30 "$out/android-psi-memory"
# The host's own log is only read: "own" (reading it away, clearing it) is the instance's alone.
expect syslog-host 0 timeout 30 "$out/android-syslog"
# Natively only PID namespaces of its own reboot (their init ends as by SIGHUP or SIGINT).
expect reboot-host 0 timeout 30 "$out/android-reboot"
expect clone-process-shared-host 0 timeout 30 "$out/android-clone-process-shared"
expect futex-private-process-host 0 timeout 30 "$out/android-futex-private-process"
expect vfork-shared-files-exec-host 0 timeout 30 "$out/android-vfork-shared-files-exec"
expect child-signal-host 0 timeout 30 "$out/android-child-signal"
# A machine with a framebuffer of its own would have the program paint it and wait for a touch
# nobody gives: it is run natively only where there is none, and skips (77).
if [ ! -e /dev/fb0 ]; then
    expect screen-host 77 timeout 30 "$out/android-screen" screen 64 48 10 20
else
    printf 'screen-host: skipped (this machine has a /dev/fb0 the test would paint)\n'
fi

# The engine (runtime/host/linux/engine.h) runs the programs.
expect shadow-fork-blocked 0 timeout 60 $run --root / "$out/fork_blocked"
expect shadow-exec-blocked 0 timeout 60 $run --root / "$out/fork_blocked" exec
expect shadow-pidfd 0 timeout 60 $run --root / "$out/pidfd"
expect shadow-ptrace 0 timeout 60 $run --root / "$out/ptrace"
expect shadow-ptrace-syscall 0 timeout 60 $run --root / "$out/ptrace_syscall"
expect shadow-android-devices 0 timeout 30 $run --root / "$out/android-devices"
expect shadow-ia32-android-devices 0 timeout 30 $run --root / "$out/ia32_android_devices"
expect shadow-android-binder-interrupt 0 timeout 30 $run --root / "$out/android-binder-interrupt"
expect shadow-android-binder-isolation 0 timeout 30 $run --root / "$out/android-binder-isolation"
# Descriptors carried over Binder while the broker takes in the ends of orphans: no transaction
# asks the broker with the Binder lock held, which the broker waits for as it reaps (the instance
# stopped for good; runtime/refactor/43-android-devices.md, "在途文件与 broker").
expect shadow-android-binder-fd-reap 0 timeout 60 $run --root / "$out/android-binder-fd-reap"
expect shadow-android-clone-thread-files 0 timeout 30 $run --root / "$out/android-clone-thread-files"
# A thread that unmaps its own stack and exits (bionic's pthread_exit): the way back from the
# munmap writes nothing below the guest's stack pointer, or does without when it cannot.
expect shadow-android-stack-teardown 0 timeout 30 $run --root / "$out/android-stack-teardown"
expect_line shadow-android-stack-teardown stdout PASSED
# As the guest's root, which gives itself RLIMIT_NICE and then gives root up.
expect shadow-android-thread-priority 0 timeout 30 $run --user 0 --root / "$out/android-thread-priority"
expect_line shadow-android-thread-priority stdout PASSED
expect shadow-android-ioprio 0 timeout 30 $run --user 0 --root / "$out/android-ioprio"
expect_line shadow-android-ioprio stdout PASSED
expect shadow-android-ioprio-user 0 timeout 30 $run --user 1000 --root / "$out/android-ioprio"
expect_line shadow-android-ioprio-user stdout PASSED
expect shadow-android-syslog 0 timeout 30 $run --user 0 --root / "$out/android-syslog" own
expect_line shadow-android-syslog stdout PASSED
expect shadow-android-cgroup 0 timeout 60 $run --user 0 --root / "$out/android-cgroup" strict
expect_line shadow-android-cgroup stdout PASSED
expect shadow-android-tracefs 0 timeout 60 $run --user 0 --root / "$out/android-tracefs" strict
expect_line shadow-android-tracefs stdout PASSED
expect shadow-android-debugfs-tracing 0 timeout 60 $run --user 0 --root / "$out/android-debugfs-tracing" strict
expect_line shadow-android-debugfs-tracing stdout PASSED
expect shadow-android-memcg-events 0 timeout 60 $run --user 0 --root / "$out/android-memcg-events" strict
expect_line shadow-android-memcg-events stdout PASSED
expect shadow-android-memory-report 0 timeout 60 $run --root / "$out/android-memory-report"
expect_line shadow-android-memory-report stdout PASSED
expect shadow-android-psi-memory 0 timeout 60 $run --user 0 --root / "$out/android-psi-memory"
expect_line shadow-android-psi-memory stdout PASSED
# The instance's screen (core/instance/screen.h): /dev/fb0 painted, shown by the headless display
# (its frame in a PNG) and a click there read from /dev/input/event0 as a touch.
expect shadow-android-screen 0 timeout 60 $run --gui=headless,screen=64x48,wayland=off --debug gui-tap=10,20 \
    --debug gui-dump-png="$out/android-screen.png" --root / "$out/android-screen" screen 64 48 10 20
expect_line shadow-android-screen stdout "screen ok"
if command -v python3 >/dev/null 2>&1; then
    expect shadow-android-screen-frame 0 python3 "$here/../android/screen_png.py" "$out/android-screen.png" 64 48
else
    printf 'shadow-android-screen-frame: skipped (no python3 to read the PNG)\n'
fi
expect shadow-android-reboot 0 timeout 30 $run --user 0 --root / "$out/android-reboot"
expect_line shadow-android-reboot stdout PASSED
# A reboot of the instance's own namespace ends the instance as its init: by SIGINT (a power off,
# 130) or SIGHUP (a restart, 129). sh -c makes that a status.
expect shadow-android-reboot-poweroff 130 sh -c '"$@"; exit $?' sh timeout 30 $run --user 0 --root / "$out/android-reboot" instance-poweroff
expect_line shadow-android-reboot-poweroff stdout REBOOTING
expect shadow-android-reboot-restart 129 sh -c '"$@"; exit $?' sh timeout 30 $run --user 0 --root / "$out/android-reboot" instance-restart
expect_line shadow-android-reboot-restart stdout REBOOTING
# The system clock, the time zone, the RTC and the alarm clocks, as the instance's root. Not run on
# the host: it would set the host's clock (the instance's is its own, core/task/clock.h).
expect shadow-clock-set 0 timeout 30 $run --user 0 --root / "$out/clock_set"
expect_line shadow-clock-set stdout PASSED
expect_line shadow-clock-set stdout "rtc yes"
expect shadow-android-clone-process-shared 0 timeout 30 $run --debug window=chunked --root / "$out/android-clone-process-shared"
expect shadow-android-futex-private-process 0 timeout 30 $run --debug window=chunked --root / "$out/android-futex-private-process"
expect shadow-android-vfork-shared-files-exec 0 timeout 30 $run --debug window=chunked --root / "$out/android-vfork-shared-files-exec"
expect shadow-android-child-signal 0 timeout 30 $run --debug window=chunked --root / "$out/android-child-signal"
expect shadow-android-init-fs 0 timeout 30 $run --root / "$out/android-init-fs"
expect shadow-proc-fdinfo 0 $run --root / "$out/proc_fdinfo"
expect shadow-eventfd-write-size 0 $run --root / "$out/eventfd_write_size"
expect shadow-epoll-nested-edge 0 $run --root / "$out/epoll_nested_edge"
expect shadow-epoll-exclusive-fifo 0 $run --root / "$out/epoll_exclusive" fork fifo
expect shadow-epoll-exclusive-fifo-eof 0 $run --root / "$out/epoll_exclusive" eof fifo
expect shadow-poll-revents-copyout 0 $run --root / "$out/poll_revents_copyout"
expect shadow-poll-normal-readiness 0 $run --root / "$out/poll_normal_readiness"
expect shadow-select-fdset-words 0 $run --root / "$out/select_fdset_words"
expect shadow-select-timeval 0 $run --root / "$out/select_timeval"
# madvise and mincore as Linux's (core/mm/mm.h, MmHost.advise), natively too: the oracle.
expect native-madvise-discard 0 "$out/madvise_discard"
expect shadow-madvise-discard 0 $run --root / "$out/madvise_discard"
for program in smoke smoke_pie smoke_dynamic; do
    test_name=shadow-$program
    # The broker checks import a sibling's descriptor through the worker's test-only ioctls.
    expect "$test_name" 0 $run -e SMOKE_ENV=yes -e SMOKE_TEST_HOOKS=1 --debug test-hooks --root / "$out/$program"
    if selected "$test_name" && { ! grep -qx PASSED "$out/$test_name.out" || ! grep -qx 'smoke stderr' "$out/$test_name.err"; }; then
        printf '%s: FAILED (output)\n' "$test_name"
        failed="$failed $test_name-output"
    fi
    expect "$test_name-exit" 42 $run --root / "$out/$program" exit 42
    # A fault with no guest handler ends the process with SIGSEGV, as on Linux.
    expect "$test_name-fault" 139 sh -c '"$@"; exit $?' sh $run --root / "$out/$program" fault
done
# The Linux host adds thread and pager state to the shadow engine's fault trace.
expect shadow-fault-trace 139 sh -c '"$@"; exit $?' sh \
    $run --debug shadow-faults --root / "$out/smoke" fault
expect_line shadow-fault-trace stderr 'vmia-x86-shadow: guest fault tid=[0-9][0-9]* signal=11 .* lazy=0 missing=0 ready=0 last_retry_matches=0'
# The IR's interpreter as the engine (--debug interp, runtime/refactor/37-ir.md): the same program,
# threads, fork, exec, signals and faults included, with no translator.
expect shadow-interp-smoke 0 timeout 120 $run --debug interp --cpu x86-64-v2 -e SMOKE_ENV=yes --root / "$out/smoke"
expect_line shadow-interp-smoke stdout PASSED
# A kick that comes before a thread has its registers, between its attach to the engine and its
# start (worker/linux_x86_64.c, run_on_dispatch_stack): --debug attach-kick sends one to every
# thread, and each goes on, its safe point answering it. The engine once took the state for one in
# translated code and ended the worker with SIGSEGV (refactor/05-engine.md, "附着之后的踢").
expect shadow-attach-kick-smoke 0 $run --debug attach-kick -e SMOKE_ENV=yes --root / "$out/smoke"
expect_line shadow-attach-kick-smoke stdout PASSED
# A kick whose signal comes after the thread has answered it (host/linux/shadow_x86_64.c, shadow_kick):
# --debug kick-gap holds each signal back, so that a waiting thread always has. It once left the
# thread marked for good, and its wait started again for ever (refactor/05-engine.md, "迟到的踢").
expect kick-wait-host 0 "$out/kick_wait"
expect shadow-kick-wait 0 $run --root / "$out/kick_wait"
for engine in kick-gap=500 interp; do
    expect "shadow-kick-wait-$engine" 0 $run --debug "$engine" --cpu x86-64-v2 --root / "$out/kick_wait"
done
# The x87 (x87.c): natively, as the shadow engine runs it (natively too), and through the IR's
# helpers (arch/x86_64/x87.h): arithmetic, the transcendental functions, #MF and its frame.
expect x87-host 0 "$out/x87"
expect shadow-x87 0 $run --root / "$out/x87"
expect shadow-interp-x87 0 timeout 120 $run --debug interp --cpu x86-64-v2 --root / "$out/x87"
expect_line shadow-interp-x87 stdout PASSED
# SSE floating point (sse_float.c): every rounding mode, FTZ, DAZ and MXCSR's flags, as the CPU has
# them; the shadow engine runs it natively, the interpreter through arch/x86_64/sse.c
# (runtime/refactor/37-ir.md, section 5).
same_output() { cmp -s "$2" "$out/$1.out"; } # name file
expect_same() { # name file: the last run of test NAME printed what FILE holds
    selected "$1" || return 0
    if same_output "$@"; then
        passed=$((passed + 1))
    else
        printf '%s: attempt 1 failed (not the native output)\n' "$1"
        diff "$2" "$out/$1.out" | head -n 20 | sed 's/^/    /'
        recheck "$1" "$1-output" same_output "$@"
    fi
}
expect shadow-sse-float 0 $run --root / "$out/sse_float"
expect_same shadow-sse-float "$out/sse_float.want"
expect shadow-interp-sse-float 0 timeout 300 $run --debug interp --cpu x86-64-v2 --root / "$out/sse_float"
expect_same shadow-interp-sse-float "$out/sse_float.want"
# The gates of the IDT as Linux sets them up for a 64-bit process (int_gates.c): the shadow engine's
# emulation of INT n and ICEBP (engine/shadow/x86_64_system.c), the IR's (arch/x86_64/lift.c and
# cpu_state.c; runtime/refactor/37-ir.md, section 3.1).
expect shadow-int-gates 0 $run --root / "$out/int_gates"
expect_same shadow-int-gates "$out/int_gates.want"
expect shadow-interp-int-gates 0 timeout 120 $run --debug interp --cpu x86-64-v2 --root / "$out/int_gates"
expect_same shadow-interp-int-gates "$out/int_gates.want"
# Length before validity, and the page fault of an instruction cut short (insn_fetch.c): the shadow
# engine's fetch (engine/shadow/x86_64_system.c, fetch_instruction; x86_64.c across mappings), the IR's
# (arch/x86_64/lift.c, x86_cpu_fetch_fault); runtime/refactor/37-ir.md, section 3.3.
expect shadow-insn-fetch 0 timeout 120 $run --root / "$out/insn_fetch"
expect_same shadow-insn-fetch "$out/insn_fetch.want"
expect shadow-interp-insn-fetch 0 timeout 120 $run --debug interp --cpu x86-64-v2 --root / "$out/insn_fetch"
expect_same shadow-interp-insn-fetch "$out/insn_fetch.want"
# The guest's XSAVE family as a v3 CPU has it: the host's XSAVE, and the engine's emulation of it for
# a host without one (Rosetta 2; --debug shadow-emulate-xsave), which must print the same; glibc's
# lazy binding saves the vector registers with XSAVE then (runtime/refactor/06-hosts.md 6.4.7).
expect shadow-xsave 0 $run --cpu x86-64-v3-crypto --root / "$out/xsave"
expect_line shadow-xsave stdout PASSED
selected shadow-xsave && cp "$out/shadow-xsave.out" "$out/xsave.want"
expect shadow-xsave-emulated 0 $run --cpu x86-64-v3-crypto --debug shadow-emulate-xsave --root / "$out/xsave"
expect_same shadow-xsave-emulated "$out/xsave.want"
expect shadow-xsave-emulated-dynamic 0 $run --cpu x86-64-v3-crypto --debug shadow-emulate-xsave --root / "$out/xsave_dynamic"
expect_line shadow-xsave-emulated-dynamic stdout PASSED
expect "shadow-spawn" 0 $run --root / "$out/spawn"
expect_line "shadow-spawn" stdout PASSED

# Process creation, waits, pipes and signals between processes (inprocess.c), and with guest windows
# (--debug window=chunked and =linear), where fork and a vfork child's execve make the child in the
# same host process: the same, and spawn.c's loops, and a shell's pipelines and subshells.
expect inprocess-host 0 "$out/inprocess" "$out/inprocess"
expect_line inprocess-host stdout PASSED
expect shadow-inprocess 0 timeout 300 $run --root / "$out/inprocess" "$out/inprocess"
expect_line shadow-inprocess stdout PASSED
expect shadow-inprocess-window 0 timeout 300 $run --debug window=chunked --root / "$out/inprocess" "$out/inprocess"
expect_line shadow-inprocess-window stdout PASSED
expect shadow-inprocess-window-linear 0 timeout 300 $run --debug window=linear --root / "$out/inprocess" "$out/inprocess"
expect_line shadow-inprocess-window-linear stdout PASSED
# The same with the base in r15, Windows' variant (--debug window-variant=reg, arch/x86_64/window.h).
expect shadow-inprocess-window-reg 0 timeout 300 $run --debug window=linear --debug window-variant=reg --root / \
    "$out/inprocess" "$out/inprocess"
expect_line shadow-inprocess-window-reg stdout PASSED
expect shadow-inprocess-window-spawn 0 timeout 300 $run --debug window=chunked --root / "$out/spawn"
expect_line shadow-inprocess-window-spawn stdout PASSED
# What Linux keeps per process that a host process running several has once (process_state.c; 22-single-
# process.md, 15.6.1): each process's CPU time (getrusage, times, the CPU clocks, what a parent's wait
# sees), the signals a signalfd reads (the reader's, inherited or passed with SCM_RIGHTS), the
# PROT_NONE pages a fork copies, and whose memory /proc/PID/mem reads; natively, in the worker without
# windows and in both kinds of window. And pidfds of threads and ptrace (a SIGKILL that ends a stopped
# tracee, /proc/PID/mem read by another process) in both kinds of window.
expect process-state-host 0 "$out/process_state" "$out/process_state"
expect_line process-state-host stdout PASSED
expect shadow-process-state 0 timeout 300 $run --root / "$out/process_state" "$out/process_state"
expect_line shadow-process-state stdout PASSED
for window in chunked linear; do
    expect shadow-process-state-window-$window 0 timeout 300 $run --debug window=$window --root / \
        "$out/process_state" "$out/process_state"
    expect_line shadow-process-state-window-$window stdout PASSED
    expect shadow-pidfd-window-$window 0 timeout 60 $run --debug window=$window --root / "$out/pidfd"
    expect shadow-ptrace-window-$window 0 timeout 60 $run --debug window=$window --root / "$out/ptrace"
    expect shadow-ptrace-syscall-window-$window 0 timeout 60 $run --debug window=$window --root / \
        "$out/ptrace_syscall"
done
# Hybrid execution is not for a guest window (refactor/44-hybrid-native.md): its signal shells take GS
# for the thread block, so the worker does not turn it on by itself for a window (the breakpoint of
# shadow-ptrace-window-* ended in a host SIGSEGV when it did), and refuses the two together.
expect shadow-window-hybrid-refused 125 $run --debug window=chunked --debug shadow-hybrid --root / "$out/ptrace"
expect_line shadow-window-hybrid-refused stderr 'vmia: --debug shadow-hybrid: does not run with --debug window'
# A fork child's private file mappings (written, dropped, protected, moved pages, a file written after
# the fork) and the memory of processes that get the window of one that ended (fork_file.c): natively,
# and in the worker without windows, in both kinds of window in-process, and with host forks.
mkdir -p "$out/fork-file-native" "$out/fork-file-shadow"
expect fork-file-host 0 "$out/fork_file" "$out/fork-file-native" "$out/fork_file"
expect_line fork-file-host stdout PASSED
expect shadow-fork-file 0 timeout 300 $run --root / "$out/fork_file" "$out/fork-file-shadow" "$out/fork_file"
expect_line shadow-fork-file stdout PASSED
for window in 1 linear host; do
    settings="--debug window=$window"
    [ "$window" = 1 ] && settings="--debug window=chunked"
    [ "$window" = host ] && settings="--debug window=chunked --debug window-fork=host"
    expect shadow-fork-file-window-$window 0 timeout 300 $run $settings --root / "$out/fork_file" \
        "$out/fork-file-shadow" "$out/fork_file"
    expect_line shadow-fork-file-window-$window stdout PASSED
done
if [ -n "${VMIA_TEST_ROOTFS:-}" ]; then
    expect shadow-inprocess-window-sh 0 timeout 300 $run --debug window=chunked --root "$VMIA_TEST_ROOTFS" /bin/sh -c \
        'i=0; while [ $i -lt 50 ]; do i=$((i+1)); x=$(echo $i); done; echo $x;
         echo abc | tr a-z A-Z | cat; (exit 3); echo sub=$?;
         sleep 5 & kill $!; wait $!; echo killed=$?;
         for j in 1 2 3 4; do (echo c$j) & done; wait; echo done'
    expect_line shadow-inprocess-window-sh stdout 50
    expect_line shadow-inprocess-window-sh stdout ABC
    expect_line shadow-inprocess-window-sh stdout sub=3
    expect_line shadow-inprocess-window-sh stdout killed=143
    expect_line shadow-inprocess-window-sh stdout done
fi
# With guest windows every engine of the host process shares the instance's translations, through a
# view of the shared banks of its own, and a fork child starts from what its parent shares
# (refactor/22-single-process.md, section 15.8; share_fork.c): whatever a process does to its code
# (patches its image, rewrites code it wrote, maps other files over it, runs another program at the
# same address), neither it nor its children run another process's code. Natively, in the worker,
# and in both kinds of window, in-process and with host forks.
for mode in patch jit files programs; do
    argument=
    [ "$mode" = programs ] && argument="$out/share_fork2"
    expect share-fork-$mode-host 0 "$out/share_fork" $mode $argument
    expect shadow-share-fork-$mode 0 timeout 300 $run --root / "$out/share_fork" $mode $argument
    expect_line shadow-share-fork-$mode stdout PASSED
    for window in 1 linear host; do
        settings="--debug window=$window"
        [ "$window" = 1 ] && settings="--debug window=chunked"
        [ "$window" = host ] && settings="--debug window=chunked --debug window-fork=host"
        expect shadow-share-fork-$mode-window-$window 0 timeout 300 $run $settings --root / "$out/share_fork" $mode $argument
        expect_line shadow-share-fork-$mode-window-$window stdout PASSED
    done
done
if [ -x /bin/bash ]; then
    expect shadow-inprocess-window-bash 0 timeout 300 $run --debug window=chunked --root / /bin/bash -c \
        'for i in $(seq 1 30); do echo $i; done | sort -n | tail -1; x=$(ls / | wc -l); [ "$x" -gt 0 ] && echo listed'
    expect_line shadow-inprocess-window-bash stdout 30
    expect_line shadow-inprocess-window-bash stdout listed
fi
# With every guest process in one host process, the broker is a thread of it (refactor/13-broker.md,
# section 13): an instance is exactly one host process. host_processes runs a command and samples
# the host processes in the tree of the pid it launched, through /proc's parent links, while it runs.
host_processes() { # command...: prints the most seen at once, then the command's status
    "$@" >/dev/null 2>&1 </dev/null &
    launched=$! most=0
    while kill -0 "$launched" 2>/dev/null; do
        seen=$(for stat in /proc/[0-9]*/stat; do
                   line=$(cat "$stat" 2>/dev/null) || continue
                   pid=${stat#/proc/} && pid=${pid%/stat}
                   fields=${line##*\) }
                   echo "$pid ${fields#* }"
               done | awk -v root="$launched" '{ parent[$1] = $2 }
                   END { count = 0
                         for (pid in parent) for (at = pid; at != "" && at > 1; at = parent[at]) if (at == root) { ++count; break }
                         print count }')
        [ "$seen" -gt "$most" ] && most=$seen
        sleep 0.05
    done
    ended=0 # not $status, which is expect's
    wait "$launched" || ended=$?
    echo "host processes $most"
    echo "status $ended"
}
if [ -n "${VMIA_TEST_ROOTFS:-}" ]; then
    # (env runs vmia in its own place: the launched pid is the instance's.)
    expect shadow-inprocess-window-one-host-process 0 host_processes \
        $run --debug window=chunked --root "$VMIA_TEST_ROOTFS" /bin/sh -c \
        'sleep 1 & sleep 1 & echo a | tr a b | cat; seq 1 500 | sort -n | tail -1; wait; sleep 1 | cat; exit 3'
    expect_line shadow-inprocess-window-one-host-process stdout 'host processes 1'
    expect_line shadow-inprocess-window-one-host-process stdout 'status 3'
    # The instance's status is pid 1's, a signal's too.
    expect shadow-inprocess-window-killed 143 timeout 120 $run --debug window=chunked --root "$VMIA_TEST_ROOTFS" \
        /bin/sh -c 'echo a | cat; sleep 5 & kill -TERM $$'
    # The caller's shell sees its job stop on ^Z, as the one host process stops with pid 1, and fg
    # continues every guest process the ^Z stopped.
    if command -v python3 >/dev/null 2>&1 && [ -x /bin/bash ]; then
        expect shadow-inprocess-window-job 0 python3 "$here/pty_expect.py" 60 'expect:[$#] ' \
            "send:$run --debug window=chunked --root $VMIA_TEST_ROOTFS /bin/sh -c 'echo re\"\"ady; sleep 2 | cat; echo af\"\"ter; exit 7'\\n" \
            expect:ready 'send:\x1a' expect:Stopped 'expect:[$#] ' 'send:fg\n' expect:after 'expect:[$#] ' \
            'send:echo st=$?\n' expect:st=7 'send:exit\n' -- /bin/bash --norc --noprofile -i
    fi
fi

# POSIX shared memory on the instance's /dev/shm: shm_open, O_EXCL, MAP_SHARED shared with fork
# children, with processes that open it by name and with exec'd programs, and unlink while mapped.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/shm.c" -o "$out/shm"
expect shm-host 0 "$out/shm"
expect "shadow-shm" 0 $run --root / "$out/shm"
expect_line "shadow-shm" stdout PASSED

# POSIX message queues (refactor/28-sysv-ipc.md, section 9): names, priority order, blocking calls
# woken from another process, a description shared by fork, mq_notify by signal and by thread.
"$zig" cc -target x86_64-linux-musl -O1 -static "$here/mqueue.c" -o "$out/mqueue"
expect mqueue-host 0 "$out/mqueue"
expect "shadow-mqueue" 0 $run --root / "$out/mqueue"
expect_line "shadow-mqueue" stdout PASSED

# Objects that Linux shares between processes (runtime/refactor/21-object-scope.md): each check
# holds on the host kernel; with the worker, the checks that fail must be the known gaps
# (scope_expected_failures.txt), which stay visible there.
expect scope-host 0 "$out/scope"
# TCP and UDP sockets in SCM_RIGHTS, to a process that did not inherit them (Wine's clients hand
# their sockets to its server so): the broker keeps the sender's descriptor for the receiver.
expect scope-inet-rights-host 0 "$out/scope" --inet-rights
expect_line scope-inet-rights-host stdout DONE
expect shadow-scope-inet-rights 0 $run --root / "$out/scope" --inet-rights
expect_line shadow-scope-inet-rights stdout DONE
# Devices of /dev and signalfds in SCM_RIGHTS and across a vfork child's execve: the description
# the instance shares is the file's status flags and what it is (runtime/core/fd/shared_status.h).
expect scope-status-rights-host 0 "$out/scope" --status-rights
expect_line scope-status-rights-host stdout DONE
expect shadow-scope-status-rights 0 $run --root / "$out/scope" --status-rights
expect_line shadow-scope-status-rights stdout DONE
# Generated files (/proc, /sys) in SCM_RIGHTS, fork and a vfork child's execve: their text moves into
# the instance's tmpfs, whose description holds the offset (runtime/core/fs/kernfs.c).
expect scope-generated-rights-host 0 "$out/scope" --generated-rights
expect_line scope-generated-rights-host stdout DONE
expect shadow-scope-generated-rights 0 $run --root / "$out/scope" --generated-rights
expect_line shadow-scope-generated-rights stdout DONE
# Netlink sockets: ports unique per protocol, and one queue however many processes hold a socket
# (runtime/core/net/netlink.c, the instance's records).
expect scope-netlink-host 0 "$out/scope" --netlink
expect_line scope-netlink-host stdout DONE
expect shadow-scope-netlink 0 $run --root / "$out/scope" --netlink
expect_line shadow-scope-netlink stdout DONE
if selected shadow-scope; then
    . "$here/known_failures.sh"
    status=0
    timeout 300 $run --root / "$out/scope" >"$out/shadow-scope.out" 2>"$out/shadow-scope.err" </dev/null || status=$?
    if known_failures "$out/shadow-scope.out" "$here/scope_expected_failures.txt" shadow-scope; then
        passed=$((passed + 1))
        printf 'shadow-scope: ok (status %s, the known gaps)\n' "$status"
    else
        failed="$failed shadow-scope"
    fi
fi

# A library the program loads with dlopen.
expect shadow-dlopen 0 $run --root / "$out/dlopen" "$out/libdlopen.so"
expect_line shadow-dlopen stdout 'value 2'

# Translations the instance's processes share (runtime/refactor/27-shared-translations.md;
# runtime/engine/shadow/x86_64.c, "Shared translations"), unless LINUX_TEST_NO_SHARE=1 runs the tests:
# then no process shares anything, and the same programs pass.
# Statistic FIELD of the Nth process of test NAME to end (the engine's statistics, one line each):
# a process's own and those of the process it forked from, before its fork.
share_stat() { # name n field
    sed -n 's/^vmia-x86-shadow: stats //p' "$out/$1.err" | sed -n "$2p" | tr ' ' '\n' | sed -n "s/^$3=//p"
}
# Checks CONDITION, a shell expression, for test NAME.
share_check() { # name description condition
    selected "$1" || return 0
    if eval "$3"; then
        passed=$((passed + 1))
    else
        printf '%s: FAILED (%s)\n' "$1" "$2"
        sed 's/^/    /' "$out/$1.out" "$out/$1.err" | tail -n 30
        failed="$failed $1-stats"
    fi
}
# Translations kept for later instances of the same program (runtime/refactor/30-persistent-translations.md;
# runtime/engine/shadow/share_cache.h): the first run keeps them, the second takes them and
# translates next to nothing, and a library that changed in between, renamed over or rewritten in
# place, runs as it is now. A file cut short is not taken. With LINUX_TEST_NO_SHARE=1 nothing is kept.
# They are in the state directory, here one of these tests' own.
cache_home=$out/cache-home
cache_dir=$cache_home/cache/translations
cached="$vmia run $run_options"
[ "$sharing" = 1 ] || cached="$cached --debug shadow-no-share"
cache_run() { # name library
    expect "$1" 0 env VMIA_HOME="$cache_home" $cached --debug shadow-trace --debug shadow-stats --root / "$out/dlopen" "$2"
}
cache_blocks() { sed -n 's/^vmia-x86-shadow: stats //p' "$out/$1.err" | tail -n 1 | tr ' ' '\n' | sed -n 's/^blocks=//p'; }
cache_taken() { sed -n 's/^vmia-x86-shadow: \(-*[0-9]*\) kept translations taken.*/\1/p' "$out/$1.err"; }
rm -rf "$cache_home"
cp "$out/libdlopen.so" "$out/libcache.so"
cache_run shadow-cache-cold "$out/libcache.so"
expect_line shadow-cache-cold stdout 'value 2'
cache_run shadow-cache-warm "$out/libcache.so"
expect_line shadow-cache-warm stdout 'value 2'
if [ "$sharing" = 0 ]; then
    share_check shadow-cache-warm "nothing kept" '[ -z "$(ls -A "$cache_dir" 2>/dev/null)" ]'
else
    share_check shadow-cache-warm "the second run took the first one's translations" \
        '[ "$(cache_taken shadow-cache-warm)" -ge 500 ] &&
         [ $(( 4 * $(cache_blocks shadow-cache-warm) )) -le "$(cache_blocks shadow-cache-cold)" ]'
fi
# Kept translations run from their file, which no process writes: processes that fork and link code
# there at once each go on in what one of them changed (runtime/refactor/27-shared-translations.md, 17).
cache_forks='f() { i=0; s=0; while [ $i -lt 3000 ]; do s=$((s + i % 7)); i=$((i + 1)); done; echo $1 $s; }
    for n in 1 2 3 4 5 6; do f $n & done; wait; /bin/ls / >/dev/null; f 7'
for name in shadow-cache-cold-forks shadow-cache-warm-forks shadow-cache-warm-forks; do
    expect $name 0 env VMIA_HOME="$cache_home" $cached --debug shadow-trace --debug shadow-stats --root / \
        /bin/sh -c "$cache_forks"
    for n in 1 2 3 4 5 6 7; do expect_line $name stdout "$n 8994"; done
done
[ "$sharing" = 0 ] ||
    share_check shadow-cache-warm-forks "the later run took the first one's translations" \
        '[ "$(cache_taken shadow-cache-warm-forks)" -ge 500 ]'
cp "$out/libdlopen3.so" "$out/libcache.so.new" && mv "$out/libcache.so.new" "$out/libcache.so"
cache_run shadow-cache-renamed "$out/libcache.so"
expect_line shadow-cache-renamed stdout 'value 3'
cat "$out/libdlopen.so" >"$out/libcache.so"
cache_run shadow-cache-rewritten "$out/libcache.so"
expect_line shadow-cache-rewritten stdout 'value 2'
for file in "$cache_dir"/*; do
    [ -f "$file" ] && head -c 4096 "$file" >"$file.cut" && mv "$file.cut" "$file"
done
cache_run shadow-cache-cut "$out/libcache.so"
expect_line shadow-cache-cut stdout 'value 2'
[ "$sharing" = 0 ] ||
    share_check shadow-cache-cut "a file cut short is not taken" '[ "$(cache_taken shadow-cache-cut)" = -1 ]'
# An instance that `vmia stop` ends keeps its translations as one whose first process exits does
# (the first process keeps them, then ends as SIGKILL ends it): the next run of the program takes
# them. The shell says it is up once it ran, then waits in sleep, which it is not (pid 1 stays the
# shell, whose program names the file).
rm -rf "$cache_home"
expect shadow-cache-stop 137 env VMIA_HOME="$cache_home" sh -c '
    up=$1 vmia=$2; shift 2
    rm -f "$up"
    "$@" & run=$!
    i=0; while [ ! -s "$up" ] && [ $i -lt 300 ]; do sleep 0.1; i=$((i + 1)); done
    "$vmia" stop cache-stop
    wait $run' - "$out/shadow-cache-stop.up" "$vmia" $cached --name cache-stop --root / /bin/sh -c \
    "echo up >$out/shadow-cache-stop.up; /bin/sleep 1000; true"
expect shadow-cache-stopped 0 env VMIA_HOME="$cache_home" $cached --debug shadow-trace --root / /bin/sh -c \
    "echo up >$out/shadow-cache-stopped.up; true"
[ "$sharing" = 0 ] ||
    share_check shadow-cache-stopped "the run after a stop took its translations" \
        '[ "$(cache_taken shadow-cache-stopped)" -ge 100 ]'
# An instance whose processes all sleep wakes no thread of vmia (tests/linux/idle_quiet.sh).
expect shadow-idle-quiet 0 sh "$here/idle_quiet.sh" "$vmia" "$out"
# A volume that cloudfs keeps outlives its instance, however that ends (tests/linux/cloudfs.sh).
for case in restore threads kill large takeover outage servers moved ends apart ahead resize template snapshot; do
    expect shadow-cloudfs-$case 0 timeout 120 sh "$here/cloudfs.sh" "$vmia" "$out/cloudfs" "$out" $case
done
if unshare -rm true 2>/dev/null; then
    expect shadow-cloudfs-full 0 timeout 120 sh "$here/cloudfs.sh" "$vmia" "$out/cloudfs" "$out" full
else
    printf 'shadow-cloudfs-full: skipped (this user may not mount)\n'
fi
# With an object store nobody here wrote, when there is one (tests/linux/versitygw.sh makes one).
if [ -n "${VMIA_TEST_S3_URL:-}${VMIA_TEST_VERSITYGW:-}" ]; then
    expect shadow-cloudfs-s3 0 timeout 300 sh "$here/cloudfs.sh" "$vmia" "$out/cloudfs" "$out" s3
else
    printf 'shadow-cloudfs-s3: skipped (no VMIA_TEST_VERSITYGW or VMIA_TEST_S3_URL)\n'
fi
# Instances at once keep theirs each: the file is one of them, whole. Which of the three find a file
# depends on how they interleave (one that starts after another has kept its own takes that one,
# design section 4.2), so each writes its own log; none of them may find a file that is not whole,
# and the fourth, alone in the test's log, takes a whole one.
rm -rf "$cache_home"
expect shadow-cache-concurrent 0 env VMIA_HOME="$cache_home" sh -c '
    each=$1; shift
    for i in 1 2 3; do "$@" >"$each.$i.out" 2>"$each.$i.err" & done; wait
    "$@"' - "$out/shadow-cache-concurrent.each" $cached --debug shadow-trace --root / "$out/dlopen" "$out/libcache.so"
expect_line shadow-cache-concurrent stdout 'value 2'
[ "$sharing" = 0 ] ||
    share_check shadow-cache-concurrent "the file is whole" \
        '! cat "$out"/shadow-cache-concurrent.each.*.err | grep -q "^vmia-x86-shadow: -1 kept translations taken" &&
         [ "$(cache_taken shadow-cache-concurrent)" -ge 500 ]'
# What an instance changes of kept code is its own copy, so a file is written again for that alone
# (runtime/engine/shadow/share_cache.h, shadow_cache_outgrown): the run after the first translates next
# to nothing but links a branch of each of the program's functions (cache_links.c), and the run after
# that finds them linked. Of three that take the first file at once, one writes the next.
rm -rf "$cache_home"
cache_links="env VMIA_HOME=$cache_home $cached --debug shadow-trace --debug shadow-stats --root / $out/cache_links"
cache_linked() { sed -n 's/^vmia-x86-shadow: stats //p' "$out/$1.err" | tail -n 1 | tr ' ' '\n' | sed -n 's/^direct_patches=//p'; }
expect shadow-cache-links-cold 0 $cache_links 1
expect shadow-cache-links 0 sh -c '
    each=$1; shift
    for i in 1 2 3; do "$@" >"$each.$i.out" 2>"$each.$i.err" & done; wait
    cat "$each".[123].out
    echo saved $(cat "$each".[123].err | grep -c "translations kept in .*: saved")' \
    - "$out/shadow-cache-links.each" $cache_links 0
expect shadow-cache-linked 0 $cache_links 0
expect_line shadow-cache-linked stdout 'ran 8000'
if [ "$sharing" = 1 ]; then
    expect_line shadow-cache-links stdout 'saved 1'
    share_check shadow-cache-linked "the run after takes the links too" \
        '[ "$(cache_linked shadow-cache-linked)" -le 100 ] &&
         grep -q "translations kept in .*: nothing new" "$out/shadow-cache-linked.err"'
fi
# The directory is held to a budget (runtime/core/util/cache_budget.h): when a new file takes it over,
# the least recently taken go, and a file alone larger than the budget is not kept. Here a fixed one
# (--debug translation-cache-limit) a byte short of the first two files: the third evicts the first.
rm -rf "$cache_home"
expect shadow-cache-budget 0 env VMIA_HOME="$cache_home" sh -c '
    dir=$1; shift
    "$@" /bin/ls -l / >/dev/null || exit 1
    first=$(ls "$dir"); touch -d "1 hour ago" "$dir/$first"
    "$@" /bin/echo hi >/dev/null || exit 1
    second=$(ls "$dir" | grep -v "$first")
    budget=$(( $(stat -c %b "$dir/$first") * 512 + $(stat -c %b "$dir/$second") * 512 - 1 ))
    "$@" --debug translation-cache-limit=$budget --debug shadow-trace /bin/true || exit 1
    [ ! -e "$dir/$first" ] && [ -e "$dir/$second" ] && [ $(ls "$dir" | wc -l) = 2 ] && echo evicted
    "$@" --debug translation-cache-limit=100000 --debug shadow-trace /bin/sh -c ls >/dev/null || exit 1
    echo files $(ls "$dir" | wc -l)' - "$cache_dir" $cached --root /
if [ "$sharing" = 1 ]; then
    expect_line shadow-cache-budget stdout 'evicted'
    expect_line shadow-cache-budget stdout 'files 2'
    share_check shadow-cache-budget "a file larger than the budget is not kept" \
        'grep -q "translations kept in .*: too large, dropped" "$out/shadow-cache-budget.err"'
fi
# A root that is not the host's /: the worker is in the host's sandbox (Landlock where the host has
# it), with no path into the state directory; the broker names the file and the worker reads and
# writes it through the descriptors it gives (host/linux/broker.h, linux_broker_cache).
if [ -n "${VMIA_TEST_ROOTFS:-}" ] && [ "$sharing" = 1 ]; then
    rm -rf "$cache_home"
    for name in shadow-cache-sandboxed-cold shadow-cache-sandboxed; do
        expect "$name" 0 env VMIA_HOME="$cache_home" $cached --debug shadow-trace --root "$VMIA_TEST_ROOTFS" \
            /bin/busybox sh -c 'echo kept'
        expect_line "$name" stdout kept
    done
    share_check shadow-cache-sandboxed "the second run took the first one's translations" \
        '[ "$(cache_taken shadow-cache-sandboxed)" -ge 500 ]'
fi

# Two processes run the same dynamic program one after the other (forked and exec'd by a third): the
# second finds the blocks the first one translated in the index, and translates next to none of its own.
# Its statistics count its parent's until the fork, and the parent ends last.
expect shadow-share-adopt 0 $run --debug shadow-stats --root / "$out/share" adopt
expect_line shadow-share-adopt stdout PASSED
if [ "$sharing" = 1 ]; then
    share_check shadow-share-adopt "the second process adopted the first one's blocks" \
        '[ $(( $(share_stat shadow-share-adopt 2 shared_adopted) - $(share_stat shadow-share-adopt 3 shared_adopted) )) -ge 200 ] &&
         [ $(( $(share_stat shadow-share-adopt 2 blocks) - $(share_stat shadow-share-adopt 3 blocks) )) -le 50 ]'
else
    share_check shadow-share-adopt "no process shares" \
        '! sed -n "s/^vmia-x86-shadow: stats //p" "$out/shadow-share-adopt.err" | grep -qv " shared_adopted=0 "'
fi
# The same guest address holds one library's code in one process and the other's in another, at once:
# shared code links only within the region it was translated from, so each calls its own.
expect share-hazard-host 0 "$out/share" hazard
expect shadow-share-hazard 0 $run --root / "$out/share" hazard strict
expect_line shadow-share-hazard stdout PASSED
# A process changes a library's code (makes it writable and patches it, unloads it and loads another
# there, or maps a page of its own over part of it) while another of its threads runs it: it leaves
# sharing and runs the new code, while a sibling that runs the same library all along keeps sharing
# it and runs its own code. The patcher has the library where the sibling has it, and adopts blocks
# before it changes it. The patcher ends first, then the sibling, then their parent.
for change in patch reload fixed; do
    expect share-$change-host 0 "$out/share" $change
    expect shadow-share-$change 0 $run --debug shadow-stats --root / "$out/share" $change strict
    expect_line shadow-share-$change stdout PASSED
    share_check shadow-share-$change "the patcher shared and left sharing, the sibling did not leave" \
        "[ \$(share_stat shadow-share-$change 1 shared_exits) = $sharing ] &&
         [ \$(share_stat shadow-share-$change 2 shared_exits) = 0 ] &&
         [ \$(( \$(share_stat shadow-share-$change 1 shared_adopted) > \$(share_stat shadow-share-$change 3 shared_adopted) )) = $sharing ]"
done
# Code a program made calls the program's shared text two million times: linked, though its bank is the
# process's own, so that few of the calls come back to the engine (allocate_bank, x86_64.c).
expect share-reach-host 0 "$out/jit_calls_shared"
expect shadow-share-reach 0 $run --debug shadow-trap-sites=1 --root / "$out/jit_calls_shared"
expect_line shadow-share-reach stdout 'sum 2000000'
share_check shadow-share-reach "the calls are linked" \
    '[ "$(sed -n "s/.*trap-sites at .* s: \([0-9]*\) at .*/\1/p" "$out/shadow-share-reach.err" | head -n 1)" -lt 100000 ]'
# A process that left sharing shares again after execve: it leaves twice.
expect share-rejoin-host 0 "$out/share" rejoin first
expect shadow-share-rejoin 0 $run --debug shadow-stats --root / "$out/share" rejoin first
expect_line shadow-share-rejoin stdout PASSED
share_check shadow-share-rejoin "the process left sharing in both programs" \
    "[ \$(share_stat shadow-share-rejoin 1 shared_exits) = $((2 * sharing)) ]"
# A fork child and its parent translate at once, each into its own shared code space.
expect share-forkspace-host 0 "$out/share" forkspace
expect shadow-share-forkspace 0 $run --root / "$out/share" forkspace
expect_line shadow-share-forkspace stdout PASSED
# A fault in a shared block that a process reached through a link another process made, without
# looking the block up itself: the guest's handler sees the faulting instruction's address.
expect share-fault-host 0 "$out/share" fault
# The second process found the faulting block through the index's pages (shared_located); the parent
# ends last.
expect shadow-share-fault 0 $run --debug shadow-stats --root / "$out/share" fault
expect_line shadow-share-fault stdout PASSED
share_check shadow-share-fault "the fault was located through the index" \
    "[ \$(( \$(share_stat shadow-share-fault 2 shared_located) > \$(share_stat shadow-share-fault 3 shared_located) )) = $sharing ]"
# A process leaves sharing while a thread of it loops in a shared block it reached only by the
# links another process made: the thread must still be stopped (on Windows, through the index).
expect share-linked-host 0 "$out/share" linked
expect shadow-share-linked 0 $run --debug shadow-stats --root / "$out/share" linked
expect_line shadow-share-linked stdout PASSED
share_check shadow-share-linked "the second process left sharing" \
    "[ \$(share_stat shadow-share-linked 2 shared_exits) = $sharing ]"
# The same in a guest window, where fork makes the processes in one host process, each engine with a
# view of the instance's shared banks of its own (refactor/22-single-process.md, section 15.8). The
# processes that change code may end in another order there: the checks count over all of them.
# Statistic FIELD summed over the processes of test NAME.
share_total() { # name field
    sed -n 's/^vmia-x86-shadow: stats //p' "$out/$1.err" | tr ' ' '\n' | sed -n "s/^$2=//p" | awk '{n += $1} END {print n + 0}'
}
for test in adopt "hazard strict" "patch strict" "reload strict" "fixed strict" "rejoin first" forkspace fault linked; do
    name=shadow-share-window-${test%% *}
    expect $name 0 timeout 300 $run --debug window=chunked --debug shadow-stats --root / "$out/share" $test
    expect_line $name stdout PASSED
done
if [ "$sharing" = 1 ]; then
    share_check shadow-share-window-adopt "the second process adopted the first one's blocks" \
        '[ $(( $(share_stat shadow-share-window-adopt 2 shared_adopted) - $(share_stat shadow-share-window-adopt 3 shared_adopted) )) -ge 200 ] &&
         [ $(( $(share_stat shadow-share-window-adopt 2 blocks) - $(share_stat shadow-share-window-adopt 3 blocks) )) -le 50 ]'
fi
for change in patch reload fixed linked; do
    share_check shadow-share-window-$change "one process left sharing, once" \
        "[ \$(share_total shadow-share-window-$change shared_exits) = $sharing ]"
done
share_check shadow-share-window-rejoin "the process left sharing in both programs" \
    "[ \$(share_total shadow-share-window-rejoin shared_exits) = $((2 * sharing)) ]"

# Code space is reused once full (engine/shadow/x86_64.c, recycle_locked): with six banks of 64 KiB
# of code (of the process's own: the program's own code goes to the instance's shared banks, unless
# LINUX_TEST_NO_SHARE=1, when it is in them too), every version of the generated code fills them many
# times over, while two other threads run translated code all the time, one of them without system
# calls.
expect "shadow-jit-churn" 0 $run --debug shadow-banks=6:65536 --debug shadow-stats --root / "$out/jit" churn
expect_line "shadow-jit-churn" stdout 'ok churn 20000'
expect_line "shadow-jit-churn" stderr '.* recycles=[1-9][0-9]* .*'
# Signals interrupt translations anywhere, also where they keep guest registers below RSP or on
# the guest's stack; code another thread rewrites is never run as it was before (the page is
# watched before its bytes are read).
expect "shadow-jit-kicks" 0 $run --root / "$out/jit" kicks
expect_line "shadow-jit-kicks" stdout 'ok kicks 20000'
# In smc, neighbour, forms, dual and remap the other threads follow the main thread's rounds, a
# bounded amount of work for each, and wait on a futex for the next (jit.c, await_turn); none spins
# or yields while it waits, and none has a time limit but the harness's (EXPECT_HUNG): when the
# callers ran free and the main thread yielded until they caught up, eight runs of forms 5000 at
# once took 190 s each on 4 CPUs (now under a second). tests/stress repeats them for more.
expect "shadow-jit-smc" 0 $run --root / "$out/jit" smc 5000
expect_line "shadow-jit-smc" stdout 'ok smc 5000'
# Jumps the engine links and unlinks while other threads run them (each rel32 changes whole),
# and writes into a page the engine watches only while it translates the code before it (a write
# that faulted meanwhile is retried). Each failed within a second on several CPUs before.
expect "shadow-jit-relink" 0 $run --root / "$out/jit" relink 5000
expect_line "shadow-jit-relink" stdout 'ok relink 5000'
expect "shadow-jit-neighbour" 0 $run --root / "$out/jit" neighbour 5000
expect_line "shadow-jit-neighbour" stdout 'ok neighbour 5000'
# Code rewritten by every store form the engine replays, with other code in the same 16 KiB and
# data the guest counts in the same page (engine/shadow/watch.h); functions written a byte at a
# time, which the engine stops replaying; and code rewritten through the writable view of an
# anonymous file mapped twice, beside another file's code.
expect "shadow-jit-forms" 0 $run --root / "$out/jit" forms 5000
expect_line "shadow-jit-forms" stdout 'ok forms 5000'
expect "shadow-jit-burst" 0 $run --root / "$out/jit" burst
expect_line "shadow-jit-burst" stdout 'ok burst 2000'
expect "shadow-jit-dual" 0 $run --root / "$out/jit" dual 5000
expect_line "shadow-jit-dual" stdout 'ok dual 5000'
expect "shadow-jit-dual-page" 0 $run --root / "$out/jit" dual-page
expect_line shadow-jit-dual-page stdout "ok dual-page 2000"
# More blocks than the lookup table holds, translated while three threads call ones already run:
# the misses look in the block buckets without the engine's lock while they double.
expect "shadow-jit-grow" 0 $run --debug shadow-stats --root / "$out/jit" grow
expect_line "shadow-jit-grow" stdout 'ok grow 200000'
expect_line "shadow-jit-grow" stderr '.* bucket_bytes=2097152 .*'
# Code rewritten in many pages while other threads split and merge the guest's memory regions:
# what a write fault drops reads the memory map only with the memory's lock, never while a change
# rebuilds it (each run of 100000 rewrites killed the host process with SIGSEGV before). By default
# each write makes its page writable again (the worker cannot replay stores in its cage); without
# the system call filter the engine replays them instead (host/linux/shadow_x86_64.c, write_guest).
# The main thread calls a batch of functions, then writes them while the two changers make a
# bounded number of changes each; they hand over once a batch, not once a call. (When the changers
# went two changes per call, one could go to sleep after the main thread's last call and never be
# woken: the run hung, 124 under its old 120-second limit, in 10 of 11 attempts on CI's 32 CPUs.)
expect "shadow-jit-remap" 0 $run --root / "$out/jit" remap
expect_line "shadow-jit-remap" stdout 'ok remap 100000'
expect "shadow-jit-remap-replay" 0 $run --debug no-seccomp --debug shadow-stats --root / "$out/jit" remap
expect_line "shadow-jit-remap-replay" stdout 'ok remap 100000'
expect_line "shadow-jit-remap-replay" stderr '.* watch_replays=[1-9][0-9]* .*'

# Direct calls whose callee returns elsewhere, leaves by longjmp, faults, is interrupted by
# signals, is rewritten, unmapped or made non-executable, and calls itself 100000 deep
# (follow.c, refactor/perf-shadow.md step 16), natively first; without sharing as well, where the
# process's own translations are its own.
expect "follow-host" 0 timeout 120 "$out/follow"
expect_line "follow-host" stdout PASSED
expect "shadow-follow" 0 timeout 120 $run --root / "$out/follow"
expect_line "shadow-follow" stdout PASSED
expect "shadow-follow-no-share" 0 timeout 120 $run --debug shadow-no-share --root / "$out/follow"
expect_line "shadow-follow-no-share" stdout PASSED

# The host's own programs, through its dynamic linker.
expect "shadow-host-echo" 0 $run --root / /bin/echo dynamic echo
expect_line "shadow-host-echo" stdout 'dynamic echo'
expect "shadow-host-ls" 0 $run --root / /bin/ls -a "$here"
expect_line "shadow-host-ls" stdout 'smoke.c'
# A shell that runs other programs: fork, execve, pipes and wait.
expect "shadow-host-sh" 0 $run --root / /bin/sh -c "ls '$here' | grep -c 'smoke\\.c' && echo done"
expect_line "shadow-host-sh" stdout 1
expect_line "shadow-host-sh" stdout done

# The signal a wait's temporary mask lets in is delivered with that mask still in force (make -j's
# jobserver loop spun when it was not: tests/linux/jobserver.c).
expect "shadow-jobserver" 0 $run --root / "$out/jobserver"
expect_line "shadow-jobserver" stdout PASSED

# The vDSO's clocks read the time data page the worker keeps (core/task/vdso.h): they agree with the
# system calls and never step back, under every RDTSC policy. Where the host keeps its own time
# on the TSC the page reads it directly, and a call must cost well under a system call.
fast=
[ "$(cat /sys/devices/system/clocksource/clocksource0/current_clocksource 2>/dev/null)" = tsc ] && fast=fast
expect "shadow-vdso-clock" 0 $run --root / "$out/vdso_clock" $fast
expect_line "shadow-vdso-clock" stdout PASSED
for policy in emulate forbid; do
    expect "shadow-vdso-clock-$policy" 0 $run --insn-policy rdtsc=$policy --root / "$out/vdso_clock"
    expect_line "shadow-vdso-clock-$policy" stdout PASSED
done

# --debug tsc-hz=HZ ticks the emulated RDTSC at HZ, while the vDSO's wall clock stays true
# (refactor/56-virtual-time.md). Emulated-but-default reports the nanosecond count (1 GHz); tsc-hz
# forces emulation and rescales to the chosen rate.
expect "shadow-tsc-hz-default" 0 $run --insn-policy rdtsc=emulate,rdtscp=emulate --root / "$out/tsc_hz" 1000000000
expect "shadow-tsc-hz-100M" 0 $run --debug tsc-hz=100000000 --root / "$out/tsc_hz" 100000000

# Terminal job control (core/task/sys_process.h, "Terminals"): on pseudo-terminals the guest makes
# (tests/linux/tty.c), and on the terminal the worker runs on, which pty_expect.py makes the
# controlling terminal of a login shell's job: ^C and ^Z typed at it reach the guest's foreground
# job, not its parent. Linux's answers first.
terminal() { python3 "$here/pty_expect.py" 30 expect:ready "send:\x03" expect:ready "send:\x1a" expect:ready "send:\x03" expect:done -- "$@" foreground; }
# The guest's sessions are the instance's own, whatever host session the worker runs in: also as a
# host session leader (setsid), where the host sees the workers' group as orphaned and would drop a
# stop signal the guest's ^Z sends.
expect tty-host 0 "$out/tty_host"
expect_line tty-host stdout PASSED
if command -v setsid >/dev/null 2>&1; then
    expect tty-host-setsid 0 setsid -w "$out/tty_host"
    expect_line tty-host-setsid stdout PASSED
fi
if command -v python3 >/dev/null 2>&1; then
    expect tty-host-terminal 0 terminal "$out/tty_host"
fi
expect "shadow-tty" 0 $run --root / "$out/tty"
expect_line "shadow-tty" stdout PASSED
if command -v setsid >/dev/null 2>&1; then
    expect "shadow-tty-setsid" 0 setsid -w $run --root / "$out/tty"
    expect_line "shadow-tty-setsid" stdout PASSED
fi
if command -v python3 >/dev/null 2>&1; then
    expect "shadow-tty-terminal" 0 terminal $run --root / "$out/tty"
    for check in terminal-sigint terminal-sigtstp terminal-vfork terminal-foreground-only; do
        expect_line "shadow-tty-terminal" stdout ".*ok $check" # after the echo of what was typed
    done
fi

# The pseudo-terminals the guest makes are the instance's (core/tty/pty.h, refactor/39-terminals.md):
# their modes, canonical editing, echo, VMIN and VTIME, signals, window size, flow control and
# hangups (tests/linux/pty.c). Linux's answers first.
expect pty-host 0 "$out/pty_host"
expect_line pty-host stdout PASSED
expect "shadow-pty" 0 $run --root / "$out/pty"
expect_line "shadow-pty" stdout PASSED

# A guest stop takes effect only where the stopped worker holds no lock of the kernel's
# (core/task/sys_signal.c, "Stops"): a process group that forks is stopped and continued again and
# again, and nothing waits forever on a lock a stopped process holds. A hang ends at the time limit.
expect stop-stress-host 0 timeout 60 "$out/stop_stress_host"
expect_line stop-stress-host stdout PASSED
expect "shadow-stop-stress" 0 timeout 120 $run --root / "$out/stop_stress"
expect_line "shadow-stop-stress" stdout PASSED

# Syscall User Dispatch (prctl PR_SET_SYSCALL_USER_DISPATCH, core/task/syscall_user_dispatch.c): the
# program arms it, then checks that an out-of-range syscall blocks with SIGSYS (si_code
# SYS_USER_DISPATCH) while the selector reads BLOCK, that an in-range one runs, and that disarming
# restores normal dispatch. It exits 0 only when the behaviour matches the native kernel, so it is
# run natively first (the oracle) and then under the worker.
expect sud-native 0 "$out/sud"
expect_line sud-native stdout "sud ok"
expect "shadow-sud" 0 $run --root / "$out/sud"
expect_line "shadow-sud" stdout "sud ok"
# 0x67 with FS/GS: native first (the oracle), then under the worker, in each window variant (the
# segment page is at 0x6d1f6b0000: a linear window of 1 TiB holds it) and on the IR's interpreter.
expect seg_addr32-native 0 "$out/seg_addr32"
expect_line seg_addr32-native stdout "seg_addr32 ok"
expect "shadow-seg_addr32" 0 $run --root / "$out/seg_addr32"
expect_line "shadow-seg_addr32" stdout "seg_addr32 ok"
for window in linear gs-slot gs-reg chunked interp; do
    case $window in
    linear) settings="--debug window=linear:1024" ;;
    gs-slot) settings="--debug window=linear:1024 --debug window-variant=slot" ;;
    gs-reg) settings="--debug window=linear:1024 --debug window-variant=reg" ;;
    chunked) settings="--debug window=chunked" ;;
    interp) settings="--debug interp" ;;
    esac
    expect "shadow-seg_addr32-$window" 0 $run $settings --root / "$out/seg_addr32"
    expect_line "shadow-seg_addr32-$window" stdout "seg_addr32 ok"
done
# Code above the arena: native first (the oracle), then under the worker as it runs by default (hybrid
# on, where the host's CPU passed its audit) and with hybrid asked for. A page there run natively
# ended the worker with SIGSEGV at the call into the next page (pc == address, error 0x15).
expect hybrid_high-native 0 "$out/hybrid_high"
expect_line hybrid_high-native stdout "hybrid_high ok"
expect "shadow-hybrid_high" 0 $run --root / "$out/hybrid_high"
expect_line "shadow-hybrid_high" stdout "hybrid_high ok"
expect "shadow-hybrid_high-hybrid" 0 $run --debug shadow-hybrid --debug shadow-stats --root / "$out/hybrid_high"
expect_line "shadow-hybrid_high-hybrid" stdout "hybrid_high ok"
# It tests the native path only where its page in the arena ran natively, which the engine's
# counters say; a host CPU that fails hybrid's audit runs none, and then the check says it skipped.
if selected shadow-hybrid_high-hybrid; then
    if has_line shadow-hybrid_high-hybrid stderr 'vmia-x86-shadow: hybrid native_pages=.*'; then
        expect_line shadow-hybrid_high-hybrid stderr 'vmia-x86-shadow: hybrid native_pages=[1-9].*'
    else
        printf 'shadow-hybrid_high-hybrid: native path skipped (this host CPU runs no guest code natively)\n'
    fi
fi
# Generated files in flight: natively first (the oracle), then with the host as the root and
# with the processes of a guest window in one host process. The worker refused
# /etc/hosts with EOPNOTSUPP, and Wine's server then killed the process that opened it.
expect scm_files-native 0 "$out/scm_files"
expect_line scm_files-native stdout "scm_files ok"
expect shadow-scm_files 0 $run --root / "$out/scm_files"
expect_line shadow-scm_files stdout "scm_files ok"
expect shadow-scm_files-window 0 $run --debug window=chunked --root / "$out/scm_files"
expect_line shadow-scm_files-window stdout "scm_files ok"
# The names /proc/PID/fd gives a file of a file mount (/etc/hosts), of /proc (text files,
# oom_score_adj, uid_map, fdinfo/N) and of /sys: the worker named them all anon_inode:[fd-N], and
# Wine, which finds a handle's Unix path through /proc/self/fd, got no path. The Alpine root's run
# has the worker's own /etc/hosts and the rest. Under the worker only what the native run skipped
# may be skipped: a path the worker cannot open is not passed over in silence.
expect fd_paths-native 0 "$out/fd_paths"
expect_line fd_paths-native stdout "fd_paths ok .*"
fd_paths_skips=$(limited fd_paths-skips "$out/fd_paths" 2>/dev/null | sed -n 's/: skipped (.*)$//p' | tr '\n' ' ')
expect shadow-fd_paths 0 $run --root / "$out/fd_paths" --skippable $fd_paths_skips
expect_line shadow-fd_paths stdout "fd_paths ok .*"
expect shadow-fd_paths-window 0 $run --debug window=chunked --root / "$out/fd_paths" --skippable $fd_paths_skips
expect_line shadow-fd_paths-window stdout "fd_paths ok .*"
if [ -n "${VMIA_TEST_ROOTFS:-}" ]; then
    # A copy: in a shard's directory $out/fd_paths is a link to a path the guest does not have.
    mkdir -p "$out/fd_paths-alpine" && cp "$out/fd_paths" "$out/fd_paths-alpine/fd_paths"
    expect shadow-fd_paths-alpine 0 $run --root "$VMIA_TEST_ROOTFS" -v "$out/fd_paths-alpine:/t:ro" /t/fd_paths \
        --skippable $fd_paths_skips
    expect_line shadow-fd_paths-alpine stdout "fd_paths ok .*"
fi
# open(O_CREAT) with the descriptor table full: the worker made the file and then failed with EMFILE,
# and each anonymous mapping Wine's server failed to make so left an empty file behind.
expect emfile_create-native 0 "$out/emfile_create"
expect_line emfile_create-native stdout "emfile_create ok"
expect shadow-emfile_create 0 $run --root / "$out/emfile_create"
expect_line shadow-emfile_create stdout "emfile_create ok"
expect shadow-emfile_create-window 0 $run --debug window=chunked --root / "$out/emfile_create"
expect_line shadow-emfile_create-window stdout "emfile_create ok"
# Every guest thread is a host thread: at the host's limit the guest gets EAGAIN, and vmia says once
# which limits there are, whether it could not start or was running.
expect shadow-spawn_limit-start 0 python3 "$here/spawn_limit.py" start $run --root / "$out/spawn_limit"
expect shadow-spawn_limit 0 python3 "$here/spawn_limit.py" running $run --root / "$out/spawn_limit"
expect_line shadow-spawn_limit stdout "spawn_limit ok"
# RLIMIT_NOFILE is the caller's, and the descriptor table grows to it: the worker's was a fixed
# 4096 entries, cur = max, and Wine's server, which holds a memfd for each section of each client,
# ran out of descriptors under Chromium (refactor/03-files.md, "描述符表有多大"). The test is told
# the limits this script runs with; under a hard limit too small to show the table grow, it skips.
nofile_soft=$(ulimit -Sn) nofile_hard=$(ulimit -Hn)
if ! { selected nofile_many-native || selected shadow-nofile_many || selected shadow-nofile_many-window; }; then
    :
elif limited nofile_many-probe "$out/nofile_many" "$nofile_soft" "$nofile_hard" | grep -q '^nofile_many skipped'; then
    printf 'nofile_many: skipped (RLIMIT_NOFILE hard limit %s)\n' "$nofile_hard"
else
    expect nofile_many-native 0 "$out/nofile_many" "$nofile_soft" "$nofile_hard"
    expect_line nofile_many-native stdout "nofile_many ok"
    expect shadow-nofile_many 0 $run --root / "$out/nofile_many" "$nofile_soft" "$nofile_hard"
    expect_line shadow-nofile_many stdout "nofile_many ok"
    expect shadow-nofile_many-window 0 $run --debug window=chunked --root / "$out/nofile_many" "$nofile_soft" "$nofile_hard"
    expect_line shadow-nofile_many-window stdout "nofile_many ok"
fi
# RLIMIT_NOFILE through fork then execve, vfork then execve and posix_spawn, and set by prlimit on
# another process: a child that execve started through the zygote (an exec record) had the
# instance's first process's soft limit in its table, whatever getrlimit said, and prlimit on another
# process changed what getrlimit said alone; prlimit on a thread's id (another process's second
# thread, the caller's own) said ESRCH (refactor/03-files.md, "描述符表有多大"). An unprivileged
# process at {0, 0} could send no descriptor over SCM_RIGHTS (its `rights`). Linux counts what is in
# flight per user, every process of the user's on the machine at once, and others of the user's
# (memfd_many below, a runner's other jobs) move it by thousands in a millisecond: so natively the
# exact boundary is checked only as root, as a uid of the test's own proved free in the initial PID
# namespace, and elsewhere (unprivileged, in a container) it says that it skipped it and why (shown
# here); an instance counts its own processes alone, so under vmia `alone` checks it always.
# Check V runs it in vmia.wasm too.
if ! { selected nofile_inherit-native || selected shadow-nofile_inherit || selected shadow-nofile_inherit-window; }; then
    :
elif limited nofile_inherit-probe "$out/nofile_inherit" | grep -q '^nofile_inherit skipped'; then
    printf 'nofile_inherit: skipped (RLIMIT_NOFILE hard limit %s)\n' "$nofile_hard"
else
    expect nofile_inherit-native 0 "$out/nofile_inherit"
    expect_line nofile_inherit-native stdout "nofile_inherit ok"
    if selected nofile_inherit-native; then
        grep '^nofile_inherit: SCM_RIGHTS boundary skipped natively' "$out/nofile_inherit-native.out" || :
    fi
    expect shadow-nofile_inherit 0 $run --root / "$out/nofile_inherit" alone
    expect_line shadow-nofile_inherit stdout "nofile_inherit ok"
    expect shadow-nofile_inherit-window 0 $run --debug window=chunked --root / "$out/nofile_inherit" alone
    expect_line shadow-nofile_inherit-window stdout "nofile_inherit ok"
fi
# Thousands of memfds sent with SCM_RIGHTS to a child that maps each shared, as Wine's server sends
# its sections: the instance's tables of shared descriptions, objects and files in flight
# (host/posix/host_instance_limits.h) ran out first (refactor/03-files.md, "描述符表有多大").
if ! { selected memfd_many-native || selected shadow-memfd_many || selected shadow-memfd_many-window; }; then
    :
elif limited memfd_many-probe "$out/memfd_many" | grep -q '^memfd_many skipped'; then
    printf 'memfd_many: skipped (RLIMIT_NOFILE hard limit %s)\n' "$nofile_hard"
else
    expect memfd_many-native 0 "$out/memfd_many"
    expect_line memfd_many-native stdout "memfd_many ok ([0-9]* memfds)"
    expect shadow-memfd_many 0 $run --root / "$out/memfd_many"
    expect_line shadow-memfd_many stdout "memfd_many ok ([0-9]* memfds)"
    expect shadow-memfd_many-window 0 $run --debug window=chunked --root / "$out/memfd_many"
    expect_line shadow-memfd_many-window stdout "memfd_many ok ([0-9]* memfds)"
fi
# Tens of thousands of mappings, as a Windows program under Wine makes: each change of memory walked
# them all, in core (touches) and in the engine (holds_code), and cost milliseconds
# (refactor/04-kernel.md, "区域查询索引").
expect regions_many-native 0 "$out/regions_many"
expect_line regions_many-native stdout "regions_many ok"
expect shadow-regions_many 0 $run --root / "$out/regions_many"
expect_line shadow-regions_many stdout "regions_many ok"
expect shadow-regions_many-window 0 $run --debug window=chunked --root / "$out/regions_many"
expect_line shadow-regions_many-window stdout "regions_many ok"
expect epoll_many-native 0 "$out/epoll_many"
expect_line epoll_many-native stdout "epoll_many ok"
expect shadow-epoll_many 0 $run --root / "$out/epoll_many"
expect_line shadow-epoll_many stdout "epoll_many ok"
expect proc_syscall-native 0 "$out/proc_syscall"
expect_line proc_syscall-native stdout "proc_syscall ok"
expect shadow-proc_syscall 0 $run --root / "$out/proc_syscall"
expect_line shadow-proc_syscall stdout "proc_syscall ok"
expect pushf_steer-native 0 "$out/pushf_steer"
expect_line pushf_steer-native stdout "pushf_steer ok"
expect shadow-pushf_steer 0 $run --root / "$out/pushf_steer"
expect_line shadow-pushf_steer stdout "pushf_steer ok"
expect segment_read-native 0 "$out/segment_read"
expect_line segment_read-native stdout "segment_read ok"
expect shadow-segment_read 0 $run --root / "$out/segment_read"
expect_line shadow-segment_read stdout "segment_read ok"
# ... as constant moves, not the engine's traps (05-engine.md, "段寄存器的读").
expect shadow-segment_read-traps 0 $run --debug shadow-stats --root / "$out/segment_read" bench 1000
expect_line shadow-segment_read-traps stderr "vmia-x86-shadow: stats .* traps=0 .*"
# A branch to a block another process translated, which the lookup table had from a prefill: it is
# linked once, not left to the engine each time (05-engine.md, "预填的共享块"). No engine exit is
# taken a million times; a million calls took 90 ns each before (1 ns natively).
expect shared_link-native 0 "$out/shared_link" 1000000
expect_line shared_link-native stdout "shared_link ok"
expect shadow-shared_link 0 $run --debug shadow-trap-sites=0 --root / "$out/shared_link" 1000000
expect_line shadow-shared_link stdout "shared_link ok"
expect_no_line shadow-shared_link stderr ".* exit:[a-z:]* *[0-9]\{6,\} .*"
# A thread asleep for a pipe another process writes is woken by that process itself, not by its
# own process's relay thread (14-unix-sockets.md, 7.1): many sleepers, epoll and poll, signals,
# timeouts, stops; and round trips between two processes (about 2.5 times native's before, 1.2
# after; the Wine server's calls are such).
expect pipe_wake-native 0 "$out/pipe_wake" all
expect_line pipe_wake-native stdout "pipe_wake ok"
expect shadow-pipe_wake 0 $run --root / "$out/pipe_wake" all
expect_line shadow-pipe_wake stdout "pipe_wake ok"
expect shadow-pipe_wake-rt 0 $run --root / "$out/pipe_wake" rt 5000
# A child's epoll of a host pipe only this process holds, while this process polls two pipes in a
# direct sleep: the child's request for a new sample reaches this process's service through the
# sleep that takes it (14-unix-sockets.md, 7.1). Before, the sleep swallowed it and the child's
# epoll_wait timed out.
expect pipe_wake-host-service-native 0 sh -c '(sleep 0.5; echo x) | "$@"' sh "$out/pipe_wake" host-service
expect_line pipe_wake-host-service-native stdout "pipe_wake host-service ok"
expect shadow-pipe_wake-host-service 0 sh -c '(sleep 0.5; echo x) | "$@"' sh $run --root / "$out/pipe_wake" host-service
expect_line shadow-pipe_wake-host-service stdout "pipe_wake host-service ok"
expect_line shadow-pipe_wake-rt stdout "rt epoll [0-9]* ns"
# Pipes of different processes of the instance are used at once, each under a lock of its own,
# not one at a time under the instance's (21-object-scope.md, "Each pipe its own lock"): four
# processes at once were 5.2 times as slow as one before, 1.3 times after; natively 1.0.
expect pipe_parallel-native 0 "$out/pipe_parallel"
expect_line pipe_parallel-native stdout "pipe_parallel ok"
expect shadow-pipe_parallel 0 $run --root / "$out/pipe_parallel"
expect_line shadow-pipe_parallel stdout "pipe_parallel ok"
# --debug syscall-stats: each thread's calls, as strace -c (tracing.md); 0: as the thread ends.
expect shadow-syscall-stats 0 $run --debug syscall-stats=0 --root / "$out/segment_read"
expect_line shadow-syscall-stats stderr "vmia-syscalls: pid [0-9]* tid [0-9]* in [0-9.]* s: [0-9]* calls; .*writev 1 .*"
expect shadow-segment_read-window 0 $run --debug window=linear --root / "$out/segment_read"
expect_line shadow-segment_read-window stdout "segment_read ok"
# An IPv4 address on an AF_INET6 datagram socket: the worker refused it with EINVAL, and glibc's
# getaddrinfo then put every IPv6 answer before the IPv4 ones on a host with no IPv6 route.
# A host with no IPv6 sockets (a container's) has nothing to test, and the worker has none either:
# the check says it skipped.
if ! { selected udp6_mapped-native || selected shadow-udp6_mapped || selected shadow-udp6_mapped-window; }; then
    :
elif limited udp6_mapped-probe "$out/udp6_mapped" | grep -qx 'udp6_mapped skipped: no IPv6 sockets on this host'; then
    printf 'udp6_mapped: skipped (no IPv6 sockets on this host)\n'
else
    expect udp6_mapped-native 0 "$out/udp6_mapped"
    expect_line udp6_mapped-native stdout "udp6_mapped ok"
    expect shadow-udp6_mapped 0 $run --root / "$out/udp6_mapped"
    expect_line shadow-udp6_mapped stdout "udp6_mapped ok"
    expect shadow-udp6_mapped-window 0 $run --debug window=chunked --root / "$out/udp6_mapped"
    expect_line shadow-udp6_mapped-window stdout "udp6_mapped ok"
fi
# A gather with 0x67 and GS: the IR's (the shadow engine refuses it, refactor/90-known-defects.md).
expect seg_addr32-gather-native 0 "$out/seg_addr32" gather
expect_line seg_addr32-gather-native stdout "seg_addr32 gather ok"
expect shadow-seg_addr32-gather-interp 0 $run --debug interp --root / "$out/seg_addr32" gather
expect_line shadow-seg_addr32-gather-interp stdout "seg_addr32 gather ok"

# The worker's system call filter (host/linux/syscall_filter.h): 32-bit and x32 system calls end the
# process. Every process of the instance has it, the broker too, unless --debug no-seccomp.
expect syscall-filter 0 "$out/syscall_filter"
expect_line syscall-filter stdout PASSED
expect syscall-filter-unsafe 0 "$out/syscall_filter" unsafe
expect_line syscall-filter-unsafe stdout PASSED
# The filters of the worker's processes, broker and guest, while the guest waits: "2" for each
# (SECCOMP_MODE_FILTER). With a guest window whose processes are all in one host process (the
# options of $run name one and no window-fork=host) the broker is a thread of it, and the one
# host process is the instance's: its filter is the filter of every guest process in it, which
# guest code never sees (each guest thread's seccomp is core's, core/task/seccomp.h).
host_processes=2
case "$run_options" in
    *window-fork=host*) ;;
    *window=*) host_processes=1 ;;
esac
# What is counted is the filters each process has beyond the ones this script already runs under:
# a CI runner's service manager filters its jobs (systemd's RestrictSUIDSGID, ProtectKernel...), so
# the mode alone ("2") cannot tell the worker's filter from the runner's. Seccomp_filters (Linux 5.9)
# counts them; without it, only an unfiltered script can tell, and a filtered one says it skipped.
seccomp_field() { # field file...
    field=$1
    shift
    sed -n "s/^$field:[[:space:]]*//p" "$@" | tr '\n' ' '
}
own_filters=$(seccomp_field Seccomp_filters /proc/self/status)
own_mode=$(seccomp_field Seccomp /proc/self/status)
filters() { # added|none option...
    want=$1
    shift
    if [ -n "$own_filters" ]; then
        field=Seccomp_filters base=${own_filters% }
    elif [ "${own_mode% }" = 0 ]; then
        field=Seccomp base=0
    else
        printf 'filters: skipped (this script is filtered already, mode %s, and the kernel does not count filters)\n' "$own_mode"
        return 0
    fi
    $run "$@" --root / "$out/smoke" pause &
    broker=$!
    found=
    tries=0
    while [ "$tries" -lt 100 ]; do
        if [ "$host_processes" = 1 ]; then
            # The guest has started once the process has a thread besides the first (the guest's).
            [ "$(ls "/proc/$broker/task" 2>/dev/null | wc -l)" -ge 2 ] &&
                found="$(seccomp_field $field "/proc/$broker/status")" && break
        else
            guest=$(pgrep -P "$broker") && found="$(seccomp_field $field "/proc/$broker/status" \
                "/proc/$guest/status")" && [ -n "$found" ] && break
        fi
        tries=$((tries + 1))
        sleep 0.1
    done
    kill "$broker"
    wait "$broker" || :
    printf 'filters: %s (%s; this script: %s)\n' "$found" "$field" "$base"
    [ -n "$found" ] || return 1
    for count in $found; do
        if [ "$field" = Seccomp ]; then
            # Without counts, "added" is mode 2 over an unfiltered script and "none" is mode 0.
            case $want in added) [ "$count" = 2 ] ;; none) [ "$count" = 0 ] ;; esac || return 1
        else
            case $want in added) [ "$count" -gt "$base" ] ;; none) [ "$count" -eq "$base" ] ;; esac || return 1
        fi
    done
}
expect syscall-filter-worker 0 filters added
expect syscall-filter-worker-unsafe 0 filters none --debug no-seccomp

# Instructions that would leave translated code, enter a kernel or change the host's thread state
# (tests/linux/escape.c): each does what it does on 64-bit Linux, never on the host. Linux's
# answers first.
expect escape-host 0 env ESCAPE_HOST=1 "$out/escape"
expect_line escape-host stdout PASSED
expect "shadow-escape" 0 $run --root / "$out/escape"
expect_line "shadow-escape" stdout PASSED
expect shadow-escape-baseline 0 $run --cpu x86-64-v2 --root / "$out/escape"
expect_line shadow-escape-baseline stdout PASSED

# 32-bit code (tests/linux/compat.c), translated to 64-bit code: each case prints what the host
# kernel's compatibility mode gives the same program, on the host's CPU and on x86-64-v2.
expect shadow-compat-native 0 "$out/compat"
for cpu in '' x86-64-v2; do
    test_name=shadow-compat${cpu:+-baseline}
    expect "$test_name" 0 env $run ${cpu:+--cpu $cpu} --root / "$out/compat"
    if selected "$test_name" && ! cmp -s "$out/shadow-compat-native.out" "$out/$test_name.out"; then
        printf '%s: FAILED (output differs from the host kernel'"'"'s)\n' "$test_name"
        diff "$out/shadow-compat-native.out" "$out/$test_name.out" | head -n 20 | sed 's/^/    /'
        failed="$failed $test_name-output"
    fi
done
# Random 32-bit code (tests/linux/compat_fuzz.c): registers, flags, x87 and vector state, memory and
# the signals it raises, against the host kernel's, case by case, with the vector instructions the
# host's CPU has: the guest is shown the host's CPU (--cpu host), not the default baseline. Not yet: INT 0x80 system calls other than set_thread_area (int80). Code that writes
# itself also on pages written over and over (slots=4), which would be checked (engine/shadow/watch.h)
# if it did not write the rest of the block it runs in.
fuzz_isa=sse
grep -qw avx2 /proc/cpuinfo && fuzz_isa=avx2
grep -qw avx512f /proc/cpuinfo && fuzz_isa=avx512
# XSAVE's family apart, with the 64-bit code's xmm8-15 zero: where an XRSTOR leaves SSE or AVX
# state initial, the worker keeps it in use for the 64-bit code's registers that are not zero.
for fuzz in "shadow-compat-fuzz seed=1 count=400 isa=$fuzz_isa skip=int80,xsave" \
    "shadow-compat-fuzz-xsave seed=2 count=300 isa=$fuzz_isa only=fpenv,xsave xhigh=zero" \
    "shadow-compat-fuzz-smc seed=3 count=300 isa=$fuzz_isa only=smc slots=4"; do
    # shellcheck disable=SC2086
    set -- $fuzz
    test_name=$1
    shift
    expect "$test_name-native" 0 "$out/compat_fuzz" "$@"
    expect "$test_name" 0 $run --cpu host --root / "$out/compat_fuzz" "$@"
    if selected "$test_name" && ! cmp -s "$out/$test_name-native.out" "$out/$test_name.out"; then
        printf '%s: FAILED (output differs from the host kernel'"'"'s)\n' "$test_name"
        diff "$out/$test_name-native.out" "$out/$test_name.out" | head -n 10 | sed 's/^/    /'
        failed="$failed $test_name-output"
    fi
done

# The guest's TF (tests/linux/step.c): a SIGTRAP after each instruction, in 64-bit and 32-bit code,
# as the host kernel sends them.
expect shadow-step-native 0 "$out/step"
expect shadow-step 0 $run --root / "$out/step"
if selected shadow-step && ! cmp -s "$out/shadow-step-native.out" "$out/shadow-step.out"; then
    printf 'shadow-step: FAILED (output differs from the host kernel'"'"'s)\n'
    diff "$out/shadow-step-native.out" "$out/shadow-step.out" | head -n 10 | sed 's/^/    /'
    failed="$failed shadow-step-output"
fi

# Faults inside the code a guest window rewrites an instruction into (tests/linux/window_fault.c,
# arch/window.h): the guest's handler sees what the host kernel shows, in the ordinary mode, in both
# windows (which need FSGSBASE), and in the linear window's slot and reg variants (Windows', which
# do not).
for program in window_fault window_fault_pie; do
    base=shadow-$(echo "$program" | tr _ -)
    expect "$base-native" 0 "$out/$program"
    for mode in plain linear chunked slot reg; do
        test_name=$base-$mode
        case $mode in
        plain) window= ;;
        slot | reg) window="--debug window=linear --debug window-variant=$mode" ;;
        *) window="--debug window=$mode" ;;
        esac
        if [ "$mode" = linear ] || [ "$mode" = chunked ] && ! grep -qw fsgsbase /proc/cpuinfo; then continue; fi
        expect "$test_name" 0 $run $window --root / "$out/$program"
        if selected "$test_name" && ! cmp -s "$out/$base-native.out" "$out/$test_name.out"; then
            printf '%s: FAILED (output differs from the host kernel'"'"'s)\n' "$test_name"
            diff "$out/$base-native.out" "$out/$test_name.out" | head -n 10 | sed 's/^/    /'
            failed="$failed $test_name-output"
        fi
    done
done

# open(O_TMPFILE) in a host directory and in tmpfs, the file in SCM_RIGHTS, and linkat of its
# magic link (tests/linux/tmpfile.c), as the host kernel does them.
expect shadow-tmpfile-native 0 "$out/tmpfile"
expect shadow-tmpfile 0 $run --root / "$out/tmpfile"
if selected shadow-tmpfile && ! cmp -s "$out/shadow-tmpfile-native.out" "$out/shadow-tmpfile.out"; then
    printf 'shadow-tmpfile: FAILED (output differs from the host kernel'"'"'s)\n'
    diff "$out/shadow-tmpfile-native.out" "$out/shadow-tmpfile.out" | head -n 10 | sed 's/^/    /'
    failed="$failed shadow-tmpfile-output"
fi
# A directory made in the record of removed ones and used by its handle (tests/linux/reused_node.c),
# in the in-memory tmpfs over a pack root (core/fs/root.h) as vmia.wasm has it (check V runs it
# there too), against the host kernel's lines.
if selected shadow-reused-node; then
    reused=$out/reused-node-root
    rm -rf "$reused" "$out/reused-node-native" "$out/reused-node.pack"
    mkdir -p "$reused/tmp" "$out/reused-node-native"
    cp "$out/reused_node" "$reused/reused_node"
    if python3 "$runtime/tools/pack_rootfs.py" "$reused" "$out/reused-node.pack" >/dev/null; then
        expect shadow-reused-node-native 0 "$out/reused_node" "$out/reused-node-native"
        expect shadow-reused-node 0 $run --root "$out/reused-node.pack" /reused_node
        if ! cmp -s "$out/shadow-reused-node-native.out" "$out/shadow-reused-node.out"; then
            printf 'shadow-reused-node: FAILED (output differs from the host kernel'"'"'s)\n'
            diff "$out/shadow-reused-node-native.out" "$out/shadow-reused-node.out" | head -n 10 | sed 's/^/    /'
            failed="$failed shadow-reused-node-output"
        fi
    else
        printf '%s\n' 'shadow-reused-node: skipped (no python3 to make the pack root)'
    fi
fi
# mremap growing a private mapping of a file, in place and moved, PROT_NONE too (tests/linux/remap_file.c;
# core/mm/mm.c, fill_grown): the grown part reads the file, as the host kernel's does. Under --root / the
# host maps the file and grows it so itself; over a pack root an image file's mapping is a copy of its
# bytes, which vmia grows and fills from the file, and a file of the in-memory tmpfs is a host one.
if selected shadow-remap-file || selected shadow-remap-file-pack; then
    remap=$out/remap-file-root
    rm -rf "$remap" "$out/remap-file-native" "$out/remap-file.pack"
    mkdir -p "$remap/tmp" "$out/remap-file-native"
    cp "$out/remap_file" "$remap/remap_file"
    head -c 100000 "$out/remap_file" >"$remap/given"
    limited remap-file-native "$out/remap_file" "$remap/given" "$out/remap-file-native" >"$out/remap_file.want" 2>&1 || true
    expect shadow-remap-file 0 $run --root / "$out/remap_file" "$remap/given" "$out/remap-file-native"
    expect_same shadow-remap-file "$out/remap_file.want"
    if python3 "$runtime/tools/pack_rootfs.py" "$remap" "$out/remap-file.pack" >/dev/null; then
        expect shadow-remap-file-pack 0 $run --root "$out/remap-file.pack" /remap_file /given /tmp
        expect_same shadow-remap-file-pack "$out/remap_file.want"
    else
        printf '%s\n' 'shadow-remap-file-pack: skipped (no python3 to make the pack root)'
    fi
fi
# How much one read or write moves where Linux moves it all (tests/linux/rw_whole.c): devices,
# regular files and a blocking pipe write, against the host kernel's answer.
expect shadow-rw-whole-native 0 "$out/rw_whole"
expect shadow-rw-whole 0 $run --root / "$out/rw_whole"
if selected shadow-rw-whole && ! cmp -s "$out/shadow-rw-whole-native.out" "$out/shadow-rw-whole.out"; then
    printf 'shadow-rw-whole: FAILED (output differs from the host kernel'"'"'s)\n'
    diff "$out/shadow-rw-whole-native.out" "$out/shadow-rw-whole.out" | head -n 10 | sed 's/^/    /'
    failed="$failed shadow-rw-whole-output"
fi
# Opens by a directory descriptor while another thread mounts and unmounts a tmpfs
# (tests/linux/mount_race.c): an open that sleeps without the locks finds its mount again
# (core/fd/files.h, KernelPath). The guest is root under the worker; natively it would need root.
expect shadow-mount-race 0 timeout 120 $run --root / "$out/mount_race"
expect_line shadow-mount-race stdout PASSED
# An open file keeps the mount it was opened through (tests/linux/file_mount.c,
# GuestFdResource.mount_id): statx of the descriptor and fdinfo name it, a bind's own, through a
# lazy unmount and a fork. The guest is root under the worker.
expect shadow-file-mount 0 $run --root / "$out/file_mount"
expect_line shadow-file-mount stdout PASSED
# Files of terabytes that hold a few bytes, in tmpfs (tests/linux/sparse.c): they cost what they
# hold, and what a shrink took reads as zero again, against the host kernel's answer.
expect shadow-sparse-native 0 "$out/sparse"
expect shadow-sparse 0 $run --root / "$out/sparse"
if selected shadow-sparse && ! cmp -s "$out/shadow-sparse-native.out" "$out/shadow-sparse.out"; then
    printf 'shadow-sparse: FAILED (output differs from the host kernel'"'"'s)\n'
    diff "$out/shadow-sparse-native.out" "$out/shadow-sparse.out" | head -n 10 | sed 's/^/    /'
    failed="$failed shadow-sparse-output"
fi
# copy_file_range, sendfile and posix_fadvise (tests/linux/copy.c) as the host kernel answers them,
# on a host directory (whose files the host copies between) and on the instance's /tmp (tmpfs).
rm -rf "$out/copy-native" "$out/copy-host" && mkdir -p "$out/copy-native" "$out/copy-host"
# The real interval timer (alarm, setitimer, getitimer) and the CPU times (times, getrusage)
# (tests/linux/timers.c) as the host kernel reports them.
expect shadow-timers-native 0 "$out/timers"
expect shadow-timers 0 $run --root / "$out/timers"
if selected shadow-timers && ! cmp -s "$out/shadow-timers-native.out" "$out/shadow-timers.out"; then
    printf 'shadow-timers: FAILED (output differs from the host kernel'"'"'s)\n'
    diff "$out/shadow-timers-native.out" "$out/shadow-timers.out" | head -n 10 | sed 's/^/    /'
    failed="$failed shadow-timers-output"
fi
# /dev/kmsg (tests/linux/kmsg.c) as the host kernel's: natively only where the host's log may be
# written (root; it says SKIPPED otherwise), and under the worker as the guest's root, where it is
# the instance's own log, which it also overruns (natively that writes a megabyte to the host's).
expect kmsg-native 0 "$out/kmsg"
expect shadow-kmsg 0 $run --user 0 --root / "$out/kmsg" overtake
expect_line shadow-kmsg stdout PASSED
# /proc/PID/root as the host kernel's (tests/linux/proc_root.c).
expect proc-root-native 0 "$out/proc_root"
expect shadow-proc-root 0 $run --root / "$out/proc_root"
expect_line shadow-proc-root stdout PASSED
# NETLINK_GENERIC's nlctrl and NETLINK_SOCK_DIAG's answers as the host kernel's (tests/linux/genetlink.c,
# sock_diag.c): the families and sockets the programs ask about are their own, the same on both.
for diag in genetlink sock_diag; do
    expect shadow-$diag-native 0 "$out/$diag"
    expect shadow-$diag 0 $run --root / "$out/$diag"
    expect_line shadow-$diag stdout PASSED
    expect_same shadow-$diag "$out/shadow-$diag-native.out"
done
# iptables-restore of the rules Android's netd installs, and of rules x_tables refuses
# (tests/linux/xtables_restore.sh, with the host's iptables-legacy), as the host kernel takes them:
# natively in a network namespace of its own (root and unshare -n), under the worker in the
# instance's own tables (runtime/refactor/10-network.md, "Socket accounting").
if [ "$(id -u)" = 0 ] && command -v unshare >/dev/null 2>&1 && unshare -n true 2>/dev/null; then
    expect shadow-xtables-restore-native 0 unshare -n sh "$here/xtables_restore.sh"
    expect shadow-xtables-restore 0 $run --root / /bin/sh "$here/xtables_restore.sh"
    expect_same shadow-xtables-restore "$out/shadow-xtables-restore-native.out"
    if selected shadow-xtables-restore && grep -q SKIPPED "$out/shadow-xtables-restore.out"; then
        printf 'shadow-xtables-restore: skipped (no iptables-legacy-restore on the host)\n'
    fi
elif selected shadow-xtables-restore; then
    printf 'shadow-xtables-restore: skipped (the native run needs root and unshare -n)\n'
fi
expect personality-native 0 "$out/personality"
expect personality 0 $run --root / "$out/personality"
expect_line personality stdout PASSED
if selected personality && ! cmp -s "$out/personality-native.out" "$out/personality.out"; then
    printf 'personality: FAILED (output differs from the host kernel'"'"'s)\n'
    diff "$out/personality-native.out" "$out/personality.out" | head -n 10 | sed 's/^/    /'
    failed="$failed personality-output"
fi
# The clocks, sleeps and getrandom (tests/linux/clocks.c) answer as the host kernel does.
expect shadow-clocks-native 0 "$out/clocks"
expect shadow-clocks 0 $run --root / "$out/clocks"
if selected shadow-clocks && ! cmp -s "$out/shadow-clocks-native.out" "$out/shadow-clocks.out"; then
    printf 'shadow-clocks: FAILED (output differs from the host kernel'"'"'s)\n'
    diff "$out/shadow-clocks-native.out" "$out/shadow-clocks.out" | head -n 10 | sed 's/^/    /'
    failed="$failed shadow-clocks-output"
fi
# Blocking reads and writes of pipes, an eventfd and a timerfd, woken, cut short by signals and
# carried on across waits (tests/linux/park.c), as the host kernel does them.
expect park-native 0 "$out/park"
expect park 0 $run --root / "$out/park"
if selected park && ! cmp -s "$out/park-native.out" "$out/park.out"; then
    printf 'park: FAILED (output differs from the host kernel'"'"'s)\n'
    diff "$out/park-native.out" "$out/park.out" | head -n 10 | sed 's/^/    /'
    failed="$failed park-output"
fi
# IA-32 programs (runtime/refactor/57-ia32.md), compared with the host's IA32_EMULATION. A host
# kernel without it runs none natively (126): the guests' runs are then checked on their own.
ia32_native=0
if selected ia32; then
    ia32_status=0
    limited ia32-probe "$out/ia32" >/dev/null 2>&1 || ia32_status=$?
    [ "$ia32_status" -lt 126 ] && ia32_native=1
fi
expect ia32 0 $run --root / "$out/ia32"
expect_line ia32 stdout PASSED
expect cmdline-native 0 "$out/cmdline"
expect cmdline 0 $run --root / "$out/cmdline"
expect_line cmdline stdout PASSED
if selected cmdline && ! cmp -s "$out/cmdline-native.out" "$out/cmdline.out"; then
    printf 'cmdline: FAILED (output differs from the host kernel'"'"'s)\n'
    diff "$out/cmdline-native.out" "$out/cmdline.out" | head -n 10 | sed 's/^/    /'
    failed="$failed cmdline-output"
fi
expect proc-status-native 0 "$out/proc_status"
expect_line proc-status-native stdout PASSED
expect proc-status 0 $run --root / "$out/proc_status"
expect_line proc-status stdout PASSED
expect proc-status-user 0 $run --user 1000 --root / "$out/proc_status"
expect_line proc-status-user stdout PASSED
expect ldt-native 0 "$out/ldt"
expect ldt 0 $run --root / "$out/ldt"
expect_line ldt stdout PASSED
if selected ldt && ! cmp -s "$out/ldt-native.out" "$out/ldt.out"; then
    printf 'ldt: FAILED (output differs from the host kernel'"'"'s)\n'
    diff "$out/ldt-native.out" "$out/ldt.out" | head -n 10 | sed 's/^/    /'
    failed="$failed ldt-output"
fi
for test_name in ia32 ia32-park ia32-exec-wait ia32-ldt; do
    binary=$(printf '%s' "$test_name" | tr - _)
    [ "$test_name" = ia32 ] || expect "$test_name" 0 $run --root / "$out/$binary"
    selected "$test_name" || continue
    if [ "$ia32_native" = 0 ]; then
        printf '%s-native: SKIPPED (the host kernel runs no IA-32 program)\n' "$test_name"
        continue
    fi
    expect "$test_name-native" 0 "$out/$binary"
    if ! cmp -s "$out/$test_name-native.out" "$out/$test_name.out"; then
        printf '%s: FAILED (output differs from the host kernel'"'"'s)\n' "$test_name"
        diff "$out/$test_name-native.out" "$out/$test_name.out" | head -n 10 | sed 's/^/    /'
        failed="$failed $test_name-output"
    fi
done
# ptrace across IA-32 and x86-64 (runtime/refactor/57-ia32.md, "ptrace"): the tracee's view in
# GETREGSET, the tracer's in GETREGS and PEEKUSER, words of the tracer's size; as the host shows it.
for pair in 64-64 64-32 32-64 32-32; do
    tracer=${pair%-*} tracee=${pair#*-}
    test_name=ptrace-views-$pair
    expect "$test_name" 0 timeout 30 $run --root / "$out/ptrace_views_$tracer" "$out/ptrace_views_$tracee"
    expect_line "$test_name" stdout PASSED
    selected "$test_name" || continue
    if [ "$ia32_native" = 0 ] && [ "$pair" != 64-64 ]; then
        printf '%s-native: SKIPPED (the host kernel runs no IA-32 program)\n' "$test_name"
        continue
    fi
    expect "$test_name-native" 0 timeout 30 "$out/ptrace_views_$tracer" "$out/ptrace_views_$tracee"
    if ! cmp -s "$out/$test_name-native.out" "$out/$test_name.out"; then
        printf '%s: FAILED (output differs from the host kernel'"'"'s)\n' "$test_name"
        diff "$out/$test_name-native.out" "$out/$test_name.out" | head -n 10 | sed 's/^/    /'
        failed="$failed $test_name-output"
    fi
done
expect ia32-spawn 0 $run --root / "$out/ia32_spawn"
expect_line ia32-spawn stdout PASSED
# Blocking accept, connect, send and receive of host TCP and UDP sockets, woken, cut short by
# signals (with and without SA_RESTART) and timed out (tests/linux/net_park.c), as the host kernel
# does them.
expect net-park-native 0 "$out/net_park"
expect net-park 0 $run --root / "$out/net_park"
if selected net-park && ! cmp -s "$out/net-park-native.out" "$out/net-park.out"; then
    printf 'net-park: FAILED (output differs from the host kernel'"'"'s)\n'
    diff "$out/net-park-native.out" "$out/net-park.out" | head -n 10 | sed 's/^/    /'
    failed="$failed net-park-output"
fi
# execve while other threads spin, wait in the kernel, take a flood of signals, call execve too or
# run a vfork child (tests/linux/exec_wait.c), as the host kernel does it.
expect exec-wait-native 0 "$out/exec_wait"
expect exec-wait 0 $run --root / "$out/exec_wait"
if selected exec-wait && ! cmp -s "$out/exec-wait-native.out" "$out/exec-wait.out"; then
    printf 'exec-wait: FAILED (output differs from the host kernel'"'"'s)\n'
    diff "$out/exec-wait-native.out" "$out/exec-wait.out" | head -n 10 | sed 's/^/    /'
    failed="$failed exec-wait-output"
fi
# A fixed-address program (ET_EXEC) changes its own image's protection and grows its brk heap.
expect shadow-fixed-image-native 0 "$out/smoke" fixed-image
expect shadow-fixed-image 0 $run --root / "$out/smoke" fixed-image
expect_line shadow-fixed-image stdout PASSED
expect shadow-copy-native 0 "$out/copy" "$out/copy-native"
expect shadow-copy 0 $run --root / "$out/copy" "$out/copy-host"
expect shadow-copy-tmpfs 0 $run --root / "$out/copy" /tmp
for name in shadow-copy shadow-copy-tmpfs; do
    if selected "$name" && ! cmp -s "$out/shadow-copy-native.out" "$out/$name.out"; then
        printf '%s: FAILED (output differs from the host kernel'"'"'s)\n' "$name"
        diff "$out/shadow-copy-native.out" "$out/$name.out" | head -n 10 | sed 's/^/    /'
        failed="$failed $name-output"
    fi
done

# A root file system of the guest's own, which its paths, ".." and symbolic links cannot leave.
root=$out/root
rm -rf "$root"
mkdir -p "$root/bin" "$root/tmp"
chmod 1777 "$root/tmp" # a /tmp, whatever the umask that made it (a CI runner's is 0077)
cp "$out/smoke" "$root/bin/smoke"
expect "shadow-confined-root" 0 $run -e SMOKE_ENV=yes --root $root /bin/smoke
expect_line "shadow-confined-root" stdout PASSED
expect confined-root-missing 125 $run --root $root "$out/smoke"

# Path resolution and its cache (runtime/refactor/18-path-resolution.md) under each policy of a
# confined root: what the guest changes is seen at once, by its other processes too. With
# revalidate, a change made outside the instance is seen too.
for cache in trust revalidate none; do
    rm -rf "$root/p"
    expect "shadow-paths-$cache" 0 $run --root $root:$(root_mode $cache) /bin/smoke paths
    expect_line "shadow-paths-$cache" stdout PASSED
done
if selected "shadow-paths-external"; then
    rm -rf "$root/ext"
    mkdir -p "$root/ext/a"
    : >"$root/ext/a/f"
    (for _ in $(seq 1000); do
        if [ -e "$root/ext/ready" ]; then mv "$root/ext/a" "$root/ext/b"; break; fi
        sleep 0.01
    done) &
    renamer=$!
    expect "shadow-paths-external" 0 $run --root $root:cache=revalidate /bin/smoke external
    expect_line "shadow-paths-external" stdout PASSED
    wait "$renamer" || true
fi

# The root as an overlay (core/fs/overlayfs.h): the root is only read, the changes go to
# --upper, with whiteouts for what the guest removed.
layers=$out/overlay-shadow
rm -rf "$layers"
mkdir -p "$layers/upper"
limited overlay-lower "$out/smoke" overlay-lower "$layers/lower"
cp "$out/smoke" "$layers/lower/bin/smoke"
# A command over an empty upper directory: what an attempt that failed left there would fail the next.
over_empty() { # upper command...
    rm -rf "${1:?}"
    mkdir "$1"
    shift
    "$@"
}
expect "shadow-overlay" 0 over_empty "$layers/upper" $run --upper $layers/upper --root $layers/lower /bin/smoke overlay
expect_line "shadow-overlay" stdout PASSED
expect "shadow-overlay-layers" 0 sh -c 'cd "$1" && test "$(cat lower/etc/issue)" = lower && test -f lower/etc/dir/x &&
    test "$(cat upper/bin/ls)" = new && test -f upper/etc/dir/.wh..wh..opq && test -f upper/etc/issue && ! test -e upper/usr2 &&
    test -f lower/opt/deep/f && test -f upper/usr/lib/f && test -f upper/opt/deep/new && test -e upper/opt/.wh.g' \
    sh "$layers"
# Processes that change one name at once (core/fs/dir_lock.h): natively, then over a lower layer.
mkdir -p "$layers/race/bin" "$layers/race/d"
"$out/overlay_race" make "$layers/race/d"
cp "$out/overlay_race" "$layers/race/bin/"
expect native-overlay_race 0 over_empty "$layers/race-native" sh -c '"$1" make "$2" && "$1" run "$2"' \
    sh "$out/overlay_race" "$layers/race-native"
expect_line native-overlay_race stdout "overlay_race ok"
expect shadow-overlay_race 0 over_empty "$layers/race-upper" $run --upper $layers/race-upper --root $layers/race /bin/overlay_race run /d
expect_line shadow-overlay_race stdout "overlay_race ok"
# A descriptor opened to read where nothing is changed changes nothing. Its native oracle is a read-only
# bind mount, which takes root: run by hand (refactor/63-overlay-objects.md, section 7.5).
mkdir -p "$layers/kept/bin" "$layers/kept/m"
cp "$out/readonly_fd" "$layers/kept/bin/"
echo kept >"$layers/kept/f"
for place in "--root $layers/kept:ro /bin/readonly_fd /f" \
    "--root $layers/kept --upper $layers/kept-upper /bin/readonly_fd /f" \
    "--root $layers/kept -v $layers/kept:/m:ro /bin/readonly_fd /m/f"; do
    # shellcheck disable=SC2086
    expect shadow-readonly_fd 0 over_empty "$layers/kept-upper" $run $place
    expect_line shadow-readonly_fd stdout "readonly_fd ok"
done

# An immutable root (--root DIR:immutable, core/fs/indexfs.h): the same lower layer with
# links and a FIFO, read-only, its names and stats from memory. Every entry looks as it does without
# the index; below an overlay the overlay's checks pass; and a file the host changes all the same
# no longer opens (ESTALE).
immutable=$out/immutable-shadow
rm -rf "$immutable"
mkdir -p "$immutable/upper"
limited overlay-lower-immutable "$out/smoke" overlay-lower "$immutable/lower"
cp "$out/smoke" "$immutable/lower/bin/smoke"
ln -s ls "$immutable/lower/bin/sh"
ln -s /usr/lib "$immutable/lower/etc/lib"
ln -s missing "$immutable/lower/etc/dangling"
mkfifo "$immutable/lower/etc/fifo"
expect "shadow-immutable" 0 $run --root $immutable/lower:immutable /bin/smoke immutable
expect_line "shadow-immutable" stdout PASSED
# The walk compares every entry's lstat, link target, stat through it and listing (smoke statwalk)
# with the index and without it (trust), on this tree and on a copy of the test rootfs.
roots=layer
if [ -n "${VMIA_TEST_ROOTFS:-}" ] && selected shadow-immutable-walk-rootfs; then
    rm -rf "$immutable/rootfs"
    cp -a "$VMIA_TEST_ROOTFS" "$immutable/rootfs"
    cp "$out/smoke" "$immutable/rootfs/bin/smoke"
    roots="layer rootfs"
fi
for tag in $roots; do
    root=$immutable/lower
    [ "$tag" = rootfs ] && root=$immutable/rootfs
    for cache in immutable trust; do
        expect "shadow-immutable-walk-$tag-$cache" 0 $run --root $root:$(root_mode $cache) \
            /bin/smoke statwalk /
    done
    expect "shadow-immutable-walk-$tag" 0 cmp "$out/shadow-immutable-walk-$tag-immutable.out" \
        "$out/shadow-immutable-walk-$tag-trust.out"
done
rm -rf "$immutable/rootfs"
rm -rf "$immutable/overlay-lower"
limited overlay-lower-immutable-overlay "$out/smoke" overlay-lower "$immutable/overlay-lower"
cp "$out/smoke" "$immutable/overlay-lower/bin/smoke"
expect "shadow-immutable-overlay" 0 over_empty "$immutable/upper" $run --upper $immutable/upper --root $immutable/overlay-lower:immutable /bin/smoke overlay
expect_line "shadow-immutable-overlay" stdout PASSED
if selected "shadow-immutable-changed"; then
    rm -rf "$immutable/upper"
    mkdir -p "$immutable/upper"
    (for _ in $(seq 1000); do
        if [ -e "$immutable/upper/ready" ]; then echo changed >>"$immutable/lower/etc/issue"; break; fi
        sleep 0.01
    done) &
    changer=$!
    expect "shadow-immutable-changed" 0 $run --upper $immutable/upper --root $immutable/lower:immutable /bin/smoke immutable-changed
    expect_line "shadow-immutable-changed" stdout PASSED
    expect_line "shadow-immutable-changed" stderr \
        'vmia: /etc/issue changed in a layer declared immutable; refusing it (ESTALE)'
    wait "$changer" || true
fi
# etc/lib names /usr/lib inside the guest's root, but the host's /usr/lib outside it: what walks OUT
# afterwards (an upload of the checks' output, a cp -r) would go down the host's tree, into
# directories it may not read (Ubuntu's /usr/lib/ssl/private).
rm -f "$immutable/lower/etc/lib"

# Credentials (runtime/refactor/15-credentials.md). The expectations are Linux's: as root, the host
# kernel checks them first.
# The checks switch to other users, who must be able to reach their directories: where a directory
# above OUT_DIR is closed to others, they work in a directory of their own under /tmp.
cred_base=$out
path=$out
while [ "$path" != / ]; do
    case $(stat -c %A "$path") in
        *[xt]) ;;
        *) cred_base=$(mktemp -d /tmp/vmia-cred.XXXXXX) && chmod 755 "$cred_base" && break ;;
    esac
    path=$(dirname "$path")
done
[ "$(id -u)" = 0 ] || ! selected cred-host-root || printf 'cred-host-root: skipped (needs root)\n'
if [ "$(id -u)" = 0 ] && selected cred-host-root; then
    rm -rf "$cred_base/cred-host"
    mkdir -m 755 "$cred_base/cred-host"
    expect cred-host-root 0 "$out/cred" root "$cred_base/cred-host"
    expect_line cred-host-root stdout PASSED
fi
# File capabilities (security.capability) as the host kernel keeps them: the oracle of
# shadow-cred-filecaps.
[ "$(id -u)" = 0 ] || ! selected cred-filecaps-host-root || printf 'cred-filecaps-host-root: skipped (needs root)\n'
if [ "$(id -u)" = 0 ] && selected cred-filecaps-host-root; then
    rm -rf "$cred_base/filecaps-host"
    mkdir -m 755 "$cred_base/filecaps-host"
    expect cred-filecaps-host-root 0 "$out/cred" filecaps "$cred_base/filecaps-host"
    expect_line cred-filecaps-host-root stdout PASSED
    umount "$cred_base/filecaps-host/tmpfs" "$cred_base/filecaps-host/nosuid" 2>/dev/null || : # what a failed run left mounted
fi
# A root whose records the host refuses the worker's user (the host's own "/" for a user who does
# not own it, as on a CI runner): another guest user's FIFOs and sockets are theirs all the same,
# marker files that every open in the mount looks for (core/fs/hostfs.h, KernelHostfsLower.may_record).
# Run as root, the worker drops to an ordinary host user, nobody, whose root is root's.
[ "$(id -u)" = 0 ] || ! selected shadow-special-refused-root || printf 'shadow-special-refused-root: skipped (needs root)\n'
if [ "$(id -u)" = 0 ] && selected shadow-special-refused-root; then
    if command -v setpriv >/dev/null 2>&1; then
        refused=$(mktemp -d /tmp/vmia-refused.XXXXXX)
        chmod 755 "$refused"
        mkdir -m 1777 "$refused/tmp"
        mkdir -m 700 "$refused/home"
        cp "$vmia" "$out/smoke" "$refused/"
        chmod 755 "$refused/vmia" "$refused/smoke"
        chown 65534:65534 "$refused/home"
        expect shadow-special-refused-root 0 setpriv --reuid=65534 --regid=65534 --clear-groups \
            env VMIA_HOME="$refused/home" "$refused/vmia" run $run_options --root "$refused" /smoke special-files
        expect_line shadow-special-refused-root stdout PASSED
        rm -rf "$refused"
    else
        printf 'shadow-special-refused-root: skipped (no setpriv to drop to an ordinary host user)\n'
    fi
fi
# The same where the root is the user's but on a read-only host mount with a writable /tmp below
# it, as systemd's ProtectSystem=strict and PrivateTmp make a CI runner's "/".
[ "$(id -u)" = 0 ] || ! selected shadow-special-readonly-root || printf 'shadow-special-readonly-root: skipped (needs root)\n'
if [ "$(id -u)" = 0 ] && selected shadow-special-readonly-root; then
    if command -v setpriv >/dev/null 2>&1 && command -v unshare >/dev/null 2>&1; then
        readonly_root=$(mktemp -d /tmp/vmia-readonly.XXXXXX)
        chmod 755 "$readonly_root"
        mkdir -m 1777 "$readonly_root/tmp"
        mkdir -m 700 "$readonly_root/home"
        cp "$vmia" "$out/smoke" "$readonly_root/"
        chmod 755 "$readonly_root/vmia" "$readonly_root/smoke"
        chown 65534:65534 "$readonly_root" "$readonly_root/home"
        expect shadow-special-readonly-root 0 unshare -m --propagation private sh -c '
            r=$1
            shift
            mount --bind "$r/tmp" "$r/tmp" && mount --bind "$r/home" "$r/home" && mount --rbind "$r" "$r" &&
                mount -o remount,bind,ro "$r" &&
                exec setpriv --reuid=65534 --regid=65534 --clear-groups env VMIA_HOME="$r/home" "$r/vmia" run "$@"
        ' sh "$readonly_root" $run_options --root "$readonly_root" /smoke special-files
        expect_line shadow-special-readonly-root stdout PASSED
        rm -rf "$readonly_root"
    else
        printf 'shadow-special-readonly-root: skipped (no setpriv or unshare)\n'
    fi
fi
no_host_setid() { # DIR: no file below DIR has a set-user-ID or set-group-ID bit on the host
    found=$(find "$1" -perm /6000 -print)
    [ -z "$found" ] || { printf 'host set-ID bits on:\n%s\n' "$found"; return 1; }
}
cred() { # [OPTION...] -- MODE ARGS...: the guest program, run with those options
    options=
    while [ "$1" != -- ]; do
        options="$options $1"
        shift
    done
    shift
    # shellcheck disable=SC2086 # options without spaces
    $run $options --root / "$out/cred" "$@"
}
# Supplementary groups up to Linux's NGROUPS_MAX, 65536 (refactor/15-credentials.md, section 29):
# 1000 and 65536 groups read back by getgroups, /proc/self/status, a thread, a fork child and an
# exec'd program, a file read by the last of them, EINVAL at 65537. As root, natively first.
if selected shadow-cred-groups; then
    dir=$cred_base/cred-groups
    rm -rf "$dir"
    mkdir -m 755 "$dir" "$dir/native" "$dir/shadow"
    if [ "$(id -u)" = 0 ]; then
        expect shadow-cred-groups-native 0 "$out/groups" run "$dir/native"
        expect_line shadow-cred-groups-native stdout PASSED
    else
        printf 'shadow-cred-groups-native: skipped (needs root to set groups natively)\n'
    fi
    expect shadow-cred-groups 0 $run --root / "$out/groups" run "$dir/shadow"
    expect_line shadow-cred-groups stdout PASSED
    rm -rf "$dir"
fi
# proc's mount options (refactor/15-credentials.md, section 30): mount -t proc with hidepid= and gid=
# in a mount namespace of the test's own, remounts, what a user sees of other processes, and the
# options in /proc/self/mounts and mountinfo. As root, natively first; the remount of the /proc a
# process starts with only under vmia (natively it would be the host's /proc).
# Mount namespaces go with the processes in them: more of them, one after another, than an
# instance holds at once, while one a live process was left in keeps its mount.
if [ "$(id -u)" = 0 ] && unshare -m true 2>/dev/null; then
    expect mount-namespace-exit-native 0 timeout 60 "$out/mount_namespace_exit"
    expect_line mount-namespace-exit-native stdout PASSED
else
    printf 'mount-namespace-exit-native: skipped (needs root and a mount namespace natively)\n'
fi
expect shadow-mount-namespace-exit 0 timeout 120 $run --user 0 --root / "$out/mount_namespace_exit"
expect_line shadow-mount-namespace-exit stdout PASSED
if selected shadow-cred-procmount; then
    dir=$cred_base/cred-procmount
    rm -rf "$dir"
    mkdir -m 755 "$dir" "$dir/native" "$dir/shadow"
    if [ "$(id -u)" = 0 ] && unshare -m true 2>/dev/null; then
        expect shadow-cred-procmount-native 0 "$out/procmount" mount "$dir/native"
        expect_line shadow-cred-procmount-native stdout PASSED
    else
        printf 'shadow-cred-procmount-native: skipped (needs root and a mount namespace natively)\n'
    fi
    expect shadow-cred-procmount 0 $run --root / "$out/procmount" mount "$dir/shadow"
    expect_line shadow-cred-procmount stdout PASSED
    expect shadow-cred-procmount-builtin 0 $run --root / "$out/procmount" builtin
    expect_line shadow-cred-procmount-builtin stdout PASSED
    rm -rf "$dir"
fi
# A descriptor a process hands a fork child and an exec's new worker after it mounted a file system
# at run time (smoke mount-fork, core/task/exec_record.h): the start-up mount it is of keeps its key
# though the new mount comes before it in the table, and the child joins the mount namespace and
# attaches the new mount before it adopts a descriptor of it. As root in a namespace of its own,
# natively first.
if selected shadow-mount-fork; then
    if [ "$(id -u)" = 0 ] && unshare -m true 2>/dev/null; then
        expect shadow-mount-fork-native 0 "$out/smoke" mount-fork
        expect_line shadow-mount-fork-native stdout PASSED
    else
        printf 'shadow-mount-fork-native: skipped (needs root and a mount namespace natively)\n'
    fi
    expect shadow-mount-fork 0 $run --root / "$out/smoke" mount-fork
    expect_line shadow-mount-fork stdout PASSED
fi
# A thread that unmaps its own stack and then ends (bionic's __exit_with_stack_teardown): the
# process goes on (smoke stack-teardown; on Windows host/win32/guest.c, mem_unmap).
if selected shadow-stack-teardown; then
    expect shadow-stack-teardown-native 0 "$out/smoke" stack-teardown
    expect_line shadow-stack-teardown-native stdout PASSED
    expect shadow-stack-teardown 0 $run --root / "$out/smoke" stack-teardown
    expect_line shadow-stack-teardown stdout PASSED
fi
# A fork child of a process with much private memory it never wrote has what it wrote and zeros
# elsewhere (smoke fork-sparse; on Windows, what the child costs: host/win32/fork.c).
if selected shadow-fork-sparse; then
    expect shadow-fork-sparse-native 0 "$out/smoke" fork-sparse
    expect_line shadow-fork-sparse-native stdout PASSED
    expect shadow-fork-sparse 0 $run --root / "$out/smoke" fork-sparse
    expect_line shadow-fork-sparse stdout PASSED
fi
# Threads of one process that sleep at once on the process table (/proc/PID/cmdline reads of
# processes that come and go, their own children's ends): none misses its wake-up (smoke
# remote-waiters; on Windows host/win32/children.c).
if selected shadow-remote-waiters; then
    expect shadow-remote-waiters-native 0 "$out/smoke" remote-waiters
    expect_line shadow-remote-waiters-native stdout PASSED
    expect shadow-remote-waiters 0 $run --root / "$out/smoke" remote-waiters
    expect_line shadow-remote-waiters stdout PASSED
fi
if selected shadow-cred-root; then
    dir=$cred_base/cred-shadow
    rm -rf "$dir"
    mkdir -m 755 "$dir" "$dir/root" "$dir/user" "$dir/setuid-off" "$dir/setuid-on"
    # root by default: set*id, capabilities, prctl, groups, DAC, the sticky bit and kill.
    expect "shadow-cred-root" 0 cred -- root "$dir/root"
    expect_line "shadow-cred-root" stdout PASSED
    # Device nodes on a tmpfs the guest mounts: their numbers, their drivers, nodev and CAP_MKNOD.
    mkdir -m 755 "$dir/devnode"
    expect "shadow-cred-devnode" 0 cred -- devnode "$dir/devnode"
    expect_line "shadow-cred-devnode" stdout PASSED
    # File capabilities on a host directory and on tmpfs mounts (one nosuid): what setxattr takes and
    # getxattr gives, CAP_SETFCAP, what chown, truncate and a write take, and what an exec by a plain
    # user gains (they count only with --allow-setuid, as set-ID bits do).
    mkdir -m 755 "$dir/filecaps"
    expect "shadow-cred-filecaps" 0 cred --allow-setuid -- filecaps "$dir/filecaps"
    expect_line "shadow-cred-filecaps" stdout PASSED
    # POSIX ACLs on a tmpfs the guest mounts: set and get, the mode, a named user, chmod, inheritance.
    mkdir -m 755 "$dir/acl"
    expect "shadow-cred-acl" 0 cred -- acl "$dir/acl"
    expect_line "shadow-cred-acl" stdout PASSED
    expect "shadow-cred-whoami" 0 cred -- whoami
    expect_line "shadow-cred-whoami" stdout 'uid=0 euid=0 suid=0 gid=0 egid=0 secure=0'
    # --user: a plain user, without capabilities, owning the host's files and what it makes.
    expect "shadow-cred-user" 0 cred --user 1000:1000 -- user 1000 1000 "$dir/user"
    expect_line "shadow-cred-user" stdout PASSED
    expect "shadow-cred-user-whoami" 0 cred --user 1000:100 -- whoami
    expect_line "shadow-cred-user-whoami" stdout 'uid=1000 euid=1000 suid=1000 gid=100 egid=100 secure=0'
    # An owner the guest gives a host file stays with the file (its user.vmia.owner attribute),
    # whatever identity a later run has.
    expect "shadow-cred-chown" 0 cred -- chown "$dir/owned" 1234 5678
    expect "shadow-cred-owner" 0 cred -- owner "$dir/owned" 1234 5678 644
    expect "shadow-cred-owner-user" 0 cred --user 1000 -- owner "$dir/owned" 1234 5678 644
    # A file of another user's, mode 0600: closed to a plain user, through either identity.
    expect "shadow-cred-secret" 0 cred -- chown "$dir/secret" 1 1
    chmod 600 "$dir/secret"
    expect "shadow-cred-unreadable" 0 cred -- unreadable "$dir/secret"
    expect "shadow-cred-unreadable-user" 0 cred --user 1000 -- unreadable "$dir/secret"
    # The owner cache (runtime/core/fd/owner.h): another process's chown and an outside writer's
    # attribute are seen at once.
    limited cred-owner-attribute "$out/cred" set-owner-attribute "$dir/cached" 4321 8765 >"$dir/attribute.log" 2>&1 &
    writer=$!
    expect "shadow-cred-owner-cache" 0 cred -- owner-cache "$dir/cached" 4321 8765
    expect_line "shadow-cred-owner-cache" stdout PASSED
    wait "$writer" || expect "shadow-cred-owner-attribute" 0 cat "$dir/attribute.log" /nonexistent
    # A host file system that cannot record owners refuses a chown that would change one.
    expect "shadow-cred-chown-refused" 0 cred --debug test-owner-unsupported -- chown-refused "$dir/refused"
    # Set-ID bits count only with --allow-setuid, and then not under no_new_privs.
    expect "shadow-cred-setuid-off" 0 cred -- setuid-exec "$dir/setuid-off" 0
    expect "shadow-cred-setuid-on" 0 cred --allow-setuid -- setuid-exec "$dir/setuid-on" 1
    expect_line "shadow-cred-setuid-on" stdout 'ok setuid-exec-no-new-privs'
    # A file made before the record held the set-ID bits, which has them on the host and no record:
    # the guest sees them, and its chmod moves them into the record.
    legacy=$dir/legacy-setid
    : >"$legacy"
    if chmod 4755 "$legacy" 2>/dev/null; then
        expect "shadow-cred-legacy-setid" 0 cred -- owner "$legacy" 0 0 4755
        expect "shadow-cred-legacy-chmod" 0 cred -- chmod "$legacy" 2711
        expect "shadow-cred-legacy-moved" 0 cred -- owner "$legacy" 0 0 2711
        expect "shadow-cred-legacy-host" 0 test "$(stat -c %a "$legacy")" = 711
    else
        printf 'shadow-cred-legacy-setid: skipped (the host refuses this user a set-user-ID file)\n'
    fi
    # The set-ID bits the guest gave are in records: no host file has one.
    expect "shadow-cred-no-host-setid" 0 no_host_setid "$dir"
fi
# A guest's extended attributes of files in host directories (cred xattr): the descriptor, path and
# l* calls, values and lists larger than one of the broker's messages, and, where the host lets this
# user (root), security.capability. The worker's seccomp cage has no attribute calls: the broker
# makes them (refactor/45-sandbox.md, BIO_XATTR). Natively first, the oracle: each run prints what
# the native one did, on the same kind of file system. Under --root / the worker's walk goes through
# the broker (no Landlock for the host's whole root); under another root, with Landlock where the
# host has it; and in a host tmpfs (/dev/shm), which takes values ext4 refuses, as a volume.
xattr_caps=0
[ "$(id -u)" = 0 ] && xattr_caps=1
xattr_case() { # name native-dir command...: the native run, then the guest's command, compared
    xattr_name=$1 xattr_native=$2
    shift 2
    rm -rf "$xattr_native"
    mkdir -m 755 "$xattr_native"
    expect "$xattr_name-native" 0 "$out/cred" xattr "$xattr_native" "$xattr_caps"
    expect "$xattr_name" 0 "$@"
    expect_same "$xattr_name" "$out/$xattr_name-native.out"
}
if selected shadow-cred-xattr; then
    dir=$cred_base/cred-xattr
    rm -rf "$dir"
    mkdir -m 755 "$dir" "$dir/guest" "$dir/uncaged"
    xattr_case shadow-cred-xattr "$dir/native" cred -- xattr "$dir/guest" "$xattr_caps"
    expect shadow-cred-xattr-uncaged 0 cred --debug no-seccomp -- xattr "$dir/uncaged" "$xattr_caps"
    expect_same shadow-cred-xattr-uncaged "$out/shadow-cred-xattr-native.out"
fi
if selected shadow-cred-xattr-rootfs && [ -n "${VMIA_TEST_ROOTFS:-}" ]; then
    dir=$cred_base/cred-xattr-rootfs
    rm -rf "$dir"
    mkdir -m 755 "$dir" "$dir/guest" "$dir/bin"
    cp "$out/cred" "$dir/bin/cred" # a file of its own: $out/cred may be a link to a host path
    xattr_case shadow-cred-xattr-rootfs "$dir/native" $run --root "$VMIA_TEST_ROOTFS:ro" -v "$dir/guest:/mnt/xattr" \
        -v "$dir/bin:/mnt/bin:ro" /mnt/bin/cred xattr /mnt/xattr "$xattr_caps"
elif selected shadow-cred-xattr-rootfs; then
    printf 'shadow-cred-xattr-rootfs: skipped (no VMIA_TEST_ROOTFS)\n'
fi
if selected shadow-cred-xattr-tmpfs && [ -d /dev/shm ] && [ -w /dev/shm ]; then
    dir=$(mktemp -d /dev/shm/vmia-xattr.XXXXXX)
    mkdir -m 755 "$dir/guest"
    xattr_case shadow-cred-xattr-tmpfs "$dir/native" cred -v "$dir/guest:/mnt/xattr" -- xattr /mnt/xattr "$xattr_caps"
    rm -rf "$dir"
elif selected shadow-cred-xattr-tmpfs; then
    printf 'shadow-cred-xattr-tmpfs: skipped (no writable /dev/shm)\n'
fi
# File capabilities (cred fcaps; refactor/15-credentials.md, section 28): setxattr's checks, a user's
# execve of a file with capabilities, and their removal by a write, a truncation and a chown. As root,
# natively first, the oracle: in a host directory and a tmpfs, where they count, and in a nosuid
# tmpfs, where they do not. Under vmia they count with --allow-setuid and on a mount without nosuid,
# in a host directory (caged and not) and in the guest's tmpfs. The guest's capabilities of a host
# file are in vmia's owner record (version 3, core/fd/owner.h), never the host's own security.capability.
host_caps() { # FILE: the guest's capabilities are in vmia's record, and the host's attribute is not set
    python3 -I -c 'import os, sys
names = os.listxattr(sys.argv[1])
ok = "user.vmia.owner" in names and os.getxattr(sys.argv[1], "user.vmia.owner")[0] == 3
sys.exit(0 if ok and "security.capability" not in names else 1)' "$1"
}
if selected shadow-cred-fcaps; then
    dir=$cred_base/cred-fcaps
    rm -rf "$dir"
    mkdir -m 755 "$dir"
    cp "$out/cred" "$dir/cred" # a file of its own, in a directory every user may search
    chmod 755 "$dir/cred"
    for case in native native-tmpfs native-nosuid on off tmpfs nosuid uncaged; do mkdir -m 755 "$dir/$case"; done
    if [ "$(id -u)" = 0 ]; then
        expect shadow-cred-fcaps-native 0 "$dir/cred" fcaps "$dir/native" 1 none
        expect_line shadow-cred-fcaps-native stdout PASSED
        if mount -t tmpfs fcaps-probe "$dir/native-tmpfs" 2>/dev/null && umount "$dir/native-tmpfs"; then
            expect shadow-cred-fcaps-native-tmpfs 0 "$dir/cred" fcaps "$dir/native-tmpfs" 1 tmpfs
            expect shadow-cred-fcaps-native-nosuid 0 "$dir/cred" fcaps "$dir/native-nosuid" 0 tmpfs-nosuid
        else
            printf 'shadow-cred-fcaps-native-tmpfs: skipped (the host does not let root mount a tmpfs)\n'
        fi
    else
        printf 'shadow-cred-fcaps-native: skipped (needs root to set file capabilities natively)\n'
    fi
    expect shadow-cred-fcaps-on 0 cred --allow-setuid -- fcaps "$dir/on" 1 none
    expect_line shadow-cred-fcaps-on stdout 'ok fcaps-exec-honored'
    expect shadow-cred-fcaps-off 0 cred -- fcaps "$dir/off" 0 none
    expect_line shadow-cred-fcaps-off stdout 'ok fcaps-exec-ignored'
    expect shadow-cred-fcaps-uncaged 0 cred --allow-setuid --debug no-seccomp -- fcaps "$dir/uncaged" 1 none
    expect shadow-cred-fcaps-tmpfs 0 cred --allow-setuid -- fcaps "$dir/tmpfs" 1 tmpfs
    expect shadow-cred-fcaps-nosuid 0 cred --allow-setuid -- fcaps "$dir/nosuid" 0 tmpfs-nosuid
    expect shadow-cred-fcaps-host-record 0 host_caps "$dir/on/fcaps-data"
    rm -rf "$dir"
fi
# The CI runner's service runs with systemd's RestrictSUIDSGID=yes, as an ordinary user: a host call
# that would give a file a set-ID bit is EPERM. As root, the worker drops to nobody and runs under
# the same filter (restrict_suid.c), and the checks above must pass all the same.
[ "$(id -u)" = 0 ] || ! selected shadow-cred-restricted || printf 'shadow-cred-restricted: skipped (needs root)\n'
if [ "$(id -u)" = 0 ] && selected shadow-cred-restricted; then
    if ! command -v setpriv >/dev/null 2>&1; then
        printf 'shadow-cred-restricted: skipped (no setpriv to drop to an ordinary host user)\n'
    elif [ ! -x "$out/restrict_suid" ]; then
        printf 'shadow-cred-restricted: skipped (restrict_suid was not built)\n'
    else
        restricted=$(mktemp -d /tmp/vmia-restricted.XXXXXX)
        chmod 755 "$restricted"
        mkdir -m 755 "$restricted/home" "$restricted/root" "$restricted/setuid-off" "$restricted/setuid-on"
        cp "$vmia" "$out/cred" "$out/restrict_suid" "$restricted/"
        chown 65534:65534 "$restricted/home" "$restricted/root" "$restricted/setuid-off" "$restricted/setuid-on"
        : >"$restricted/probe"
        # The filter is in place: a set-user-ID chmod is refused.
        expect shadow-cred-restricted-filter 1 "$restricted/restrict_suid" chmod 4755 "$restricted/probe"
        restricted_run() { # OPTION... -- MODE ARGS...: cred as nobody, under the filter
            options=
            while [ "$1" != -- ]; do
                options="$options $1"
                shift
            done
            shift
            # shellcheck disable=SC2086 # options without spaces
            setpriv --reuid=65534 --regid=65534 --clear-groups env VMIA_HOME="$restricted/home" \
                "$restricted/restrict_suid" "$restricted/vmia" run $run_options $options --root / "$restricted/cred" "$@"
        }
        expect shadow-cred-restricted 0 restricted_run -- root "$restricted/root"
        expect_line shadow-cred-restricted stdout PASSED
        expect shadow-cred-restricted-setuid-off 0 restricted_run -- setuid-exec "$restricted/setuid-off" 0
        expect shadow-cred-restricted-setuid-on 0 restricted_run --allow-setuid -- setuid-exec "$restricted/setuid-on" 1
        expect_line shadow-cred-restricted-setuid-on stdout 'ok setuid-exec-no-new-privs'
        expect shadow-cred-restricted-no-host-setid 0 no_host_setid "$restricted"
        rm -rf "$restricted"
    fi
fi
[ "$cred_base" = "$out" ] || rm -rf "$cred_base"

if [ -n "${VMIA_TEST_ROOTFS:-}" ]; then
    rootfs() { $run --root $VMIA_TEST_ROOTFS "$@"; }
    expect "shadow-rootfs-sh" 0 rootfs /bin/sh -c 'cd /etc/../.. && pwd && echo $((6 * 7))'
    expect_line "shadow-rootfs-sh" stdout /
    expect_line "shadow-rootfs-sh" stdout 42
    # A pipeline of busybox under the interpreter engine counts what the host's ls counts.
    expect "shadow-interp-rootfs-ls" 0 timeout 120 $run --debug interp --cpu x86-64-v2 --root $VMIA_TEST_ROOTFS \
        /bin/busybox sh -c 'ls / | wc -l'
    expect_line "shadow-interp-rootfs-ls" stdout "$(ls "$VMIA_TEST_ROOTFS" | wc -l)"
    # busybox's floating point is the x87's (long double): printf and awk under the interpreter.
    expect "shadow-interp-rootfs-x87" 0 timeout 120 $run --debug interp --cpu x86-64-v2 --root $VMIA_TEST_ROOTFS \
        /bin/busybox sh -c "busybox printf '%.3f\\n' 3.14159; busybox awk 'BEGIN{print 1/3, sqrt(2), exp(1), sin(1)}'"
    expect_line "shadow-interp-rootfs-x87" stdout 3.142
    expect_line "shadow-interp-rootfs-x87" stdout "0.333333 1.41421 2.71828 0.841471"
    # An interactive busybox sh with job control, on the terminal the worker runs on and on a
    # pseudo-terminal the guest makes (tty.c, from an overlay over the rootfs): ^C ends its
    # foreground "sleep 100", and the shell prompts again and runs the next command; ^Z stops it.
    # The job says when it runs, in the foreground ("25ready", which the shell's echo of the
    # line does not show).
    if command -v python3 >/dev/null 2>&1; then
        expect "shadow-rootfs-tty-interrupt" 0 \
            python3 "$here/pty_expect.py" 30 'expect:[#$] ' 'send:(echo $((5*5))ready; exec sleep 100)\n' expect:25ready 'send:\x03' 'expect:[#$] ' \
            'send:echo alive$((40+2))\n' expect:alive42 'send:exit\n' -- $run --root $VMIA_TEST_ROOTFS /bin/sh -i
        expect "shadow-rootfs-tty-stop" 0 \
            python3 "$here/pty_expect.py" 30 'expect:[#$] ' 'send:(echo $((5*5))ready; exec sleep 100)\n' expect:25ready 'send:\x1a' expect:Stopped \
            'expect:[#$] ' 'send:kill -9 %1; wait; echo gone$((1+1))\n' expect:gone2 'send:exit\n' sleep:1 \
            'send:exit\n' -- $run --root $VMIA_TEST_ROOTFS /bin/sh -i
    fi
    upper=$out/rootfs-tty-shadow
    rm -rf "$upper"
    mkdir -p "$upper"
    cp "$out/tty" "$upper/tty"
    expect "shadow-rootfs-tty-shell" 0 $run --upper $upper --root $VMIA_TEST_ROOTFS /tty shell /bin/sh
    expect_line "shadow-rootfs-tty-shell" stdout 'ok shell-survives-interrupt'
    expect "shadow-rootfs-ls" 0 rootfs /bin/ls /
    expect_line "shadow-rootfs-ls" stdout etc
    expect "shadow-rootfs-cat" 0 rootfs /bin/cat /etc/os-release
    expect_line "shadow-rootfs-cat" stdout 'ID=.*'
    # A script with a "#!" line, made executable and run with pipes in between.
    expect "shadow-rootfs-script" 0 rootfs /bin/sh -c \
        'printf "#!/bin/sh\nseq 1 \$1 | wc -l\n" > /tmp/count && chmod +x /tmp/count && /tmp/count 5 | tr 5 x && rm /tmp/count'
    expect_line "shadow-rootfs-script" stdout x
    # The shell's trap is a signal handler; a background job ends by the host's default action.
    expect "shadow-rootfs-signals" 0 rootfs /bin/sh -c \
        'trap "echo trapped" USR1; kill -USR1 $$; sleep 5 & kill -TERM $!; wait $!; echo "status $?"'
    expect_line "shadow-rootfs-signals" stdout trapped
    expect_line "shadow-rootfs-signals" stdout 'status 143'
    # busybox's process tools read every process of the instance from /proc: two children of
    # the shell, one stopped, each with its parent and state; then killed by what pidof finds.
    expect "shadow-rootfs-processes" 0 rootfs /bin/sh -c '
        sleep 30 & a=$!; sleep 31 & b=$!
        for pid in $a $b; do
            until [ "$(cat /proc/$pid/comm)" = sleep ]; do sleep 0.1; done
        done
        kill -STOP $b
        both=$(printf "%s\n" $a $b | sort -n | tr "\n" " ")
        for try in 1 2 3 4 5 6 7 8 9 10; do
            ps -o pid,stat | grep -q "^ *$b T" && break
            sleep 0.1
        done
        ps -o pid,ppid,stat,comm,args | awk -v a=$a -v b=$b -v shell=$$ "
            \$1 == a && \$2 == shell { print \"running\", substr(\$3, 1, 1), \$4, \$5, \$6 }
            \$1 == b && \$2 == shell { print \"stopped\", substr(\$3, 1, 1), \$4, \$5, \$6 }"
        test "$(pgrep -P $$ sleep | sort -n | tr "\n" " ")" = "$both" && echo pgrep
        test "$(pgrep -f "^sleep 31$")" = $b && echo pgrep-f
        test "$(pidof sleep | tr " " "\n" | sort -n | tr "\n" " ")" = "$both" && echo pidof
        echo "top $(top -b -n 1 | grep -c " sleep 3[01]$")"
        kill -CONT $b; kill $(pidof sleep); wait
        pidof sleep || echo gone'
    expect_line "shadow-rootfs-processes" stdout 'running S sleep sleep 30'
    expect_line "shadow-rootfs-processes" stdout 'stopped T sleep sleep 31'
    expect_line "shadow-rootfs-processes" stdout pgrep
    expect_line "shadow-rootfs-processes" stdout pgrep-f
    expect_line "shadow-rootfs-processes" stdout pidof
    expect_line "shadow-rootfs-processes" stdout 'top 2'
    expect_line "shadow-rootfs-processes" stdout gone
    # The rootfs under an overlay: the shell and apk change it, a later run sees the changes,
    # and the rootfs itself stays as it was. apk wants root, the default identity.
    upper=$out/rootfs-upper-shadow
    rm -rf "$upper"
    mkdir -p "$upper"
    overlay() {
        $run --upper $upper --root $VMIA_TEST_ROOTFS "$@"
    }
    expect "shadow-overlay-sh" 0 overlay /bin/sh -c \
        'echo x > /etc/issue; rm /bin/ls; ls /bin; echo "ls $?"; busybox ls /bin; cat /etc/issue'
    expect_line "shadow-overlay-sh" stdout 'ls 127'
    expect_line "shadow-overlay-sh" stdout cat
    expect_line "shadow-overlay-sh" stdout x
    expect "shadow-overlay-sh-no-ls" 1 grep -qx ls "$out/shadow-overlay-sh.out"
    expect "shadow-overlay-apk" 0 overlay /bin/sh -c \
        'apk --no-network del libc-utils >/dev/null 2>&1; echo "del $?"; apk info 2>/dev/null | grep -c libc-utils
         mv /etc/apk /etc/apk2 && cat /etc/apk2/world'
    expect_line "shadow-overlay-apk" stdout 'del 0'
    expect_line "shadow-overlay-apk" stdout 0
    expect_line "shadow-overlay-apk" stdout alpine-baselayout
    expect "shadow-overlay-again" 0 overlay /bin/sh -c 'cat /etc/issue; test -e /etc/apk || echo moved'
    expect_line "shadow-overlay-again" stdout x
    expect_line "shadow-overlay-again" stdout moved
    expect "shadow-overlay-lower" 0 sh -c 'test -f "$1/etc/apk/world" && test -L "$1/bin/ls" && ! grep -qx x "$1/etc/issue"' \
        sh "$VMIA_TEST_ROOTFS"
    # The network identity's files stay mounted over the overlay, read-only.
    expect "shadow-overlay-identity" 0 overlay /bin/sh -c 'cat /etc/hostname; echo x > /etc/hostname || echo refused'
    expect_line "shadow-overlay-identity" stdout vmia
    expect_line "shadow-overlay-identity" stdout refused
    # The mount table is core's, the same on every host (core/fs/mount_plan.h): a host directory
    # root keeps its own /tmp (in the upper layer here; read-only on a read-only root), and the
    # kernel's file systems are there whatever the root.
    expect "shadow-mount-table" 0 overlay /bin/sh -c '
        echo t > /tmp/mount-table && echo tmp-written
        test -c /dev/ptmx && test -d /dev/pts && echo pts
        test -d /sys/kernel/tracing && echo tracing
        test -d /dev/shm && test -r /proc/self/status && echo kernel'
    expect_line "shadow-mount-table" stdout tmp-written
    expect_line "shadow-mount-table" stdout pts
    expect_line "shadow-mount-table" stdout tracing
    expect_line "shadow-mount-table" stdout kernel
    expect "shadow-mount-table-upper" 0 test -f "$upper/tmp/mount-table"
    expect "shadow-mount-table-ro" 0 $run --root $VMIA_TEST_ROOTFS:ro /bin/sh -c \
        'echo t > /tmp/mount-table 2>/dev/null || echo tmp-read-only'
    expect_line "shadow-mount-table-ro" stdout tmp-read-only
    # Users (refactor/15-credentials.md): root adds one, su becomes it, and it meets the
    # permission bits; the owners stay in the upper layer for the next run.
    expect "shadow-overlay-users" 0 overlay /bin/sh -c '
        adduser -D -s /bin/sh alice && id alice
        echo secret > /root/secret && chmod 600 /root/secret
        su alice -c "id; cat /root/secret || echo cat refused; touch /etc/x || echo touch refused
                     touch /home/alice/mine && ls -ln /home/alice/mine"
        setpriv --nnp su alice -c "setpriv -d" | grep no_new_privs'
    expect_line "shadow-overlay-users" stdout 'uid=1000(alice) gid=1000(alice) groups=1000(alice)'
    expect_line "shadow-overlay-users" stdout 'cat refused'
    expect_line "shadow-overlay-users" stdout 'touch refused'
    expect_line "shadow-overlay-users" stdout '-rw-r--r-- *1 1000 *1000 .* /home/alice/mine'
    expect_line "shadow-overlay-users" stdout 'no_new_privs: 1'
    expect "shadow-overlay-users-again" 0 overlay /bin/sh -c 'stat -c "%U %G %a" /root/secret /home/alice/mine'
    expect_line "shadow-overlay-users-again" stdout 'root root 600'
    expect_line "shadow-overlay-users-again" stdout 'alice alice 644'
    # The rootfs as a pack (--root FILE, runtime/core/fs/root.h): what the guest changes stays in
    # memory, :ro is the pack alone, --upper keeps the changes; the pack's programs map its
    # libraries (a copy of their bytes).
    pack=$out/rootfs-shadow.pack
    pack_upper=$out/rootfs-pack-upper-shadow
    rm -rf "$pack" "$pack_upper"
    mkdir -p "$pack_upper"
    if command -v python3 >/dev/null 2>&1 &&
        python3 -c 'import os, sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); import pack_rootfs
root = Path(sys.argv[2]); pack_rootfs.pack_rootfs(root, Path(sys.argv[3]), sorted(os.listdir(root)))' \
            "$runtime/tools" "$VMIA_TEST_ROOTFS" "$pack"; then
        expect "shadow-pack" 0 $run --root "$pack" /bin/sh -c \
            'echo x > /etc/issue; cat /etc/issue; echo t > /tmp/t; cat /tmp/t; apk --version'
        expect_line "shadow-pack" stdout x
        expect_line "shadow-pack" stdout t
        expect_line "shadow-pack" stdout 'apk-tools .*'
        expect "shadow-pack-ro" 0 $run --root "$pack:ro" /bin/sh -c 'echo x > /etc/issue || echo refused'
        expect_line "shadow-pack-ro" stdout refused
        expect "shadow-pack-upper" 0 $run --root "$pack:ro" --upper "$pack_upper" /bin/sh -c 'echo kept > /etc/kept'
        expect "shadow-pack-upper-again" 0 $run --root "$pack" --upper "$pack_upper" /bin/cat /etc/kept
        expect_line "shadow-pack-upper-again" stdout kept
        expect "shadow-pack-immutable" 125 $run --root "$pack:immutable" /bin/true
    fi
    # The empty root (the image scratch): a tmpfs, with host directories mounted in it.
    expect "shadow-scratch" 0 $run -v "$VMIA_TEST_ROOTFS/lib:/lib:ro" -v "$VMIA_TEST_ROOTFS/bin:/bin:ro" scratch \
        /bin/busybox sh -c 'mkdir /new && echo z > /new/f && cat /new/f; ls /'
    expect_line "shadow-scratch" stdout z
    expect_line "shadow-scratch" stdout new
    # The guest's network identity, as busybox's tools read it from netlink, ioctls and files.
    expect "shadow-rootfs-network" 0 rootfs /bin/sh -c 'hostname; hostname -i; ip addr; ip route; ifconfig eth0'
    expect_line "shadow-rootfs-network" stdout vmia
    expect_line "shadow-rootfs-network" stdout 10.0.2.15
    expect_line "shadow-rootfs-network" stdout '    inet 127.0.0.1/8 scope host lo'
    expect_line "shadow-rootfs-network" stdout '    inet 10.0.2.15/24 brd 10.0.2.255 scope global eth0'
    expect_line "shadow-rootfs-network" stdout '    link/ether 02:00:00:00:00:01 brd ff:ff:ff:ff:ff:ff'
    expect_line "shadow-rootfs-network" stdout 'default via 10.0.2.2 dev eth0 *'
    expect_line "shadow-rootfs-network" stdout ' *inet addr:10.0.2.15  Bcast:10.0.2.255  Mask:255.255.255.0'
fi

# vmia shell, the default environment (runtime/refactor/31-cli.md, section 2.1), in a state
# directory of its own whose image is the test rootfs: no network. A command without a slash is
# found in the guest's PATH; the guest starts in home (/root); home and what it changes elsewhere
# (here under /usr) outlive the instance, and the image stays as it was.
if [ -n "${VMIA_TEST_ROOTFS:-}" ]; then
    shell_home=$out/shell-home
    rm -rf "$shell_home"
    mkdir -p "$shell_home/images/default"
    ln -s "$VMIA_TEST_ROOTFS" "$shell_home/images/default/rootfs"
    shell="env VMIA_HOME=$shell_home $(echo "$run" | sed 's/ run / shell /')"
    expect shell-command 0 $shell -- sh -c \
        'pwd; echo "$HOME"; echo memo > note; mkdir -p /usr/local/share/vmia-test; echo kept > /usr/local/share/vmia-test/file'
    expect_line shell-command stdout /root
    expect shell-persist 0 $shell -- cat /root/note /usr/local/share/vmia-test/file
    expect_line shell-persist stdout memo
    expect_line shell-persist stdout kept
    expect shell-layers 0 sh -c 'test -f "$1/home/note" && test -f "$1/packages/usr/local/share/vmia-test/file" &&
        ! test -e "$2/usr/local/share/vmia-test"' sh "$shell_home" "$VMIA_TEST_ROOTFS"
    # Without a command: a login shell (Alpine's /etc/profile sets PS1) reading standard input.
    expect shell-login 3 sh -c 'printf "%s\n" "echo \"[\$PS1]\"; pwd; exit 3" | "$@"' sh $shell
    expect_line shell-login stdout '\[\\h:\\w\\$ \]'
    expect_line shell-login stdout /root
    expect shell-not-found 125 $shell -- vmia-no-such-program
    expect shell-root-refused 2 $shell --root / -- true
    # vmia import: the image from an archive the caller has, once.
    import_home=$out/shell-import
    rm -rf "$import_home"
    expect shell-import-archive 0 tar -C "$VMIA_TEST_ROOTFS" -cf "$out/shell-rootfs.tar" .
    expect shell-import 0 env VMIA_HOME="$import_home" "$vmia" import "$out/shell-rootfs.tar"
    expect shell-import-run 0 env VMIA_HOME="$import_home" "$vmia" shell -- cat /etc/alpine-release
    expect_line shell-import-run stdout '[0-9][0-9.]*'
    expect shell-import-again 125 env VMIA_HOME="$import_home" "$vmia" import "$out/shell-rootfs.tar"
    # The same root compressed with gzip and with zstd, read by vmia itself (core/util/archive.h):
    # Alpine's commands are symbolic links to busybox, and they run.
    for compression in gzip zstd; do
        command -v "$compression" >/dev/null 2>&1 || continue
        home=$out/shell-import-$compression
        rm -rf "$home"
        expect "shell-import-$compression-archive" 0 sh -c "$compression -c '$out/shell-rootfs.tar' >'$out/shell-rootfs.tar.$compression'"
        expect "shell-import-$compression" 0 env VMIA_HOME="$home" "$vmia" import "$out/shell-rootfs.tar.$compression"
        expect "shell-import-$compression-run" 0 env VMIA_HOME="$home" "$vmia" shell -- ls -d /bin/ls
        expect_line "shell-import-$compression-run" stdout /bin/ls
    done
    # An archive whose symbolic link leads out of the image, and a file written through it: vmia
    # never follows a link while it writes, so nothing reaches the outside and no image is left.
    if command -v python3 >/dev/null 2>&1; then
        outside=$out/shell-import-outside
        rm -rf "$outside" "$out/shell-import-evil-home"
        mkdir -p "$outside"
        python3 -c 'import io, sys, tarfile
with tarfile.open(sys.argv[1], "w") as tar:
    link = tarfile.TarInfo("evil"); link.type = tarfile.SYMTYPE; link.linkname = sys.argv[2]; tar.addfile(link)
    data = b"written outside\n"; file = tarfile.TarInfo("evil/pwn"); file.size = len(data); tar.addfile(file, io.BytesIO(data))
' "$out/shell-import-evil.tar" "$outside"
        expect shell-import-evil 125 env VMIA_HOME="$out/shell-import-evil-home" "$vmia" import "$out/shell-import-evil.tar"
        expect shell-import-evil-outside 1 test -e "$outside/pwn"
        expect shell-import-evil-nothing-left 1 test -e "$out/shell-import-evil-home/images/default/rootfs"
        # Owners (refactor/15-credentials.md, section 4): an image keeps the archive's owner, group
        # and set-ID bits in the owner records, the last entry of a directory named twice holds, and
        # every guest user can enter the shell's `/` (the upper layer's root).
        owners_home=$out/shell-import-owners
        rm -rf "$owners_home"
        owners_archive() { # the root's archive with three entries of other owners added
            cp "$out/shell-rootfs.tar" "$out/shell-import-owners.tar" && python3 -c 'import io, sys, tarfile
with tarfile.open(sys.argv[1], "a") as tar:
    def add(name, kind, mode, uid, gid, data=b""):
        entry = tarfile.TarInfo(name); entry.type = kind; entry.mode = mode; entry.uid = uid; entry.gid = gid
        entry.size = len(data); tar.addfile(entry, io.BytesIO(data) if data else None)
    add("./srv", tarfile.DIRTYPE, 0o2750, 1234, 42)
    add("./srv/data", tarfile.REGTYPE, 0o640, 1234, 42, b"data\n")
    add("./usr/local/bin/setuid", tarfile.REGTYPE, 0o4755, 0, 0, b"x")
' "$out/shell-import-owners.tar"
        }
        expect shell-import-owners-archive 0 owners_archive
        expect shell-import-owners 0 env VMIA_HOME="$owners_home" "$vmia" import "$out/shell-import-owners.tar"
        expect shell-import-owners-run 0 env VMIA_HOME="$owners_home" "$vmia" shell -- sh -c '
            stat -c "%n %u %g %a" /srv /srv/data /usr/local/bin/setuid
            su -s /bin/sh nobody -c "ls / >/dev/null && echo root listed; cat /srv/data || echo data refused"'
        expect_line shell-import-owners-run stdout '/srv 1234 42 2750'
        expect_line shell-import-owners-run stdout '/srv/data 1234 42 640'
        expect_line shell-import-owners-run stdout '/usr/local/bin/setuid 0 0 4755'
        expect_line shell-import-owners-run stdout 'root listed'
        expect_line shell-import-owners-run stdout 'data refused'
    fi
fi

# The instance broker (refactor/13-broker.md): a member imports a sibling's descriptor; another
# instance's member cannot, and dies with its broker; the members still running when the first
# process ends end with the instance.
expect broker 0 "$out/broker"
expect_line broker stdout PASSED
expect broker-instance-ended 0 sh -c 'pids=$(sed -n "s/^lingering //p" "$1"); test "$(echo $pids | wc -w)" -eq 2 || exit 2
    for pid in $pids; do for try in 1 2 3 4 5 6 7 8 9 10; do kill -0 "$pid" 2>/dev/null || continue 2; sleep 0.1; done; exit 1; done' \
    sh "$out/broker.out"

# The guest's network (refactor/10-network.md). Its loopback is the instance's own: two processes
# talk over 127.0.0.1 as on Linux, which the host checks first.
expect net-loopback-host 0 "$out/loopback_host" all
expect net-loopback 0 $run --root / "$out/loopback" all
expect_line net-loopback stdout 'tcp accepted 127.0.0.1:32768 from 127.0.0.1:32769'
expect_line net-loopback stdout 'udp done'
expect_line net-loopback stdout 'tcp6 done'
expect net-inet-local-host 0 "$out/inet_local_host" all native
expect net-inet-local 0 $run --root / "$out/inet_local" all
expect_line net-inet-local stdout 'tcp done'
# Two instances each have port 8080 of their own 127.0.0.1, at the same time.
expect net-two-instances 0 sh -c '"$@" & first=$!; "$@" || exit 1; wait $first' \
    sh $run --root / "$out/loopback" hold 8080
expect_line net-two-instances stdout 'held 8080'
# A host process reaches a guest's listener only at a port it publishes, from the gateway's address.
serve_and_connect() { # guest-port host-port [publish [mode]]
    rm -f "$out/net-serve.log"
    $run ${3:+-p $3} --root / "$out/loopback" "${4:-serve}" "$1" >"$out/net-serve.log" 2>&1 &
    server=$!
    tries=0
    until grep -q listening "$out/net-serve.log" 2>/dev/null || [ "$tries" -ge 50 ]; do
        sleep 0.1
        tries=$((tries + 1))
    done
    "$out/loopback_host" connect "$2"
    # serve-both ends by itself once both connections are served and its child, the instance's
    # own client, has reported: killing it as soon as the host's client is done can cut the
    # child's line off. The other modes serve for ever.
    if [ "${4:-serve}" = serve-both ]; then
        tries=0
        while kill -0 "$server" 2>/dev/null && [ "$tries" -lt 100 ]; do
            sleep 0.1
            tries=$((tries + 1))
        done
    fi
    kill "$server" 2>/dev/null || true
    wait "$server" 2>/dev/null || true
    cat "$out/net-serve.log"
}
# Host ports are picked free at run time: other runs of these tests may be using the host's ports.
host_port=$(limited loopback-free-port "$out/loopback_host" free-port)
expect net-unpublished 0 serve_and_connect "$host_port" "$host_port"
expect_line net-unpublished stdout 'connect: refused'
host_port=$(limited loopback-free-port "$out/loopback_host" free-port)
expect net-published 0 serve_and_connect 8082 "$host_port" "$host_port:8082"
expect_line net-published stdout 'connect: served'
expect_line net-published stdout 'served 10\.0\.2\.2:[0-9]*'
# The published port's listener takes the host's connection and the instance's own alike.
host_port=$(limited loopback-free-port "$out/loopback_host" free-port)
expect net-published-both 0 serve_and_connect 8083 "$host_port" "$host_port:8083" serve-both
expect_line net-published-both stdout 'connect: served'
expect_line net-published-both stdout 'served 10\.0\.2\.2:[0-9]*'
expect_line net-published-both stdout 'served 127\.0\.0\.1:[0-9]*'
expect_line net-published-both stdout 'instance connect: served'
expect net-bad-publish 125 $run -p 8082 --root / "$out/loopback" all
# The guest's network identity, the same through each of the kernel's ways of telling it.
expect net-identity 0 $run --root / "$out/loopback" identity
expect_line net-identity stdout 'hostname vmia nodename vmia'
expect_line net-identity stdout 'if lo index 1 up loopback addr 127.0.0.1 mask 255.0.0.0 mtu 65536 mac 00:00:00:00:00:00'
expect_line net-identity stdout 'if eth0 index 2 up addr 10.0.2.15 mask 255.255.255.0 mtu 1500 mac 02:00:00:00:00:01'
expect_line net-identity stdout 'nameindex 2 eth0'
expect_line net-identity stdout 'bound 10.0.2.15:0'
expect_line net-identity stdout 'outbound from 10.0.2.15'
expect_line net-identity stdout 'tun ENODEV'
expect_line net-identity stdout '/etc/hostname| vmia'
expect_line net-identity stdout '/etc/resolv.conf| nameserver 8.8.8.8'
expect_line net-identity stdout '/proc/net/route| eth0	00000000	0202000A	0003.*'
expect_line net-identity stdout '/sys/class/net/eth0/address| 02:00:00:00:00:01'
expect_line net-identity stdout '/proc/net/tcp| *0: 0100007F:1092 00000000:0000 0A .*'

# The instruction policy: emulated instructions see what the policy says, forbidden ones raise
# SIGILL. RDRAND is only ever emulated here, so the host CPU need not have it.
emulate='rdtsc=emulate,rdtscp=emulate,rdrand=emulate,cpuid-clear=1:0:ecx:0xffffffff'
test_name=shadow-policy-emulate
expect "$test_name" 0 $run --insn-policy $emulate --root / "$out/smoke" insn
expect_line "$test_name" stdout 'cpuid-1-ecx 0'
expect_line "$test_name" stdout 'tsc advances'
expect_line "$test_name" stdout 'rdrand ready'
expect "shadow-policy-forbid" 132 sh -c '"$@"; exit $?' \
    sh $run --insn-policy rdtsc=forbid --root / "$out/smoke" insn
# A CPU baseline (abi/cpu_model.h): CPUID 1 ECX has exactly x86-64-v2's bits, whatever the host.
test_name=shadow-cpu-baseline
# RDTSCP and RDRAND are not x86-64-v2's: they run only emulated.
expect "$test_name" 0 $run --cpu x86-64-v2 --insn-policy rdrand=emulate,rdtscp=emulate --root / "$out/smoke" insn
expect_line "$test_name" stdout 'cpuid-1-ecx 0x982201'
expect "shadow-cpu-baseline-rdtscp" 132 sh -c '"$@"; exit $?' \
    sh $run --cpu x86-64-v2 --root / "$out/smoke" insn

# The instruction set (arch/x86_64/insn_isa.h): a named baseline is the guest's, whatever the host
# has. What it lacks raises SIGILL at the instruction, with the registers before it; LZCNT is BSR
# on a CPU without it. The x86-64-v3 cases need a host that has x86-64-v3.
host_v3=0
limited shadow-cpu-probe-v3 $run --cpu x86-64-v3 --root / "$out/smoke" exit 0 >/dev/null 2>&1 && host_v3=1
for program in smoke smoke_dynamic; do
    test_name=shadow-isa-v2-$program
    expect "$test_name" 0 $run --cpu x86-64-v2 --root / "$out/$program" isa
    for name in avx2 bmi2 movbe avx512 avx512-fp16; do expect_line "$test_name" stdout "isa $name sigill"; done
    expect_line "$test_name" stdout 'isa lzcnt 7'
    expect_line "$test_name" stdout 'isa skip red zone 16'
    [ "$host_v3" = 1 ] || continue
    test_name=shadow-isa-v3-$program
    expect "$test_name" 0 $run --cpu x86-64-v3 --root / "$out/$program" isa
    for name in avx2 bmi2 movbe; do expect_line "$test_name" stdout "isa $name ran"; done
    for name in avx512 avx512-fp16; do expect_line "$test_name" stdout "isa $name sigill"; done
    expect_line "$test_name" stdout 'isa lzcnt 56'
    expect_line "$test_name" stdout 'isa skip ran'
done
# A program built for x86-64-v3 dies of SIGILL on a v2 guest; the host's C library picks its
# functions by CPUID (ifunc), so an ordinary program runs every check there.
expect "shadow-march-v3-on-v2" 132 sh -c '"$@"; exit $?' \
    sh $run --cpu x86-64-v2 --root / "$out/march_v3"
expect "shadow-dynamic-on-v2" 0 $run --cpu x86-64-v2 -e SMOKE_ENV=yes --root / "$out/smoke_dynamic"
if [ "$host_v3" = 1 ]; then
    for cpu in x86-64-v3 host; do
        expect "shadow-march-v3-on-$cpu" 0 $run --cpu $cpu --root / "$out/march_v3"
        expect_line "shadow-march-v3-on-$cpu" stdout 'sum 45796237312'
    done
fi

# The guest's vector registers across system calls the kernel answers without saving them
# (runtime/core/syscall_fast.h) and the others, with signals arriving at both, on each CPU baseline
# the host has.
expect vectors-host 0 "$out/smoke" vectors
expect shadow-vectors 0 $run --root / "$out/smoke" vectors
expect shadow-vectors-dynamic 0 $run --root / "$out/smoke_dynamic" vectors
expect shadow-vectors-v2 0 $run --cpu x86-64-v2 --root / "$out/smoke" vectors
expect_line shadow-vectors-v2 stdout 'vectors xmm 0'
if [ "$host_v3" = 1 ]; then
    expect shadow-vectors-v3 0 $run --cpu x86-64-v3 --root / "$out/smoke" vectors
    expect_line shadow-vectors-v3 stdout 'vectors ymm 0'
fi

# The signal frame follows the guest's CPU (abi/signal_layout.h): its fpstate holds the components
# the guest's XCR0 has, where its CPUID puts them, and AT_MINSIGSTKSZ is Linux's for that CPU. The
# program checks the frame against CPUID itself; the lines are the baselines' sizes. A 2048-byte
# sigaltstack holds a v3 frame but not a v4 one (SIGSEGV, as on Linux). The host baseline gives
# what the host kernel gives.
expect xstate-host 0 "$out/smoke" xstate
host_v4=0
limited shadow-cpu-probe-v4 $run --cpu x86-64-v4 --root / "$out/smoke" exit 0 >/dev/null 2>&1 && host_v4=1
test_name=shadow-xstate-v2
expect "$test_name" 0 $run --cpu x86-64-v2 --root / "$out/smoke" xstate
expect_line "$test_name" stdout 'xstate minsigstksz 1440'
expect_line "$test_name" stdout 'xstate fxsave 512'
expect_line "$test_name" stdout 'xstate restored xmm'
expect_line "$test_name" stdout 'xstate altstack 2048 ran'
if [ "$host_v3" = 1 ]; then
    test_name=shadow-xstate-v3
    expect "$test_name" 0 $run --cpu x86-64-v3 --root / "$out/smoke" xstate
    expect_line "$test_name" stdout 'xstate minsigstksz 1776'
    expect_line "$test_name" stdout 'xstate xfeatures 0x7 size 832'
    expect_line "$test_name" stdout 'xstate restored ymm'
    expect_line "$test_name" stdout 'xstate altstack 2048 ran'
fi
if [ "$host_v4" = 1 ]; then
    test_name=shadow-xstate-v4
    expect "$test_name" 0 $run --cpu x86-64-v4 --root / "$out/smoke" xstate
    expect_line "$test_name" stdout 'xstate minsigstksz 3632'
    expect_line "$test_name" stdout 'xstate xfeatures 0xe7 size 2688'
    expect_line "$test_name" stdout 'xstate restored ymm'
    expect_line "$test_name" stdout 'xstate altstack 2048 sigsegv'
fi
test_name=shadow-xstate-host
expect "$test_name" 0 $run --cpu host --root / "$out/smoke" xstate
# The host kernel's answer, from this run's own native run: a test reads only what its part wrote.
if ! selected "$test_name"; then
    :
elif limited "$test_name-native" "$out/smoke" xstate >"$out/$test_name.expected" 2>&1 && cmp -s "$out/$test_name.expected" "$out/$test_name.out"; then
    passed=$((passed + 1))
else
    printf '%s: FAILED (not what the host kernel gives)\n' "$test_name"
    diff "$out/$test_name.expected" "$out/$test_name.out" | sed 's/^/    /'
    failed="$failed $test_name-output"
fi

# One engine runs every guest: there is nothing to choose.
expect default-engine 0 $run --insn-policy $emulate --root / "$out/smoke" insn
expect_line default-engine stdout 'cpuid-1-ecx 0'
expect bad-policy 125 $run --insn-policy rdtsc=sometimes --root / "$out/smoke" insn
expect bad-cpu 125 $run --cpu armv8 --root / "$out/smoke" insn
# A --debug switch vmia does not know, one without the value it takes, or with a value it does not
# take (core/util/debug_options.h: the switch's format; a PORT is a number from 1 to 65535), is a
# command line vmia does not understand: 2, not the instance's failure (refactor/31-cli.md, section 3).
expect debug-unknown 2 $run --debug no-such-switch --root / "$out/smoke"
expect_line debug-unknown stderr 'vmia: --debug no-such-switch: no such switch, or its value is missing, not wanted or not one it takes (--debug help lists them)'
expect debug-missing-value 2 $run --debug gdb --root / "$out/smoke"
expect debug-not-a-port 2 $run --debug gdb=abc --root / "$out/smoke"
expect_line debug-not-a-port stderr 'vmia: --debug gdb=abc: no such switch, or its value is missing, not wanted or not one it takes (--debug help lists them)'
expect debug-port-too-large 2 $run --debug gdb=99999999 --root / "$out/smoke"
expect debug-not-bytes 2 $run --debug translation-cache-limit=abc --root / "$out/smoke"
# Formats with brackets and alternatives are checked as the others are (window, shadow-banks); what
# a format cannot say, a range, is the reader's, after the worker starts: 125, as -p's and --user's.
expect debug-window-not-its-format 2 $run --debug window=bogus --root / "$out/smoke"
expect debug-window-number-not-its-format 2 $run --debug window=linear:abc --root / "$out/smoke"
expect debug-window-out-of-range 125 $run --debug window=linear:3 --root / "$out/smoke"
expect_line debug-window-out-of-range stderr 'vmia: --debug window: expected linear, linear:GIB (a multiple of 4), chunked, chunked:ARENA_GIB or chunked:ARENA_GIB:SHIFT (21 to 40)'
expect debug-banks-not-its-format 2 $run --debug shadow-banks=abc --root / "$out/smoke"
expect debug-banks-out-of-range 125 $run --debug shadow-banks=1 --root / "$out/smoke"
expect_line debug-banks-out-of-range stderr 'vmia: cannot start the shadow engine: --debug shadow-banks: COUNT is from 2 to 256, and BYTES from 16528 to 64 MiB'
expect debug-banks-in-range 0 $run --debug shadow-banks=2:16528 -e SMOKE_ENV=yes --root / "$out/smoke"

# Guest sockets through the instance's egress handler (runtime/core/net/egress.h), with a SOCKS5
# server (tests/net/run.sh).
if command -v python3 >/dev/null 2>&1; then
    expect net 0 env ZIG="$zig" sh "$here/../net/run.sh" linux "$vmia" "$out/net"
    # The same with every guest process in one host process, whose broker, a thread of it, makes
    # the proxied connections (refactor/13-broker.md, section 13), and where an internet socket
    # that fork, exec or SCM_RIGHTS shares stays one open file description of that host process
    # (refactor/22-single-process.md, 15.6).
    expect net-window 0 env ZIG="$zig" NET_RUN_OPTIONS="--debug window=chunked" sh "$here/../net/run.sh" linux "$vmia" "$out/net-window"
else
    printf 'net: skipped (no python3 for the SOCKS5 server)\n'
fi

# Snapshots (runtime/refactor/11-snapshot.md): a guest that has a name is snapshotted by
# `vmia snapshot NAME FILE`, killed, and restored in a new worker, where it goes on. Each runs on a named CPU baseline, which
# a snapshot needs.
# Waits up to 10 seconds for a line matching PATTERN in FILE.
wait_line() { # file pattern
    tries=0
    until grep -q -- "$2" "$1" 2>/dev/null; do
        tries=$((tries + 1))
        [ "$tries" -le 200 ] || return 1
        sleep 0.05
    done
}
# Runs a guest named NAME (run options and program follow) until it prints READY, asks for a
# snapshot in $out/NAME.snap with $snapshot_options, and kills the guest once the answer came: the
# snapshot whole, or why none was taken (NAME-snapshot.err).
snapshot_options=
snapshot_run() { # name ready [option...] program [argument...]
    selected "$1" || return 0
    name=$1 ready=$2
    shift 2
    for kind in .snap -run.out -run.err -snapshot.out -snapshot.err; do
        : >"$out/$name$kind"
    done
    unlink "$out/$name.snap"
    $run --name "$name" "$@" >"$out/$name-run.out" 2>"$out/$name-run.err" </dev/null &
    guest=$!
    # shellcheck disable=SC2086 # options without spaces
    wait_line "$out/$name-run.out" "$ready" &&
        timeout 30 "$vmia" snapshot $snapshot_options "$name" "$out/$name.snap" \
            >"$out/$name-snapshot.out" 2>"$out/$name-snapshot.err" </dev/null || :
    kill -9 "$guest" 2>/dev/null || :
    wait "$guest" 2>/dev/null || :
}
for program in snapshot snapshot_dynamic; do
    # A counting loop goes on from where it was, and its monotonic clock never goes back.
    test_name=shadow-$program-counter
    snapshot_run "$test_name" 'count 10' --cpu x86-64-v2 --root / "$out/$program" counter 60
    expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
    expect_line "$test_name" stdout 'count 59'
    expect_line "$test_name" stdout 'gs kept'
    expect_line "$test_name" stdout done
    if selected "$test_name" && grep -qx 'count 0' "$out/$test_name.out"; then
        printf '%s: FAILED (the restored process started over)\n' "$test_name"
        failed="$failed $test_name-continued"
    fi
done
# A snapshot whose restores map its file (--mappable): twice from one file, which stays as it was; and
# one of an instance started so, whose memory is still in that file.
test_name=shadow-snapshot-mappable
snapshot_options=--mappable
snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot_memory"
if selected "$test_name"; then
    cp "$out/$test_name.snap" "$out/$test_name-before.snap"
    for again in 1 2; do
        expect "$test_name" 0 timeout 30 $restore --root / "$out/$test_name.snap"
        expect_line "$test_name" stdout done
        if grep FAILED "$out/$test_name.out"; then failed="$failed $test_name-memory-$again"; fi
    done
    cmp "$out/$test_name.snap" "$out/$test_name-before.snap" || failed="$failed $test_name-file"
fi
# The instances of one snapshot file share the translations the first of them kept, and what a
# program finds in its memory is the same with them.
test_name=shadow-snapshot-mappable-cache
snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot_memory"
if selected "$test_name"; then
    rm -rf "$out/snapshot-cache-home"
    sleep 1 # a file written this moment is not one to know code by (core/task/image.h)
    cached_restore="$vmia restore"
    [ "$sharing" = 1 ] || cached_restore="$cached_restore --debug shadow-no-share"
    for again in 1 2 3; do
        expect "$test_name" 0 timeout 30 env VMIA_HOME="$out/snapshot-cache-home" $cached_restore \
            --debug shadow-trace --root / "$out/$test_name.snap"
        expect_line "$test_name" stdout done
        if grep FAILED "$out/$test_name.out"; then failed="$failed $test_name-memory-$again"; fi
    done
    [ "$sharing" = 0 ] ||
        share_check "$test_name" "a later restore took the first one's translations" \
            '[ "$(cache_taken shadow-snapshot-mappable-cache)" -ge 50 ]'
fi
test_name=shadow-snapshot-mappable-again
snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot_memory" twice
if selected "$test_name"; then
    $restore --name "$test_name" --root / "$out/$test_name.snap" >"$out/$test_name-second.out" 2>&1 </dev/null &
    guest=$!
    for options in --mappable ''; do
        # shellcheck disable=SC2086 # options without spaces
        wait_line "$out/$test_name-second.out" again &&
            expect "$test_name" 0 timeout 30 "$vmia" snapshot $options "$test_name" "$out/$test_name-second.snap"
        expect "$test_name" 0 timeout 30 $restore --root / "$out/$test_name-second.snap"
        expect_line "$test_name" stdout done
        if grep FAILED "$out/$test_name.out"; then failed="$failed $test_name-memory"; fi
    done
    kill -9 "$guest" 2>/dev/null || :
    wait "$guest" 2>/dev/null || :
fi
snapshot_options=
# The same, kicked between its attach to the engine and the restore of its registers, as a busy host
# now and then delivers the SIGWINCH a restored terminal sends (vmia restore of the browser page's
# Save, check H): it once ended the worker with SIGSEGV before the guest ran.
test_name=shadow-snapshot-counter-attach-kick
expect "$test_name" 0 $restore --debug attach-kick --root / "$out/shadow-snapshot-counter.snap"
expect_line "$test_name" stdout 'count 59'
expect_line "$test_name" stdout done
# One instance has one monotonic clock, which the restore sets (core/task/clock.h): a process that
# joins the restored instance by itself (`vmia exec`, which a worker of the zygote's runs) and a
# program the restored process starts with posix_spawn (also a worker of the zygote's, forked before
# the restore) read it, not the host's. A second between the snapshot and the restore puts the two
# that far apart; each process compares a time the other wrote with its own clock read after.
test_name=shadow-snapshot-peer-clock
rm -f "$out/$test_name.time" "$out/$test_name.time.spawn" # a run before in the same directory left them
snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot" peer-clock "$out/$test_name.time"
peer_clock() {
    rm -f "$out/$test_name.time" "$out/$test_name.time.spawn"
    sleep 1
    $restore --name "$test_name" --root / "$out/$test_name.snap" &
    restored=$!
    tries=0
    until "$vmia" exec "$test_name" "$out/snapshot" clock-now "$out/$test_name.time" 2>/dev/null; do
        tries=$((tries + 1))
        [ "$tries" -le 200 ] || break
        sleep 0.05
    done
    wait "$restored"
}
expect "$test_name" 0 peer_clock
expect_line "$test_name" stdout 'peer clock kept'
expect_line "$test_name" stdout 'spawned clock kept'
# Under a root of its own the worker is confined (refactor/45-sandbox.md: Landlock where the kernel
# has it, which `--root /` turns off): a restore reads the snapshot it names all the same, a lazy
# one pages it in, and the worker's seccomp filter lets the kernel go on with a sleep a stop
# interrupted (restart_syscall: ^Z then fg).
confined=$out/confined-root
mkdir -p "$confined"
cp "$out/snapshot" "$confined/counter"
test_name=shadow-snapshot-confined
snapshot_run "$test_name" 'count 10' --cpu x86-64-v2 --root "$confined" /counter counter 60
expect "$test_name" 0 $restore --root "$confined" "$out/$test_name.snap"
expect_line "$test_name" stdout 'count 59'
expect_line "$test_name" stdout done
# The guest machine of a program in a root, and of a snapshot, as macOS's AArch64 vmia reads them
# to hand an x86-64 guest to its x86-64 vmia (refactor/06-hosts.md section 6.4.7): x86-64 here.
# It reads the snapshot of shadow-snapshot-confined: in that family's shard.
shard_group snapshot
test_name=shadow-program-machine
if selected "$test_name"; then
    if command -v python3 >/dev/null 2>&1; then
        python3 "$runtime/tools/pack_rootfs.py" "$confined" "$out/machine.pack" >/dev/null
        expect "$test_name" 0 "$out/program_machine" "$confined" /counter "$out/shadow-snapshot-confined.snap" \
            "$out/machine.pack"
    else
        expect "$test_name" 0 "$out/program_machine" "$confined" /counter "$out/shadow-snapshot-confined.snap"
    fi
fi
shard_group
test_name=shadow-snapshot-confined-lazy
expect "$test_name" 0 $restore --lazy --root "$confined" "$out/shadow-snapshot-confined.snap"
expect_line "$test_name" stdout 'count 59'
expect_line "$test_name" stdout done
# A pinned handoff pages in the local cut on demand, without a background fetcher.
test_name=shadow-snapshot-lazy-readers
if selected "$test_name"; then
    if command -v python3 >/dev/null 2>&1; then
        python3 "$runtime/tools/pack_rootfs.py" "$confined" "$out/readers.pack"
        snapshot_options=--exit
        snapshot_run "$test_name" ready --handoff --cpu x86-64-v2 --root "$out/readers.pack" /counter lazy-readers
        snapshot_options=
        expect "$test_name" 0 timeout 15 $restore --handoff --lazy --debug shadow-faults --root "$out/readers.pack" "$out/$test_name.snap"
        expect_line "$test_name" stdout 'readers done'
        expect_line "$test_name" stderr 'vmia-x86-shadow: guest fault tid=.* signal=11 .* lazy=1 .*ready=1 .*'
    else
        echo "$test_name: skipped (python3 is needed to pack the guest)"
    fi
fi
# A directory read part way when the snapshot is taken reads on from there after the restore: each
# name once (refactor/11-snapshot.md, "FILE 记录"). An overlay's merged directory (a pack's here) is
# at a name's cookie, which the FILE record's version 1 says. Checked on the host kernel first.
# VMIA_PREVIOUS may name a vmia whose positions counted entries (77d2a6b9b or before): then its
# snapshots part way are refused with the reason, those at the start or the end go on, and it refuses
# this one's (which it would misread).
listing_root=$out/listing-root
listing_make() { # the directory the guest reads, 40 names, and the pack of its root
    rm -rf "$listing_root" "$out/listing-go" "$out/listing-native"
    mkdir -p "$listing_root/data/list" "$out/listing-go" "$out/listing-native/list"
    cp "$out/snapshot" "$listing_root/snapshot"
    for index in $(seq 10 49); do : >"$listing_root/data/list/f$index" && : >"$out/listing-native/list/f$index"; done
    python3 "$runtime/tools/pack_rootfs.py" "$listing_root" "$out/listing.pack" >/dev/null
}
listing_snapshot() { # name count: the guest read COUNT entries in, snapshotted (it exits)
    rm -f "$out/listing-go/go"
    snapshot_options=--exit
    snapshot_run "$1" ready --cpu x86-64-v2 --root "$out/listing.pack" -v "$out/listing-go:/go" /snapshot listing \
        /data/list "$2" /go/go
    snapshot_options=
    touch "$out/listing-go/go"
}
test_name=snapshot-listing-host
if selected "$test_name" || selected shadow-snapshot-listing; then
    if command -v python3 >/dev/null 2>&1; then
        listing_make
        : >"$out/listing-native/go"
        expect "$test_name" 0 "$out/snapshot" listing "$out/listing-native/list" 24 "$out/listing-native/go"
        expect_line "$test_name" stdout 'listing kept'
        test_name=shadow-snapshot-listing
        if selected "$test_name"; then
            listing_snapshot "$test_name" 24
            expect "$test_name" 0 $restore --root "$out/listing.pack" -v "$out/listing-go:/go" "$out/$test_name.snap"
            expect_line "$test_name" stdout 'listing kept'
            if [ -z "${VMIA_PREVIOUS:-}" ]; then
                echo "$test_name-previous: skipped (VMIA_PREVIOUS names no vmia of an earlier build)"
            else
                ours_run=$run ours_vmia=$vmia ours_home=$VMIA_HOME
                previous_restore="$VMIA_PREVIOUS restore --debug no-translation-cache"
                for count in 2 24 60; do
                    test_name=shadow-snapshot-listing-previous-$count
                    run="$VMIA_PREVIOUS run --debug no-translation-cache" vmia=$VMIA_PREVIOUS
                    VMIA_HOME=$out/previous-home
                    listing_snapshot "$test_name" "$count"
                    run=$ours_run vmia=$ours_vmia VMIA_HOME=$ours_home
                    if [ "$count" = 24 ]; then
                        expect "$test_name" 125 $restore --root "$out/listing.pack" -v "$out/listing-go:/go" \
                            "$out/$test_name.snap"
                        expect_line "$test_name" stderr \
                            'vmia: cannot restore .*: the directory /data/list was open part way through its listing (entry 24) .*'
                    else
                        expect "$test_name" 0 $restore --root "$out/listing.pack" -v "$out/listing-go:/go" \
                            "$out/$test_name.snap"
                        expect_line "$test_name" stdout 'listing kept'
                    fi
                done
                test_name=shadow-snapshot-listing-to-previous
                VMIA_HOME=$out/previous-home
                expect "$test_name" 125 $previous_restore --root "$out/listing.pack" -v "$out/listing-go:/go" \
                    "$out/shadow-snapshot-listing.snap"
                VMIA_HOME=$ours_home
                expect_line "$test_name" stderr \
                    'vmia: cannot restore .*: the snapshot has an open file of kind 1 in a record of version 1, newer than this worker reads (0)'
            fi
        fi
    else
        echo "$test_name: skipped (python3 is needed to pack the guest)"
    fi
fi
# The host processes of a run: the first and all its descendants.
test_name=shadow-stop-continue
if selected "$test_name"; then
    : >"$out/$test_name.out"
    # Limited: a hang fails by name instead of holding the wait below. timeout(1) and the shell above
    # the run are stopped and continued with it (a stopped child does not wake timeout(1)).
    limited "$test_name" $run --cpu x86-64-v2 --root "$confined" /counter counter 100 \
        >"$out/$test_name.out" 2>"$out/$test_name.err" </dev/null &
    guest=$!
    if wait_line "$out/$test_name.out" 'count 10'; then
        tree=$(host_tree "$guest")
        # shellcheck disable=SC2086 # one pid per word
        kill -STOP $tree 2>/dev/null || :
        sleep 0.3
        # shellcheck disable=SC2086
        kill -CONT $tree 2>/dev/null || :
    fi
    status=0
    wait "$guest" || status=$?
    if [ "$status" != 0 ] || ! grep -qx done "$out/$test_name.out"; then
        printf '%s: FAILED (status %s after a stop and a continue)\n' "$test_name" "$status"
        failed="$failed $test_name"
    fi
fi
# A snapshot holds the guest's state only, never how its memory lies on the host: one taken without
# a guest window, in a linear one or in a chunked one (refactor/22-single-process.md, --debug
# window) goes on in each of the three, from where it was, but one taken without a window in a
# linear window, too small for its mappings, which refuses it. window_mode sets $window: the options.
window_mode() { # normal | linear | chunked
    case $1 in
    normal) window= ;;
    *) window="--debug window=$1" ;;
    esac
}
# RSP's own arithmetic (LEA from RSP into RSP among it) and its reads as a value, natively and in
# each guest window mode, where RSP is the host's address of the guest's stack (arch/window.h).
expect stack-pointer-host 0 "$out/smoke" stack-pointer
for mode in normal linear chunked; do
    window_mode "$mode"
    expect "shadow-stack-pointer-$mode" 0 $run $window --root / "$out/smoke" stack-pointer
    expect_line "shadow-stack-pointer-$mode" stdout 'stack-pointer ok'
done
for from in normal linear chunked; do
    for to in normal linear chunked; do
        test_name=shadow-snapshot-window-$from-$to
        window_mode "$from"
        # shellcheck disable=SC2086 # options without spaces
        snapshot_run "$test_name" 'count 10' $window --cpu x86-64-v2 --root / "$out/snapshot_dynamic" counter 60
        window_mode "$to"
        if [ "$from" = normal ] && [ "$to" = linear ]; then
            # Without a window the guest's mappings lie above a linear window's 64 GiB: refused, saying where.
            expect "$test_name" 125 $restore $window --root / "$out/$test_name.snap"
            expect_line "$test_name" stderr ".*: a mapping of the snapshot lies outside the guest's window: .*"
            continue
        fi
        expect "$test_name" 0 $restore $window --root / "$out/$test_name.snap"
        expect_line "$test_name" stdout 'count 59'
        expect_line "$test_name" stdout done
        if selected "$test_name" && grep -qx 'count 0' "$out/$test_name.out"; then
            printf '%s: FAILED (the restored process started over)\n' "$test_name"
            failed="$failed $test_name-continued"
        fi
    done
done
# A snapshot records guest addresses: one taken without a guest window goes on in a chunked one, whose
# address space holds them, and a linear window too small for them refuses it, saying where.
test_name=shadow-snapshot-fits-window
snapshot_run "$test_name" 'count 10' --cpu x86-64-v2 --root / "$out/snapshot" counter 200
expect "$test_name" 0 $restore --debug window=chunked --root / "$out/$test_name.snap"
expect_line "$test_name" stdout 'count 199'
expect "$test_name-linear" 125 $restore --debug window=linear --root / "$out/$test_name.snap"
expect_line "$test_name-linear" stderr \
    ".*: a mapping of the snapshot lies outside the guest's window: 0x[0-9a-f]* ([0-9]* bytes), where this worker's guest addresses are \[0x10000, 0x1000000000)"
# A pipe with bytes in it, an eventfd, a timerfd, an epoll instance and a thread blocked in read().
test_name=shadow-snapshot-state
rm -f "$out/$test_name.go"
snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot" state "$out/$test_name.go"
touch "$out/$test_name.go"
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
for line in 'thread read 9: unblocked' 'pipe held 10: held bytes' 'epoll 1 0x5eed' 'eventfd 7' 'timerfd fired' 'hostname continued' 'socket reset, port free' \
        'signalfd 12' 'directory kept' 'shared kept' 'shared after fork' 'robust list kept' PASSED; do
    expect_line "$test_name" stdout "$line"
done
# Resource limits: a process's own (setrlimit) and the instance's that another keeps, on Linux as
# they were, the hard RLIMIT_NOFILE at most what the restore's caller has. The worker restored
# RLIMIT_NOFILE as 300/524288 where the process had 300/3000, and RLIMIT_NPROC as unlimited.
echo 0 >"$out/snapshot-limits-native.go"
expect snapshot-limits-native 0 "$out/snapshot" limits "$out/snapshot-limits-native.go"
expect_line snapshot-limits-native stdout PASSED
test_name=shadow-snapshot-limits
rm -f "$out/$test_name.go"
snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot" limits "$out/$test_name.go"
echo 0 >"$out/$test_name.go"
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
expect_line "$test_name" stdout PASSED
echo 200 >"$out/$test_name.go"
expect "$test_name-lower" 0 sh -c 'ulimit -n 200 && exec "$@"' sh $restore --root / "$out/$test_name.snap"
expect_line "$test_name-lower" stdout PASSED
# prlimit of a child that waits in one call, snapshotted before it makes another: the restore kept
# the child's old soft limit, as it had not taken the new one yet.
echo 0 >"$out/snapshot-limits-prlimit-native.go"
expect snapshot-limits-prlimit-native 0 "$out/snapshot" limits-prlimit "$out/snapshot-limits-prlimit-native.go"
expect_line snapshot-limits-prlimit-native stdout PASSED
test_name=shadow-snapshot-limits-prlimit
rm -f "$out/$test_name.go"
snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot" limits-prlimit "$out/$test_name.go"
echo 0 >"$out/$test_name.go"
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
expect_line "$test_name" stdout PASSED
# A process that never set a limit, started under lower limits (1000/4000) than the restore's: the
# snapshot's process table is of version 9, which has no limits, and the restore gave the process
# the restorer's hard limit. Its PROCESS section has its own, which the restore keeps now.
test_name=shadow-snapshot-limits-none
if [ "$(ulimit -Hn)" != unlimited ] && [ "$(ulimit -Hn)" -le 4000 ]; then
    selected "$test_name" && printf '%s: skipped (RLIMIT_NOFILE hard limit %s, not above 4000)\n' "$test_name" "$(ulimit -Hn)"
else
    rm -f "$out/$test_name.go"
    (ulimit -Sn 1000 && ulimit -Hn 4000 &&
        snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot" limits-none "$out/$test_name.go")
    echo 0 >"$out/$test_name.go"
    expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
    expect_line "$test_name" stdout PASSED
    echo 200 >"$out/$test_name.go"
    expect "$test_name-lower" 0 sh -c 'ulimit -n 200 && exec "$@"' sh $restore --root / "$out/$test_name.snap"
    expect_line "$test_name-lower" stdout PASSED
fi
# A soft RLIMIT_NOFILE of 0 and a hard one of 0 too (OpenSSH's preauth child sets {0, 0}): no
# descriptor is given, before the snapshot or after. The restore refused the LIMITS section of
# {0, 0} as damaged, and gave a process at {0, 5} {5, 5}, since a soft limit of 0 was no limit.
echo 0 >"$out/snapshot-limits-zero-native.go"
expect snapshot-limits-zero-native 0 "$out/snapshot" limits-zero "$out/snapshot-limits-zero-native.go"
expect_line snapshot-limits-zero-native stdout PASSED
test_name=shadow-snapshot-limits-zero
rm -f "$out/$test_name.go"
snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot" limits-zero "$out/$test_name.go"
echo 0 >"$out/$test_name.go"
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
for line in 'limits {0, 0} ok' 'limits {0, 5} ok' PASSED; do
    expect_line "$test_name" stdout "$line"
done
test_name=shadow-snapshot-pipe-capacity
rm -f "$out/$test_name.go"
snapshot_run "$test_name" 'ready: capacity 4096' --cpu x86-64-v2 --root / "$out/snapshot" \
    pipe-capacity "$out/$test_name.go" 4096
touch "$out/$test_name.go"
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
expect_line "$test_name" stdout 'capacity after restore: read 4096, write 4096'
expect_line "$test_name" stdout PASSED
# Bytes written into memory that then allows nothing (mprotect PROT_NONE, a reservation of which a
# part was used) are kept, as Linux keeps them (the host's run first: snapshot protnone /, no wait).
expect protnone-host 0 "$out/snapshot" protnone /
expect_line protnone-host stdout PASSED
test_name=shadow-snapshot-protnone
rm -f "$out/$test_name.go"
snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot" protnone "$out/$test_name.go"
touch "$out/$test_name.go"
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
for line in 'protnone kept' 'reservation kept' 'reservation zero' PASSED; do
    expect_line "$test_name" stdout "$line"
done
expect "$test_name-lazy" 0 $restore --lazy --root / "$out/$test_name.snap"
expect_line "$test_name-lazy" stdout PASSED
# The same under a root of its own, where the worker is confined by Landlock (where the kernel has it)
# rather than caged: it reads its own /proc/self/pagemap (linux_memory_held without the broker), where
# under --root / the broker reads it for the caged worker (BIO_HELD).
protnone_root=$out/protnone-root
rm -rf "$protnone_root" && mkdir -p "$protnone_root" && cp "$out/snapshot" "$protnone_root/snapshot"
test_name=shadow-snapshot-protnone-confined
snapshot_run "$test_name" ready --cpu x86-64-v2 --root "$protnone_root" /snapshot protnone /go
touch "$protnone_root/go"
expect "$test_name" 0 $restore --root "$protnone_root" "$out/$test_name.snap"
for line in 'protnone kept' 'reservation kept' 'reservation zero' PASSED; do
    expect_line "$test_name" stdout "$line"
done
expect "$test_name-lazy" 0 $restore --lazy --root "$protnone_root" "$out/$test_name.snap"
expect_line "$test_name-lazy" stdout PASSED
# An open file of a host directory that the restore binds anew, as another host binds the same
# directory: here a copy, whose files have other device and inode numbers. The file is found by its
# path, at its offset. In the directory it was taken in, a file replaced since is refused.
test_name=shadow-snapshot-rebound
rebound=$out/rebound
rm -rf "$rebound" && mkdir -p "$rebound/a" && cp "$out/snapshot" "$rebound/a/snapshot"
snapshot_run "$test_name" ready --cpu x86-64-v2 --root "$rebound/a" /snapshot open-file /log /go
if selected "$test_name"; then cp -a "$rebound/a" "$rebound/b" && touch "$rebound/b/go"; fi
expect "$test_name" 0 $restore --root "$rebound/b" "$out/$test_name.snap"
expect_line "$test_name" stdout PASSED
if selected "$test_name" && [ "$(cat "$rebound/b/log" 2>/dev/null)" != "$(printf 'before\nafter')" ]; then
    printf '%s: FAILED (the file holds something else)\n' "$test_name"
    failed="$failed $test_name-file"
fi
test_name=shadow-snapshot-replaced
if selected "$test_name"; then cp "$rebound/a/log" "$rebound/a/log.new" && mv "$rebound/a/log.new" "$rebound/a/log"; fi
expect "$test_name" 125 $restore --root "$rebound/a" "$out/shadow-snapshot-rebound.snap"
expect_line "$test_name" stderr '.*: the open file /log changed identity'
# A signal frame on the stack at the snapshot: the restored process returns through it with the
# layout of the CPU it was saved with, not the restoring worker's (the host's).
if [ "$host_v3" = 1 ]; then
    test_name=shadow-snapshot-signal
    rm -f "$out/$test_name.go"
    snapshot_run "$test_name" 'in handler' --cpu x86-64-v3 --root / "$out/snapshot" signal "$out/$test_name.go"
    touch "$out/$test_name.go"
    expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
    expect_line "$test_name" stdout PASSED
fi
# The instance's processes are saved together (a session snapshot, refactor/11-snapshot.md): a
# shell and the child it waits for go on from where they were, the child's sleep to its end and
# the shell's wait with it. The root is the test rootfs, whose musl programs map no host file shared
# (a glibc /bin/sh may: its gconv cache, which is refused below).
if [ -n "${VMIA_TEST_ROOTFS:-}" ]; then
    test_name=snapshot-processes
    snapshot_run "$test_name" started --cpu x86-64-v2 --root "$VMIA_TEST_ROOTFS" /bin/sh -c \
        'sleep 3 & echo started; wait $!; echo "waited $?"'
    expect "$test_name" 0 $restore --root "$VMIA_TEST_ROOTFS" "$out/$test_name.snap"
    expect_line "$test_name" stdout 'waited 0'
else
    printf 'snapshot-processes: skipped (needs VMIA_TEST_ROOTFS)\n'
fi
# The processes a snapshot holds are those the instance has once it is frozen, not those of a list
# taken before (refactor/11-snapshot.md, "会话快照模型"): the guest has no child when the snapshot
# begins and forks one before the freeze, in the gap --debug snapshot-hold holds open (the worker
# says so on stderr and waits for another process). The snapshot is a session of both, not a
# refusal of the child as "another process".
test_name=snapshot-fork-before-freeze
if selected "$test_name"; then
    for kind in .snap -run.out -run.err -snapshot.out -snapshot.err .fork .go; do rm -f "$out/$test_name$kind"; done
    $run --name "$test_name" --debug snapshot-hold --cpu x86-64-v2 --root / "$out/snapshot" fork-later \
        "$out/$test_name.fork" "$out/$test_name.go" >"$out/$test_name-run.out" 2>"$out/$test_name-run.err" </dev/null &
    guest=$!
    if wait_line "$out/$test_name-run.out" ready; then
        timeout 30 "$vmia" snapshot "$test_name" "$out/$test_name.snap" \
            >"$out/$test_name-snapshot.out" 2>"$out/$test_name-snapshot.err" </dev/null &
        snapshot=$!
        wait_line "$out/$test_name-run.err" 'snapshot-hold: waiting' && touch "$out/$test_name.fork"
        wait "$snapshot" || :
    fi
    kill -9 "$guest" 2>/dev/null || :
    wait "$guest" 2>/dev/null || :
    touch "$out/$test_name.go"
fi
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
expect_line "$test_name" stdout 'child 7'
expect_line "$test_name" stdout PASSED
# A member that is part-way through its exit (its only thread gone, not yet a zombie) when the
# snapshot lists the processes is neither dropped as if it had ended, which left the taker alone to be
# refused as "the instance has another process", nor a refusal: the snapshot waits for its zombie
# and keeps it, and the restored parent's wait reaps it (refactor/11-snapshot.md, "成员是冻结之后的
# 进程"). --debug snapshot-exit-hold holds the child there until the snapshot has listed it.
# snapshot-member-exiting-held: the same with the reaper held back while the snapshot is under way
# (--debug snapshot-hold-ends), as a macOS worker's relay is, which takes a child's end in there and
# which the freeze quiesces: the child becomes a zombie only as the snapshot collects its end
# (kernel_ptable_collect). Without that it timed out with "stuck: N(st=6)" (macOS 15, st=5).
for test_name in snapshot-member-exiting snapshot-member-exiting-held; do
if selected "$test_name"; then
    hold=
    [ "$test_name" = snapshot-member-exiting ] || hold='--debug snapshot-hold-ends'
    for kind in .snap -run.out -run.err -snapshot.out -snapshot.err; do rm -f "$out/$test_name$kind"; done
    # shellcheck disable=SC2086 # $hold is empty or two words
    $run --name "$test_name" --debug snapshot-exit-hold $hold --cpu x86-64-v2 --root / "$out/snapshot" exit-held \
        >"$out/$test_name-run.out" 2>"$out/$test_name-run.err" </dev/null &
    guest=$!
    if wait_line "$out/$test_name-run.err" 'snapshot-exit-hold: waiting'; then
        timeout 30 "$vmia" snapshot "$test_name" "$out/$test_name.snap" \
            >"$out/$test_name-snapshot.out" 2>"$out/$test_name-snapshot.err" </dev/null || :
    fi
    kill -9 "$guest" 2>/dev/null || :
    wait "$guest" 2>/dev/null || :
    [ -s "$out/$test_name.snap" ] || sed "s/^/    $test_name-snapshot: /" "$out/$test_name-snapshot.err" 2>/dev/null || :
fi
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
expect_line "$test_name" stdout 'child 7'
expect_line "$test_name" stdout PASSED
done
# What a snapshot cannot hold is refused, and the guest goes on: the host's own CPU, unless the
# snapshot may restore only on this CPU.
test_name=snapshot-host-cpu
snapshot_run "$test_name" 'count 5' --cpu host --root / "$out/snapshot" counter 60
expect_line "$test_name-snapshot" stderr 'vmia: no snapshot: the guest sees the host.s own CPU: .*'
# A writable shared mapping of a host file, with the locks a program holds on it, as SQLite's -shm is: the
# file is mapped again and is the same file to the guest; one that changed since is refused, and so is
# another file in its place.
test_name=snapshot-shared-file
rm -f "$out/$test_name.go" "$out/$test_name.map"
snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot" mapped-rw "$out/$test_name.map" "$out/$test_name.go"
if selected "$test_name"; then
    cp -p "$out/$test_name.map" "$out/$test_name.kept"
    touch "$out/$test_name.go"
fi
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
expect_line "$test_name" stdout PASSED
expect "$test_name-stale" 125 $restore --root / "$out/$test_name.snap"
expect_line "$test_name-stale" stderr 'vmia: cannot restore .*: mapped file .* changed since capture'
if selected "$test_name"; then mv "$out/$test_name.kept" "$out/$test_name.map"; fi
expect "$test_name-other" 125 $restore --root / "$out/$test_name.snap"
expect_line "$test_name-other" stderr 'vmia: cannot restore .*: mapped file .* changed since capture'
# A read-only shared mapping of a host file opened O_RDONLY (such as glibc's gconv-modules.cache)
# is saved by path + offset + identity + SHA-256, restored as read-only shared, and refused if changed.
test_name=snapshot-shared-file-ro
rm -f "$out/$test_name.go" "$out/$test_name.map"
snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot" mapped-ro "$out/$test_name.map" "$out/$test_name.go"
touch "$out/$test_name.go"
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
expect_line "$test_name" stdout PASSED
printf 'mutated' >"$out/$test_name.map"
expect "$test_name-stale" 125 $restore --root / "$out/$test_name.snap"
expect_line "$test_name-stale" stderr 'vmia: cannot restore .*: mapped file .* changed since capture'
# /dev/shm's files are in the snapshot, and its shared mappings and open files are its files again,
# an unlinked one's included.
test_name=shadow-snapshot-shm
rm -f "$out/$test_name.go"
snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot" shm "$out/$test_name.go"
touch "$out/$test_name.go"
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
expect_line "$test_name" stdout PASSED
# System V IPC (runtime/refactor/28-sysv-ipc.md): the instance's records, a segment's bytes in the
# tmpfs section, its attaches as the tmpfs file's mappings.
test_name=shadow-snapshot-sysv
rm -f "$out/$test_name.go"
snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot" sysv "$out/$test_name.go"
touch "$out/$test_name.go"
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
expect_line "$test_name" stdout PASSED
# Advisory locks (refactor/11-snapshot.md, "文件锁"): flock, OFD and POSIX locks on a host file
# (the host's own) and on a /dev/shm file (the instance's) are taken again by the restore.
test_name=shadow-snapshot-locks
rm -rf "$out/$test_name.dir" "$out/$test_name.go" && mkdir -p "$out/$test_name.dir"
snapshot_run "$test_name" ready --cpu x86-64-v2 --root / "$out/snapshot" locks "$out/$test_name.dir" \
    "$out/$test_name.go"
touch "$out/$test_name.go"
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
expect_line "$test_name" stdout 'locks kept: shm'
expect_line "$test_name" stdout PASSED
test_name=snapshot-same-cpu
snapshot_options=--same-cpu
snapshot_run "$test_name" 'count 5' --cpu host --root / "$out/snapshot" counter 60
snapshot_options=
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
expect_line "$test_name" stdout done
expect snapshot-missing 125 $restore --root / "$out/does-not-exist.snap"
# The instance's fake-ip names are in a snapshot: a name keeps its address across the restore, which
# needs the DNS rules the guest ran with. The proxy is never reached: no connection is made.
test_name=snapshot-fake-ip
snapshot_run "$test_name" 'count 10' --egress socks5://127.0.0.1:9 --dns '.test fake-ip:198.18.0.0/16' \
    --cpu x86-64-v2 --root / "$out/snapshot" names 60
expect "$test_name-no-rules" 125 $restore --root / "$out/$test_name.snap"
expect_line "$test_name-no-rules" stderr '.*restore it with the DNS setting it ran with.*'
expect "$test_name" 0 $restore --root / --egress socks5://127.0.0.1:9 --dns '.test fake-ip:198.18.0.0/16' "$out/$test_name.snap"
selected "$test_name" && expect_line "$test_name" stdout "again $(sed -n 's/^before //p' "$out/$test_name-run.out")"
expect_line "$test_name" stdout 'after 198\.18\..*'
# An overlay root of host directories is saved as its layers; the restoring worker is given them
# again, and refuses without an overlay there.
test_name=snapshot-overlay
layers=$out/$test_name
rm -rf "$layers"
mkdir -p "$layers/lower/bin" "$layers/upper"
cp "$out/snapshot" "$layers/lower/bin/snapshot"
snapshot_run "$test_name" 'count 10' --root "$layers/lower" --upper "$layers/upper" \
    --cpu x86-64-v2 /bin/snapshot counter 60
expect "$test_name" 0 $restore --root "$layers/lower" --upper "$layers/upper" "$out/$test_name.snap"
expect_line "$test_name" stdout done
expect "$test_name-no-overlay" 125 $restore --root "$layers/lower" "$out/$test_name.snap"
expect_line "$test_name-no-overlay" stderr '.*/ is not a file system of kind overlay here.*'

# FUSE inside the guest (refactor/12-fuse.md): a raw-protocol daemon and its clients, all guest
# processes; the host's FUSE is never used.
expect "shadow-fuse" 0 $run --root / "$out/fuse" all
expect_line "shadow-fuse" stdout PASSED
expect_line "shadow-fuse" stdout 'client files checked'
expect_line "shadow-fuse" stdout 'client daemon death checked'
expect_line "shadow-fuse" stdout 'client umount checked'
expect_line "shadow-fuse" stdout 'daemon passthrough checked'
expect_line "shadow-fuse" stdout 'client passthrough checked'
expect_line "shadow-fuse" stdout 'daemon destroy'
expect_line "shadow-fuse" stdout 'daemon read ends: ENODEV'
expect_line "shadow-fuse" stdout 'daemon getxattr requests 1'
# AF_UNIX sockets (refactor/14-unix-sockets.md): the instance's own, in its shared memory. The
# program's expectations are Linux's: checked on the host kernel first. The ping-pong prints the
# latency and throughput of a socketpair stream between two processes.
expect unix-host 0 "$out/unix" all
expect "shadow-unix" 0 $run --root / "$out/unix" all
for line in stream seqpacket dgram names fork rights cycle credentials blocking; do
    expect_line "shadow-unix" stdout "check $line"
done
expect_line "shadow-unix" stdout PASSED
expect "shadow-unix-pingpong" 0 $run --root / "$out/unix" pingpong 5000
expect_line "shadow-unix-pingpong" stdout 'latency [0-9]* ns'
# The same between guest processes of one host process (a guest window, in-process fork), whose
# broker is a thread of it (refactor/13-broker.md, section 13): the files in flight in SCM_RIGHTS
# are its holds. And the instance's loopback network between them.
expect "shadow-inprocess-window-unix" 0 $run --debug window=chunked --root / "$out/unix" all
for line in stream seqpacket dgram names fork rights cycle credentials blocking; do
    expect_line "shadow-inprocess-window-unix" stdout "check $line"
done
expect_line "shadow-inprocess-window-unix" stdout PASSED
expect shadow-inprocess-window-loopback 0 $run --debug window=chunked --root / "$out/loopback" all
expect_line shadow-inprocess-window-loopback stdout 'udp done'
expect_line shadow-inprocess-window-loopback stdout 'tcp6 done'
# Python's socket module over them, from an Alpine root file system with python3 installed
# (VMIA_TEST_PYROOTFS; skipped without one).
# The script goes on the command line, so that the parts write nothing into the root file system.
if [ -n "${VMIA_TEST_PYROOTFS:-}" ]; then
    expect "shadow-unix-python" 0 $run --root $VMIA_TEST_PYROOTFS \
        /usr/bin/python3 -c "$(cat "$here/unix_demo.py")"
    for line in 'demo peer child' 'demo fds fd through a pipe' 'demo echo ECHO ME' 'demo done'; do
        expect_line "shadow-unix-python" stdout "$line"
    done
fi
# SCM_RIGHTS of each kind of file between two processes whatever the root is
# (tests/linux/rights.c; refactor/14-unix-sockets.md, section 6): a host directory, a rootfs pack
# (an overlay on an index of it, and :ro the index alone), an overlay of a host directory
# (--upper) and an immutable host directory (an index). The directory sent is the root's own; with
# an index alone, a host directory (-v), while / is the index's. Checked on the host kernel first.
rights=$out/rights-root
rm -rf "$rights" "$out/rights-host-dir" "$out/rights-upper" "$out/rights-pack-upper" "$out/rights-volume"
mkdir -p "$rights/data" "$out/rights-host-dir" "$out/rights-upper" "$out/rights-pack-upper" "$out/rights-volume"
cp "$out/rights" "$rights/rights"
expect rights-host 0 "$out/rights" "$out/rights-host-dir"
expect shadow-rights 0 $run --root "$rights" /rights /data
expect shadow-rights-upper 0 $run --root "$rights:ro" --upper "$out/rights-upper" /rights /data
expect shadow-rights-immutable 0 $run --root "$rights:immutable" -v "$out/rights-volume:/data" /rights /data
# The status flags the program prints are Linux's whole: those of the host kernel's run, made again
# here, in this part's own directory. The root's (root-flags) where it is an overlay or an index; a
# host directory's F_GETFL still differs (90-known-defects.md).
rights_native=
rights_any=
for test_name in shadow-rights shadow-rights-upper shadow-rights-immutable shadow-rights-pack shadow-rights-pack-upper \
    shadow-rights-pack-ro; do
    selected "$test_name" && rights_any=1
done
if [ -n "$rights_any" ]; then
    rm -rf "$out/rights-native-dir"
    mkdir -p "$out/rights-native-dir"
    limited rights-native "$out/rights" "$out/rights-native-dir" >"$out/rights-native.out" 2>&1 || :
    rights_native=$out/rights-native.out
fi
rights_flags() { # name [root]: the flags lines of test NAME are the native run's
    for kind in directory-flags ${2:-}; do
        expect_line "$1" stdout "$(grep "^$kind " "$rights_native")"
    done
}
for test_name in rights-host shadow-rights shadow-rights-upper shadow-rights-immutable; do
    expect_line "$test_name" stdout PASSED
done
if [ -n "$rights_native" ]; then
    rights_flags shadow-rights
    rights_flags shadow-rights-upper root-flags
    rights_flags shadow-rights-immutable root-flags
fi
if command -v python3 >/dev/null 2>&1 && python3 "$runtime/tools/pack_rootfs.py" "$rights" "$out/rights.pack" >/dev/null; then
    expect shadow-rights-pack 0 $run --root "$out/rights.pack" /rights /data
    expect shadow-rights-pack-upper 0 $run --root "$out/rights.pack:ro" --upper "$out/rights-pack-upper" /rights /data
    expect shadow-rights-pack-ro 0 $run --root "$out/rights.pack:ro" -v "$out/rights-volume:/data" /rights /data
    for test_name in shadow-rights-pack shadow-rights-pack-upper shadow-rights-pack-ro; do
        expect_line "$test_name" stdout PASSED
        [ -z "$rights_native" ] || rights_flags "$test_name" root-flags
    done
else
    printf '%s\n' 'shadow-rights-pack: skipped (no python3 to make the pack)'
fi
# An AF_UNIX pair is saved with what is queued in it (refactor/14-unix-sockets.md, section 10):
# the restored process reads the bytes written before the snapshot.
test_name=snapshot-unix
snapshot_run "$test_name" holding --cpu x86-64-v2 --root / "$out/unix" hold
expect "$test_name" 0 $restore --root / "$out/$test_name.snap"
expect_line "$test_name" stdout 'queued kept'

# A snapshot refuses while a FUSE mount exists (here one whose daemon is gone, in the instance's
# only process), and the guest goes on.
test_name=snapshot-fuse
point=$(mktemp -d /tmp/vmia-fuse.XXXXXX)
snapshot_run "$test_name" 'orphan mounted' --cpu x86-64-v2 --root / "$out/fuse" orphan "$point"
expect_line "$test_name-snapshot" stderr "vmia: no snapshot: a fuse file system is mounted at $point: .*"
rmdir "$point"

# An instance that has a name is found by it while it runs (vmia ps), holds the name against
# another, and is ended from outside by it (vmia stop), as SIGKILL ends its first process. The
# instance's broker answers at the name, whatever the guest does, and a client that connects and
# says nothing is in nobody's way. Once the instance ended, nothing has the name.
stop_named() {
    $run --name stop-named --root / "$out/smoke" pause &
    named=$!
    tries=0
    until "$vmia" ps | grep -q '^stop-named '; do
        tries=$((tries + 1))
        [ "$tries" -le 100 ] || return 1
        sleep 0.05
    done
    "$vmia" ps | sed 's/ [0-9]*$/ PID/;s/  */ /g'
    $run --name stop-named --root / "$out/smoke" exit 0 || echo "second $?"
    if command -v python3 >/dev/null 2>&1; then
        python3 -c 'import socket, sys, time
silent = socket.socket(socket.AF_UNIX)
silent.connect(sys.argv[1])
time.sleep(30)' "$VMIA_HOME/run/stop-named" &
        silent=$!
        sleep 0.2
    fi
    "$vmia" stop stop-named || return 1
    status=0
    wait "$named" || status=$?
    echo "ended $status"
    [ -z "${silent:-}" ] || kill "$silent"
    "$vmia" ps | grep -c '^stop-named ' || :
    ls "$VMIA_HOME/run" | grep -c '^stop-named$' || :
    "$vmia" stop stop-named
}
expect stop-named 1 stop_named
expect_line stop-named stdout 'NAME PID'
expect_line stop-named stdout 'stop-named PID'
expect_line stop-named stdout 'second 125'
expect_line stop-named stderr 'vmia: --name: an instance named stop-named is running'
expect_line stop-named stdout 'ended 137'
expect_line stop-named stdout '0'
expect_line stop-named stderr 'vmia: no running instance is named stop-named'
# The same against an instance whose every guest process is in one host process: the instance's
# first process answers at the name itself (refactor/13-broker.md, section 13). vmia ps names the
# pid that was launched, the one host process; a silent client is in nobody's way; stop ends it as
# SIGKILL ends pid 1.
inprocess_named() {
    $run --debug window=chunked --name inprocess-named --root / "$out/smoke" pause &
    named=$!
    tries=0
    until "$vmia" ps | grep -q '^inprocess-named '; do
        tries=$((tries + 1))
        [ "$tries" -le 100 ] || return 1
        sleep 0.05
    done
    "$vmia" ps | awk -v launched=$named '$1 == "inprocess-named" { print ($2 == launched ? "listed launched" : "listed " $2) }'
    if command -v python3 >/dev/null 2>&1; then
        python3 -c 'import socket, sys, time
silent = socket.socket(socket.AF_UNIX)
silent.connect(sys.argv[1])
time.sleep(30)' "$VMIA_HOME/run/inprocess-named" &
        silent=$!
        sleep 0.2
    fi
    "$vmia" snapshot inprocess-named "$out/inprocess-named.snap" && echo snapshot
    "$vmia" stop inprocess-named || return 1
    ended=0 # not $status, which is expect's
    wait "$named" || ended=$?
    echo "ended $ended"
    [ -z "${silent:-}" ] || kill "$silent"
    "$vmia" ps | grep -c '^inprocess-named ' || :
    ls "$VMIA_HOME/run" | grep -c '^inprocess-named$' || :
}
expect shadow-inprocess-window-named 0 inprocess_named
expect_line shadow-inprocess-window-named stdout 'listed launched'
expect_line shadow-inprocess-window-named stdout snapshot
expect_line shadow-inprocess-window-named stdout 'ended 137'
expect_line shadow-inprocess-window-named stdout '0'
# A snapshot of an instance that holds one guest process in its one host process goes on in a new
# instance (without a window); one that holds more is saved as a session, as snapshot-processes is
# without a window (refactor/11-snapshot.md, "会话快照模型"): a shell and the child it waits for go
# on together. The root is the test rootfs.
test_name=shadow-inprocess-window-snapshot
snapshot_run "$test_name" 'count 10' --debug window=chunked --cpu x86-64-v2 --root / "$out/snapshot" counter 60
expect shadow-inprocess-window-snapshot 0 $restore --root / "$out/shadow-inprocess-window-snapshot.snap"
expect_line shadow-inprocess-window-snapshot stdout 'count 59'
expect_line shadow-inprocess-window-snapshot stdout done
if [ -n "${VMIA_TEST_ROOTFS:-}" ]; then
    test_name=shadow-inprocess-window-snapshot-processes
    snapshot_run "$test_name" started --debug window=chunked --cpu x86-64-v2 --root "$VMIA_TEST_ROOTFS" \
        /bin/sh -c 'sleep 10 & echo started; wait $!; echo "waited $?"'
    expect "$test_name" 0 $restore --root "$VMIA_TEST_ROOTFS" "$out/$test_name.snap"
    expect_line "$test_name" stdout 'waited 0'
else
    printf 'shadow-inprocess-window-snapshot-processes: skipped (needs VMIA_TEST_ROOTFS)\n'
fi
# vmia exec (refactor/31-cli.md, section 5.1): one more process in a running instance, as nsenter
# brings one into a namespace: it has no parent there (ppid 0) and a session of
# its own, sees the instance's files, takes -w, -e, --user and, with -i, the caller's input, and
# its status is the command's. A program that is not there is vmia's failure (125), a process
# killed inside is 128 + the signal, and an instance that ends first ends the command.
exec_named() {
    $run --name exec-named --root / "$out/smoke" pause &
    named=$!
    tries=0
    until "$vmia" ps | grep -q '^exec-named '; do
        tries=$((tries + 1))
        [ "$tries" -le 100 ] || return 1
        sleep 0.05
    done
    "$vmia" exec exec-named /bin/sh -c 'echo "ppid $PPID"; [ "$(cut -d" " -f6 /proc/$$/stat)" = $$ ] && echo "own session"; exit 7'
    echo "status $?"
    echo hello | "$vmia" exec -i exec-named /bin/cat
    echo hello | "$vmia" exec exec-named /bin/cat
    echo "no input $?"
    "$vmia" exec -w /tmp -e EXEC_TEST=bar --user 1000:1000 exec-named /bin/sh -c 'echo "$(pwd) $EXEC_TEST $(id -u):$(id -g)"'
    "$vmia" exec exec-named true
    echo "searched $?"
    "$vmia" exec exec-named "$out/does-not-exist"
    echo "missing $?"
    "$vmia" exec exec-named /bin/sh -c 'kill -9 $$'
    echo "killed $?"
    execs=
    for i in 1 2 3 4; do
        "$vmia" exec exec-named /bin/sh -c "sleep 0.$i; exit $i" &
        execs="$execs $!"
    done
    together=0
    for job in $execs; do
        wait "$job" || together=$((together + $?))
    done
    echo "together $together"
    "$vmia" exec nobody-has-this-name /bin/true
    echo "unknown $?"
    (sleep 0.5; "$vmia" stop exec-named) &
    "$vmia" exec exec-named /bin/sleep 30
    echo "outlived $?"
    wait "$named" || :
}
expect exec-named 0 exec_named
expect_line exec-named stdout 'ppid 0'
expect_line exec-named stdout 'own session'
expect_line exec-named stdout 'status 7'
expect_line exec-named stdout hello
expect_line exec-named stdout 'no input 0'
expect_line exec-named stdout '/tmp bar 1000:1000'
expect_line exec-named stderr "vmia: cannot run $out/does-not-exist: No such file or directory"
expect_line exec-named stdout 'searched 0'
expect_line exec-named stdout 'missing 125'
expect_line exec-named stdout 'killed 137'
expect_line exec-named stdout 'together 10'
expect_line exec-named stderr 'vmia: no running instance is named nobody-has-this-name'
expect_line exec-named stdout 'unknown 125'
expect_line exec-named stderr 'vmia: the instance ended before the process did'
expect_line exec-named stdout 'outlived 125'
# The caller's streams reach the process of `vmia exec` and no other: the first process forks
# children that live on while it carries the commands out, and each command's output, a pipe, still
# ends with the command.
exec_fork() {
    $run --name exec-fork --root / "$out/smoke" fork-steadily &
    forking=$!
    tries=0
    until "$vmia" ps | grep -q '^exec-fork '; do
        tries=$((tries + 1))
        [ "$tries" -le 100 ] || return 1
        sleep 0.05
    done
    ended=0
    for i in $(seq 1 40); do
        said=$(timeout 20 sh -c '"$1" exec exec-fork /bin/echo "$2" | cat' - "$vmia" "$i") || break
        [ "$said" = "$i" ] || break
        ended=$((ended + 1))
    done
    echo "ended $ended"
    "$vmia" stop exec-fork
    wait "$forking" || :
}
expect exec-fork 0 exec_fork
expect_line exec-fork stdout 'ended 40'
# vmia run -d (refactor/31-cli.md, section 5.2): the command prints the instance's name and returns
# 0 once the first process is about to run; the instance answers ps, exec and stop; what the guest
# writes is in $VMIA_HOME/logs/NAME.log; a program that is not there is the command's own failure,
# with vmia's message; without --name the instance has a name of its own.
detached() {
    $run -d --name detached --root / /bin/sh -c 'echo to-the-log; exec "$1" pause' sh "$out/smoke"
    echo "detached $?"
    "$vmia" ps | grep -q '^detached ' && echo listed
    "$vmia" exec detached /bin/sh -c 'exit 5'
    echo "exec $?"
    tries=0
    until grep -qx to-the-log "$VMIA_HOME/logs/detached.log"; do
        tries=$((tries + 1))
        [ "$tries" -le 100 ] || break
        sleep 0.05
    done
    [ "$tries" -le 100 ] && echo logged
    "$vmia" stop detached
    echo "stop $?"
    $run -d --root / "$out/does-not-exist"
    echo "missing $?"
    name=$($run -d --root / /bin/true) && case $name in vmia-????????????) echo named ;; esac
}
expect detached 0 detached
expect_line detached stdout detached
expect_line detached stdout 'detached 0'
expect_line detached stdout listed
expect_line detached stdout 'exec 5'
expect_line detached stdout logged
expect_line detached stdout 'stop 0'
expect_line detached stderr "vmia: cannot run $out/does-not-exist: No such file or directory"
expect_line detached stdout 'missing 125'
expect_line detached stdout named
# --serial HOST GUEST (core/fd/serial.h, host/posix/serial.h): a host pseudo-terminal is the line
# (serial_pty.py plays the device), the guest's /dev/ttyUSB0 its port. The line takes the same
# settings and carries the same bytes as it does for a native program; the port is the guest's
# device of its name (188:0) for /dev and for an open file of it, in a process an exec started too.
serial_line='stty -F "$1" raw -echo 115200 && stty -F "$1" speed && echo ping > "$1" && head -c 5 < "$1" && stat -L -c %F "$1"'
if command -v python3 >/dev/null 2>&1 && command -v stty >/dev/null 2>&1; then
    expect serial-host 0 python3 "$here/serial_pty.py" /bin/sh -c "$serial_line" sh {}
    expect_line serial-host stdout pong
    expect shadow-serial 0 python3 "$here/serial_pty.py" $run --root / --serial {} /dev/ttyUSB0 \
        /bin/sh -c "$serial_line"' && stat -c %t:%T "$1" && stat -L -c %t:%T /proc/self/fd/0 < "$1"' sh /dev/ttyUSB0
    for line in 115200 pong 'character special file' bc:0; do expect_line shadow-serial stdout "$line"; done
    expect_line shadow-serial stdout 'bc:0' # (twice: the path and the open file)
fi
expect serial-guest-name 125 $run --root / --serial /dev/null /dev/ttyS0 /bin/true
expect_line serial-guest-name stderr 'vmia: --serial /dev/null /dev/ttyS0: the guest.s port is /dev/ttyUSBn or /dev/ttyACMn'
expect worker-usage 2 "$vmia" run
expect worker-missing-program 125 $run --root / "$out/does-not-exist"
expect irjit-aarch64-closure 0 $run --root / "$out/cross_aarch64" "$out"
expect_line irjit-aarch64-closure stdout 'AARCH64_ON_X86_64_LINUX_OK'
# What the translator keeps without reading it again, and each kernel event that ends that
# (refactor/56-host-emit.md, section 7, IrJitSpace): the number printed is the event that did not reach it.
expect irjit-aarch64-code-events 0 $run --root / "$out/cross_aarch64" code-events
expect_line irjit-aarch64-code-events stdout 'code_events: 0'
expect irjit-aarch64-memory-events 0 $run --root / "$out/cross_aarch64" memory-events
expect_line irjit-aarch64-memory-events stdout 'memory_events: 0'
# An AArch32 program on the same path, in compat mode (cross_aarch32.c): what it prints is what
# qemu-arm prints for the same file; without qemu-arm, its last line alone.
qemu_a32=$(command -v qemu-arm-static || command -v qemu-arm || :)
for isa in arm thumb hf_arm hf_thumb; do
    name=irjit-aarch32-$(printf %s "$isa" | tr _ -)
    expect $name 0 $run --root / "$out/cross_aarch32_$isa"
    expect_line $name stdout 'AARCH32_ON_X86_64_LINUX_OK'
    case $isa in hf_*) expect_line $name stdout 'FLOAT_NEON_OK' ;; esac
    if [ -n "$qemu_a32" ]; then
        selected $name && "$qemu_a32" "$out/cross_aarch32_$isa" >"$out/cross_aarch32_$isa.want"
        expect_same $name "$out/cross_aarch32_$isa.want"
    else
        selected $name && printf '%s: no qemu-arm on PATH: its output not compared\n' "$name"
    fi
done
# A Darwin program (refactor/06-hosts.md, section 6.3.1): core's Darwin calls on an x86-64 host, and
# what its CPU has that a Linux AArch64 guest's has not. The program that starts it is not run: an
# x86-64 process has no Mach-O files.
expect irjit-darwin-bare 0 $run --root / "$out/darwin_bare"
expect_line irjit-darwin-bare stdout 'ok fork, execve and wait4'
expect_line irjit-darwin-bare stdout 'ok bsdthread_create'
# Faults of its loads and stores, which the host's page tables find (refactor/56-host-emit.md, section
# 7): the registers exact, the instruction run again. Again with the translations the first run kept,
# without any shared, and without that path.
for mode in direct kept unshared tlb; do
    case $mode in
    unshared) set -- --debug shadow-share=off ;;
    tlb) set -- --debug no-direct-mmu ;;
    *) set -- ;;
    esac
    expect irjit-darwin-fault-$mode 0 $run "$@" --root / "$out/darwin_fault"
    expect_line irjit-darwin-fault-$mode stdout PASSED
done
# The software TLB does not learn of a page whose file is gone; the host does.
expect irjit-darwin-fault-bus 0 $run --root / "$out/darwin_fault" bus "$out/darwin_fault.file"
expect_line irjit-darwin-fault-bus stdout 'ok a load past the file'"'"'s end is SIGBUS'
expect irjit-darwin-calls 0 $run --root / "$out/darwin_calls"
expect irjit-darwin-signal 0 $run --root / "$out/darwin_signal"
# An instance runs the programs of one system (refactor/48-personality.md, section 3.4): the other's
# is a file of no format it knows, as on Linux itself (the native run).
expect irjit-darwin-from-x86-64 126 $run --root / /bin/sh -c 'exec "$1"' sh "$out/darwin_bare"
expect exec-foreign-native 0 "$out/exec_format" "$out/darwin_bare"
expect exec-foreign-x86-64 0 $run --root / "$out/exec_format" "$out/darwin_bare"
expect exec-foreign-aarch64 0 $run --root / "$out/exec_format_a64" "$out/darwin_bare"
expect exec-foreign-darwin 0 $run --root / "$out/darwin_bare" linux "$out/exec_format_a64"
expect_line exec-foreign-darwin stdout 'ok a Linux program is ENOEXEC'
exec_foreign() {
    $run --name exec-foreign --root / "$out/exec_format_a64" pause &
    foreign=$!
    tries=0
    until "$vmia" ps | grep -q '^exec-foreign '; do
        tries=$((tries + 1))
        [ "$tries" -le 100 ] || return 1
        sleep 0.05
    done
    status=0
    "$vmia" exec exec-foreign "$out/darwin_bare" || status=$?
    "$vmia" stop exec-foreign
    wait "$foreign" || :
    return "$status"
}
expect exec-foreign-joined 125 exec_foreign
expect_line exec-foreign-joined stderr \
    "vmia: cannot run $out/darwin_bare: it is a Darwin (Mach-O) program, and this instance runs Linux programs"
# BRK and BKPT leave the pc at the instruction, which is si_addr, as Linux does; what qemu-user prints
# for the same programs, where it is there.
for isa in aarch64 arm thumb; do
    name=irjit-brk-$isa
    expect $name 0 $run --root / "$out/cross_brk_$isa"
    expect_line $name stdout 'trap 3: pc +0, si_addr +0, code 1, returned 42'
    qemu=$qemu_a32
    [ $isa = aarch64 ] && qemu=$(command -v qemu-aarch64-static || command -v qemu-aarch64 || :)
    if [ -n "$qemu" ] && selected $name; then
        "$qemu" "$out/cross_brk_$isa" >"$out/cross_brk_$isa.want"
        expect_same $name "$out/cross_brk_$isa.want"
    fi
done
# An execve from AArch64 to AArch32 and back in one process: the new program's ABI and auxiliary
# vector from its first call (cross_exec_a32.c).
expect irjit-exec-a64-a32 0 $run --root / "$out/cross_exec_a64" "$out/cross_exec_a32"
expect_line irjit-exec-a64-a32 stdout 'leaf aarch32 v8l pointer bytes 4'
expect_line irjit-exec-a64-a32 stdout 'child status 0'
expect irjit-exec-a32-a64 0 $run --root / "$out/cross_exec_a32" "$out/cross_exec_a64"
expect_line irjit-exec-a32-a64 stdout 'leaf aarch64 aarch64 pointer bytes 8'
expect_line irjit-exec-a32-a64 stdout 'child status 0'
# Each word of the SIMD and FP data-processing space and of the structure loads and stores, on ten
# sets of inputs under the FPCR modes (cross_aarch64_simd.c): the cross path computes what
# qemu-aarch64 -cpu cortex-a53 computes, a CPU with what the default AArch64 model advertises. Without
# qemu, the digest of every word is compared with the one qemu 8.2 printed (a change to the program
# changes it: print it again with qemu). The program then runs the scalar words a back end may run
# as host instructions over every combination of edge values ("scalar words": the same comparison).
expect irjit-aarch64-simd 0 timeout 600 $run --root / "$out/cross_aarch64_simd"
expect_line irjit-aarch64-simd stdout 'known answers: ok'
qemu_a64=$(command -v qemu-aarch64-static || command -v qemu-aarch64 || :)
if [ -n "$qemu_a64" ]; then
    if selected irjit-aarch64-simd; then
        "$qemu_a64" -cpu cortex-a53 "$out/cross_aarch64_simd" >"$out/cross_aarch64_simd.want" ||
            printf 'irjit-aarch64-simd: %s failed (status %s)\n' "$qemu_a64" "$?"
    fi
    expect_same irjit-aarch64-simd "$out/cross_aarch64_simd.want"
else
    selected irjit-aarch64-simd && printf 'irjit-aarch64-simd: no qemu-aarch64 on PATH: compared with the digest qemu printed, not word by word\n'
    expect_line irjit-aarch64-simd stdout 'all words 86ea86e988718c7a'
    expect_line irjit-aarch64-simd stdout 'scalar words e285f6743cdf6b1b'
fi
# The condition flags (cross_flags.c): after each flag-setting form over operands at the edges of
# carry and overflow, NZCV as MRS reads it and every condition by select (in IT blocks on Thumb) and
# by branch, in the block that set the flags and in blocks that only read them; in the signal frame
# of a fault and of a signal between a compare and its use, where the handler changes them; in the
# frames of a timer's signal in a loop. What the program prints is what qemu prints for the same
# file, which is also what cross_flags.ARCH.txt holds (ARM and Thumb print the same): without
# qemu the comparison is with that file alone, and with it the file is checked against qemu too.
flags_case() { # name program stored qemu...
    flags_name=$1 flags_program=$2 flags_stored=$3
    shift 3
    expect $flags_name 0 timeout 600 $run --root / "$flags_program"
    expect_line $flags_name stdout 'FLAGS_OK'
    expect_same $flags_name "$flags_stored"
    selected $flags_name || return 0
    if [ -n "${1:-}" ]; then
        if "$@" "$flags_program" >"$flags_program.want" && cmp -s "$flags_program.want" "$flags_stored"; then
            passed=$((passed + 1))
        else
            printf '%s: %s does not print what %s holds\n' "$flags_name" "$1" "$flags_stored"
            diff "$flags_stored" "$flags_program.want" | head -n 20 | sed 's/^/    /'
            failed="$failed $flags_name-oracle"
        fi
    else
        printf '%s: no qemu on PATH: compared with what qemu printed (%s), not with qemu\n' "$flags_name" "${flags_stored##*/}"
    fi
}
flags_case irjit-aarch64-flags "$out/cross_flags_aarch64" "$here/cross_flags.aarch64.txt" ${qemu_a64:+"$qemu_a64" -cpu cortex-a53}
for isa in arm thumb; do
    flags_case irjit-aarch32-flags-$isa "$out/cross_flags_$isa" "$here/cross_flags.aarch32.txt" $qemu_a32
done
# The AArch64 guests' translations are kept for later instances as the x86-64 guests' are, in a file
# of their own (runtime/refactor/30-persistent-translations.md, section 4.4): the second run of the
# program takes the first one's and translates next to nothing.
a64_cache_home=$out/a64-cache-home
rm -rf "$a64_cache_home"
a64_cached="$vmia run $run_options --debug shadow-stats --root /"
a64_share() { sed -n "s/^\[ir-jit-share\] .* $2=\([0-9]*\).*/\1/p" "$out/$1.err" | tail -n 1; }
# The blocks the threads of an address space took from what another found there (IrJitSpace.found:
# no pool lookup), most of any process.
a64_space_hits() { sed -n 's/^\[ir-jit\] .* space_hits=\([0-9]*\).*/\1/p' "$out/$1.err" | sort -n | tail -n 1; }
# Blocks linked to one another (runtime/refactor/56-host-emit.md, section 7, "块出口") come apart when the
# code they lead to is rewritten, replaced or unmapped, and signals get in while they spin
# (cross_aarch64_link.c): the lines are the ones qemu-aarch64 prints, when it is there. Run a second
# time on the first run's translations, whose link slots are numbered by the cache.
a64_link_want='linked 1000
rewritten 2000
replaced 3000
rewritten in place 38700
both ways 39000 100000
both ways rewritten 7000 200000
alternating 207000
alternating rewritten 307000
before unmap 7000
unmapped faulted at the target
other way 300000
signals came
LINK_OK'
printf '%s\n' "$a64_link_want" >"$out/cross_aarch64_link.want"
if [ -n "$qemu_a64" ] && selected irjit-aarch64-link; then
    if ! "$qemu_a64" "$out/cross_aarch64_link" >"$out/cross_aarch64_link.qemu" ||
            ! cmp -s "$out/cross_aarch64_link.qemu" "$out/cross_aarch64_link.want"; then
        printf 'irjit-aarch64-link: %s does not print the expected lines\n' "$qemu_a64"
        failed="$failed irjit-aarch64-link-oracle"
    fi
elif selected irjit-aarch64-link; then
    printf 'irjit-aarch64-link: no qemu-aarch64 on PATH: compared with the lines qemu printed, not with a run\n'
fi
a64_link_home=$out/a64-link-home
rm -rf "$a64_link_home"
for name in irjit-aarch64-link irjit-aarch64-link-warm; do
    expect $name 0 timeout 300 env VMIA_HOME="$a64_link_home" $a64_cached "$out/cross_aarch64_link"
    expect_same $name "$out/cross_aarch64_link.want"
done
share_check irjit-aarch64-link-warm "the second run took the first one's translations" \
    '[ "$(a64_share irjit-aarch64-link-warm loaded)" -ge 100 ]'
expect irjit-aarch64-cache-cold 0 env VMIA_HOME="$a64_cache_home" $a64_cached "$out/cross_aarch64" "$out"
expect_line irjit-aarch64-cache-cold stdout 'AARCH64_ON_X86_64_LINUX_OK'
expect irjit-aarch64-cache-warm 0 env VMIA_HOME="$a64_cache_home" $a64_cached "$out/cross_aarch64" "$out"
expect_line irjit-aarch64-cache-warm stdout 'AARCH64_ON_X86_64_LINUX_OK'
# The second run takes from the file the blocks it runs, as it comes to them (loaded), and translates
# next to none (published): the file has every block the first run made (file).
share_check irjit-aarch64-cache-warm "the second run took the first one's translations" \
    '[ "$(a64_share irjit-aarch64-cache-warm loaded)" -ge 100 ] &&
     [ "$(a64_share irjit-aarch64-cache-warm file)" -ge "$(( $(a64_share irjit-aarch64-cache-cold published) * 9 / 10 ))" ] &&
     [ "$(( $(a64_share irjit-aarch64-cache-warm published) * 10 ))" -le "$(a64_share irjit-aarch64-cache-cold published)" ]'
# A budget less than the program's translations take (--debug translation-cache-limit, about half of
# them): the file is kept within it, with the blocks that were found most often, and the next run
# takes those and translates the rest; the run after that starts from a file again. Before, a file
# over the budget was not kept at all, and neither was the one it replaced.
a64_budget_home=$out/a64-budget-home
rm -rf "$a64_budget_home"
a64_budget=700000
for name in irjit-aarch64-cache-budget irjit-aarch64-cache-budget-warm irjit-aarch64-cache-budget-again; do
    expect $name 0 env VMIA_HOME="$a64_budget_home" $a64_cached --debug translation-cache-limit=$a64_budget \
        "$out/cross_aarch64" "$out"
    expect_line $name stdout 'AARCH64_ON_X86_64_LINUX_OK'
    share_check $name "the file is kept within the budget, without the least used blocks" \
        '[ "$(a64_share '$name' kept)" = 1 ] && [ "$(a64_share '$name' over_limit)" -ge 50 ] &&
         [ "$(a64_share '$name' bytes)" -le '$a64_budget' ] && [ "$(a64_share '$name' bytes)" -ge '$((a64_budget / 2))' ] &&
         [ "$(cat "'"$a64_budget_home"'"/cache/translations/* | wc -c)" = "$(a64_share '$name' bytes)" ]'
done
share_check irjit-aarch64-cache-budget-warm "the second run took the part that was kept" \
    '[ "$(a64_share irjit-aarch64-cache-budget-warm loaded)" -ge 100 ] &&
     [ "$(a64_share irjit-aarch64-cache-budget-warm published)" -ge 50 ] &&
     [ "$(a64_share irjit-aarch64-cache-budget-warm published)" -lt "$(a64_share irjit-aarch64-cache-budget published)" ]'
share_check irjit-aarch64-cache-budget-again "the third run took a file too" \
    '[ "$(a64_share irjit-aarch64-cache-budget-again loaded)" -ge 100 ]'
# An AArch32 program's translations are in the same pool and file, found by file and offset as
# AArch64's, with the instruction set and IT state in the offset. The threads and the forked children take the parent's (from the pool, or from
# what the address space already found of it), and the second run the first one's.
a32_cache_home=$out/a32-cache-home
rm -rf "$a32_cache_home"
expect irjit-aarch32-cache-cold 0 env VMIA_HOME="$a32_cache_home" $a64_cached "$out/cross_aarch32_thumb"
share_check irjit-aarch32-cache-cold "the children took the parent's translations" \
    '[ "$(a64_share irjit-aarch32-cache-cold published)" -ge 100 ] &&
     [ "$(( $(a64_share irjit-aarch32-cache-cold hits) + $(a64_space_hits irjit-aarch32-cache-cold) ))" -ge 50 ]'
expect irjit-aarch32-cache-warm 0 env VMIA_HOME="$a32_cache_home" $a64_cached "$out/cross_aarch32_thumb"
share_check irjit-aarch32-cache-warm "the second run took the first one's translations" \
    '[ "$(a64_share irjit-aarch32-cache-warm loaded)" -ge 100 ] &&
     [ "$(( $(a64_share irjit-aarch32-cache-warm published) * 10 ))" -le "$(a64_share irjit-aarch32-cache-cold published)" ]'
# They run wherever the file is mapped: twelve addresses cost no more translations than two, but for
# a few of the C library's (a block a kernel event made it translate again).
for n in 2 12; do
    name=irjit-aarch32-moved-$n
    rm -rf "$out/a32-moved-home"
    expect $name 0 env VMIA_HOME="$out/a32-moved-home" $a64_cached "$out/cross_aarch32_thumb" moved $n
    expect_line $name stdout 'moved code 0'
done
share_check irjit-aarch32-moved-12 "code mapped at more addresses is not translated again" \
    '[ "$(a64_share irjit-aarch32-moved-2 published)" -ge 50 ] &&
     [ "$(a64_share irjit-aarch32-moved-12 published)" -le "$(( $(a64_share irjit-aarch32-moved-2 published) + 8 ))" ]'
# AArch64 code on the threads of an x86-64 process (vmia run --isa aarch64, /dev/vmia-isa;
# runtime/refactor/60-native-bridge.md, isa_call.c): calls with integer and floating-point
# arguments, AArch64 system calls with AArch64's structures, hvc exits and nested calls, faults,
# signals in AArch64 code, two threads in it at once, fork and execve with the device open. No
# native run has the device: the program checks stated values, and what its functions that only
# compute return is what isa_values.txt holds, which is what qemu-aarch64 prints for the same
# functions (checked here when qemu is there). Without --isa the device is not there, and the
# program says so.
expect isa-call 0 timeout 300 $run --isa aarch64 --root / "$out/isa_call"
expect_line isa-call stdout 'isa_call: ok'
if selected isa-call; then
    grep -v '^isa_call: ' "$out/isa-call.out" >"$out/isa-call.values" || :
    if cmp -s "$out/isa-call.values" "$here/isa_values.txt"; then
        passed=$((passed + 1))
    else
        printf 'isa-call: the functions did not return what %s holds\n' "isa_values.txt"
        diff "$here/isa_values.txt" "$out/isa-call.values" | head -n 20 | sed 's/^/    /'
        failed="$failed isa-call-values"
    fi
    if [ -n "$qemu_a64" ]; then
        if "$qemu_a64" -cpu cortex-a53 "$out/isa_arm_oracle" >"$out/isa_arm_oracle.out" &&
                cmp -s "$out/isa_arm_oracle.out" "$here/isa_values.txt"; then
            passed=$((passed + 1))
        else
            printf 'isa-call: %s does not print what isa_values.txt holds\n' "$qemu_a64"
            diff "$here/isa_values.txt" "$out/isa_arm_oracle.out" | head -n 20 | sed 's/^/    /'
            failed="$failed isa-call-oracle"
        fi
    else
        printf 'isa-call: no qemu-aarch64 on PATH: compared with what qemu printed (isa_values.txt), not with qemu\n'
    fi
fi
expect isa-call-absent 0 $run --root / "$out/isa_call"
expect_line isa-call-absent stdout 'isa_call: no /dev/vmia-isa'
# The native bridge over that device (runtime/guest/bridge/, isa_bridge.c): a second C library is started
# in the process, native methods are called with every type of argument and call every function of
# JNIEnv, 40 calls deep, in a signal handler, after a fault, and on a thread that has no AArch64 side,
# where they throw. The process ends from either side with both sides' exit handlers run.
bridge_run="$run --isa aarch64 --root ${VMIA_TEST_ROOTFS:-} -v $built/bridge:/bridge:ro /bridge/isa_bridge /bridge"
if [ -n "${VMIA_TEST_ROOTFS:-}" ]; then
    expect isa-bridge 0 timeout 300 $bridge_run
    expect_line isa-bridge stdout 'arm: a second C library, on the main thread: 1'
    expect_line isa-bridge stdout 'arm: exit handler, tls 42isa_bridge: ok'
    expect_line isa-bridge stdout 'isa_bridge: exit handler'
    expect_line isa-bridge stderr 'vmia-bridge: AArch64 code asks for a new thread or process: not supported yet'
    expect isa-bridge-arm-exit 3 timeout 300 $bridge_run arm-exit
    expect_line isa-bridge-arm-exit stdout 'arm: exit handler, tls 42isa_bridge: exit handler'
    expect isa-bridge-fails 0 timeout 300 $bridge_run fails
    expect_line isa-bridge-fails stdout 'isa_bridge: the bridge did not start'
    expect isa-bridge-absent 0 $run --root "$VMIA_TEST_ROOTFS" -v "$built/bridge:/bridge:ro" /bridge/isa_bridge /bridge
    expect_line isa-bridge-absent stdout 'isa_bridge: the bridge says it cannot run here'
else
    printf 'isa-bridge: skipped (it needs a root with musl: set VMIA_TEST_ROOTFS)\n'
fi
# The AArch64 code's translations are in the pool an AArch64 instance's are in, and kept in its file:
# the second run takes what the first made of the code it maps from the same file.
isa_cache_home=$out/isa-cache-home
rm -rf "$isa_cache_home"
for name in isa-call-cache-cold isa-call-cache-warm; do
    expect $name 0 timeout 300 env VMIA_HOME="$isa_cache_home" $a64_cached --isa aarch64 "$out/isa_call" --code "$out/isa_arm.bin"
    expect_line $name stdout 'isa_call: ok'
done
share_check isa-call-cache-warm "the second run took the first one's translations" \
    '[ "$(a64_share isa-call-cache-cold published)" -ge 30 ] && [ "$(a64_share isa-call-cache-warm loaded)" -ge 30 ] &&
     [ "$(a64_share isa-call-cache-warm published)" -lt "$(a64_share isa-call-cache-cold published)" ]'
# A snapshot does not save a thread's AArch64 state or the device: with the device open it is
# refused, and the guest goes on.
snapshot_run isa-call-held 'isa_call: holding' --isa aarch64 --cpu x86-64-v2 --root / "$out/isa_call" --hold
expect_line isa-call-held-snapshot stderr 'vmia: no snapshot: a process has the ISA bridge open, which a snapshot does not save yet'
# ARM programs, each at the end execing an AArch64 one; the first started by an AArch64 one. The same
# programs run under qemu-arm, where there is one.
expect arm32-a32 0 timeout 60 $run --root / "$out/arm32_from64" "$out/arm32_arm" "$out/cross_aarch64" "$out"
expect arm32-t32 0 timeout 60 $run --root / "$out/arm32_thumb" "$out/cross_aarch64" "$out"
for test_name in arm32-a32 arm32-t32; do
    expect_line $test_name stdout PASSED
    expect_line $test_name stdout 'AARCH64_ON_X86_64_LINUX_OK'
done
if [ -n "$qemu_a32" ]; then
    expect arm32-a32-qemu 0 timeout 60 "$qemu_a32" "$out/arm32_arm" -qemu
    expect arm32-t32-qemu 0 timeout 60 "$qemu_a32" "$out/arm32_thumb" -qemu
else
    echo "arm32: not compared with qemu-arm, which is not here"
fi
expect wasm32-cli-parity 0 sh "$here/../cli/wasm32_cli_parity.sh" "$vmia"
expect_line wasm32-cli-parity stdout 'WASM32_CLI_PARITY_OK'

flaky_done
if [ -s "$out/hung.list" ]; then
    sed "s/\$/: failed (hung: still running after $LIMIT s, ended)/" "$out/hung.list"
    failed="$failed $(tr '\n' ' ' <"$out/hung.list" | sed 's/ $//')"
fi
if [ -n "$failed" ]; then
    printf 'linux engine tests failed:%s\n' "$failed"
    exit 1
fi
printf 'linux engine tests: %d passed\n' "$passed"
