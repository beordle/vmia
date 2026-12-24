#!/bin/sh
# Runs the guest smoke test (tests/linux/smoke.c) with the Windows x64 worker under wine, and
# compares the checks that fail with the list of known failures.
#
#   sh runtime/tools/wine_smoke.sh [OUT_DIR]
#
# The worker is the engine-test build (tools/build_windows.sh --engine-test), which runs
# the guest without an AppContainer, since wine has none. The run fails when a check fails that
# is not in tests/windows/smoke_expected_failures.txt, or when the guest does not finish, and it
# names the listed checks that pass now so that they can be taken off the list. A glibc program
# then loads a library with dlopen, in its own process and in a fork child, from a root mounted as is
# and declared immutable; every entry of an immutable root must look as without it (smoke
# statwalk). It then runs the smoke test's instruction set checks (smoke isa) on an x86-64-v2
# guest CPU, as tests/linux/run.sh does with the Linux worker, and its overlay checks with the
# root an overlay over a rootfs pack (its changes in memory, then in a host directory: --upper),
# when python3 is there to pack
# it, the FUSE test (tests/linux/fuse.c): a daemon and its clients in separate guest processes,
# the AF_UNIX test (tests/linux/unix.c), the POSIX shared memory test (tests/linux/shm.c), the
# process creation test (tests/linux/spawn.c, vfork among it), and the credential checks
# (tests/linux/cred.c) that need no fork, and the object scope checks (tests/linux/scope.c), with
# their own list of known failures, and vmia exec in a named instance (tests/linux/exec.c). Where
# Xvfb is, the instance's screen (--gui=screen=) in a window of the Win32 display, clicked through
# XTest (tests/windows/xscreen.py).
# The signal frame checks (smoke xstate) run on x86-64-v2, x86-64-v3 when the host has AVX, and the
# host's own CPU, which must give what the host kernel gives.
#
# Environment:
#   ZIG         zig executable (default: zig on PATH)
#   WINE        wine executable (default: wine on PATH)
#   WINEPREFIX  wine prefix to run in (default: OUT_DIR/wineprefix, created on the first run)
#   TIMEOUT     seconds the guest may run (default: 300)
#   CC          host C compiler for the dlopen checks (default: cc; skipped without one)
#   WINDOW      the experimental guest window every run is in, as --debug window takes it
#               (linear[:GIB] or chunked[:ARENA_GIB[:SHIFT]]; refactor/22-single-process.md,
#               section 16); default: none
#   WINDOW_FORK host or inprocess, as --debug window-fork takes it (with WINDOW)
set -eu

runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
repository=$(CDPATH= cd -- "$runtime/.." && pwd)
expected_list=$repository/tests/windows/smoke_expected_failures.txt
zig=${ZIG:-zig}
wine=${WINE:-wine}
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)
prefix=${WINEPREFIX:-$out/wineprefix}
wine=$(command -v "$wine") || { printf 'wine_smoke: wine not found; set WINE\n' >&2; exit 2; }
# WINDOW and WINDOW_FORK, the experimental guest window, reach every `vmia run` below as its
# --debug switches through a wrapper of wine, which puts them after `run`.
window=${WINDOW:-}
case $window in
linear*) window_kind=linear ;;
'') window_kind= ;;
*) window_kind=chunked ;;
esac
if [ -n "$window" ]; then
    {
        printf '#!/bin/sh\nprogram=$1\nshift\n'
        printf 'if [ "${1:-}" = run ]; then\n    shift\n'
        printf "    exec '%s' \"\$program\" run --debug 'window=%s'%s \"\$@\"\nfi\n" "$wine" "$window" \
            "${WINDOW_FORK:+ --debug 'window-fork=$WINDOW_FORK'}"
        printf "exec '%s' \"\$program\" \"\$@\"\n" "$wine"
    } >"$out/wine-window"
    chmod +x "$out/wine-window"
    wine=$out/wine-window
fi

sh "$runtime/tools/build_windows.sh" "$out/build" --zig "$zig" --engine-test >"$out/build.log" 2>&1 || {
    tail -n 30 "$out/build.log" >&2
    exit 1
}
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/smoke.c" -o "$out/smoke_pie"
"$zig" cc -target x86_64-linux-musl -O1 -static -fno-PIE -no-pie "$repository/tests/linux/smoke.c" -o "$out/smoke_fixed"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/timers.c" -o "$out/timers"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/clocks.c" -o "$out/clocks"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/ptrace.c" -o "$out/ptrace"

# Wine sees the Linux file system as drive Z:.
windows_path() { printf 'Z:%s' "$1" | tr / '\\'; }
worker=$(windows_path "$out/build/vmia-engine-test.exe")
# The test programs are files of OUT_DIR, which every run has at /t: a program is a path of the
# guest. The root is empty (the image `scratch`) unless a check names one with --root.
programs="-v '$(windows_path "$out"):/t'"
guest=/t/smoke_pie

# The guest's standard streams are a terminal (script(1)), as when a person runs it, and its
# environment holds only what the run needs: -e NAME passes the caller's variable on to the
# guest, and the smoke test checks that SMOKE_ENV arrives. The worker's /tmp is the instance's
# tmpfs; the checks of files that several processes open (file locks) use a host directory
# mounted at /shared (SMOKE_SHARED_DIR).
# SMOKE_TEST_HOOKS=1 tells the guest that the worker's test-only ioctls must answer (the
# engine-test build has them), so that the broker checks run rather than skip.
sed -e 's/#.*//' -e 's/[[:space:]]//g' -e '/^$/d' "$expected_list" | sort -u >"$out/expected"
# A linear guest window holds the guest's addresses below its size (64 GiB): a mapping the program
# names high in the address space has no room there (refactor/22-single-process.md, section 13).
if [ "$window_kind" = linear ]; then
    printf '%s\n' mmap-high-hint mmap-high-noreplace | sort -u - "$out/expected" >"$out/expected.window"
    mv "$out/expected.window" "$out/expected"
fi
problems=0
rm -rf "$out/shared"
mkdir -p "$out/shared"
shared=$(windows_path "$out/shared")
command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all SMOKE_ENV=yes"
command="$command '$wine' '$worker' run -e SMOKE_ENV -e SMOKE_TEST_HOOKS=1 -e SMOKE_SHARED_DIR=/shared"
command="$command -v '$shared:/shared' $programs scratch $guest"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" script -qfc "$command" /dev/null) >"$out/smoke.raw" 2>&1 </dev/null ||
    status=$?
# The terminal's output has carriage returns and wine's cursor escapes; the checks print a line each.
escape=$(printf '\033')
tr -d '\r' <"$out/smoke.raw" | sed "s/$escape\\[[0-9;?]*[A-Za-z]//g" >"$out/smoke.out"

# A check prints "ok NAME" or "FAIL NAME: DETAIL", NAME of lowercase letters, digits and hyphens
# (tests/linux/smoke.c, report). Other output can land inside such a line after the name: the guest's
# child processes' (the worker does not keep a guest write in one piece yet), or what wine itself
# prints as it starts the process of a fork (Fontconfig's warnings). A line names what its name's
# characters spell up to the first other one; where that is not followed by the colon, the longest
# listed check that run starts with (a child's lowercase output right after the name).
awk -v list="$out/expected" '
    BEGIN { while ((getline name < list) > 0) known[name] = 1 }
    function name_of(text,    run, best) {
        match(text, /^[a-z0-9-]+/)
        run = substr(text, 1, RLENGTH)
        if (substr(text, RLENGTH + 1, 1) == ":" || substr(text, RLENGTH + 1) == "") return run
        best = ""
        for (k in known) if (index(run, k) == 1 && length(k) > length(best)) best = k
        return best != "" ? best : run
    }
    /^ok / { print "ok", name_of(substr($0, 4)); next }
    /^FAIL / { print "FAIL", name_of(substr($0, 6)) }' "$out/smoke.out" >"$out/results"
sed -n 's/^FAIL //p' "$out/results" | sort -u >"$out/failed"
sed -n 's/^ok //p' "$out/results" | sort -u >"$out/passed"

if ! grep -qx 'PASSED\|FAILED' "$out/smoke.out"; then
    printf 'wine smoke: the guest did not finish (status %s); last output:\n' "$status"
    tail -n 20 "$out/smoke.out" | sed 's/^/    /'
    problems=1
fi
for name in $(comm -23 "$out/failed" "$out/expected"); do
    printf 'wine smoke: %s fails and is not a known failure:\n' "$name"
    grep "^FAIL $name:" "$out/smoke.out" | sed 's/^/    /'
    problems=1
done
for name in $(comm -12 "$out/passed" "$out/expected"); do
    printf 'wine smoke: %s passes now; remove it from %s\n' "$name" "${expected_list#"$repository"/}"
done
for name in $(comm -23 "$out/expected" "$out/failed" | comm -23 - "$out/passed"); do
    printf 'wine smoke: %s is a known failure but did not run\n' "$name"
done

# The worker's standard output and error host files, as when its output is redirected (tests/apps
# logs): the guest can fstat them (Python's start does), though wine's volume query fails on them.
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
    "$wine" "$worker" run -v "$(windows_path "$out"):/t" scratch "$guest" stdio) >"$out/stdio.out" 2>"$out/stdio.err" </dev/null || status=$?
if [ "$status" -ne 0 ] || ! grep -qx 'stdio ok' "$out/stdio.out"; then
    printf 'wine smoke: fstat of the standard streams failed (status %s):\n' "$status"
    tail -n 5 "$out/stdio.err" | sed 's/^/    /'
    problems=1
fi

# A library a glibc program loads with dlopen (tests/linux/dlopen.c), in its own process and in a
# fork child, which is a new worker. The guest's root is a directory with the program, the library,
# and the host's dynamic linker and libc at their own paths.
if command -v "${CC:-cc}" >/dev/null 2>&1 && command -v ldd >/dev/null 2>&1; then
    root=$out/dlopen-root
    rm -rf "$root"
    mkdir -p "$root/t"
    "${CC:-cc}" -O1 "$repository/tests/linux/dlopen.c" -o "$root/t/dlopen" -ldl
    "${CC:-cc}" -O1 -shared -fPIC -DLIBRARY_VALUE=1 "$repository/tests/linux/dlopen.c" -o "$root/t/libdlopen.so"
    # Cross the old 128-image limit before fork. Each copy needs a distinct inode.
    index=0
    while [ "$index" -le 160 ]; do
        cp "$root/t/libdlopen.so" "$root/t/libdlopen.so.$index"
        index=$((index + 1))
    done
    for file in $(ldd "$root/t/dlopen" | sed -n 's/^[^/]*\(\/[^ ]*\) (0x[0-9a-f]*)$/\1/p'); do
        mkdir -p "$root$(dirname "$file")"
        cp -L "$file" "$root$file"
    done
    # Again with the root declared immutable (--root DIR:immutable, core/fs/indexfs.h): the
    # fork child, a new worker, indexes it anew.
    for suffix in '' :immutable; do
        dlopen_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
        dlopen_command="$dlopen_command '$wine' '$worker' run --root '$(windows_path "$root")$suffix'"
        dlopen_command="$dlopen_command /t/dlopen /t/libdlopen.so"
        for mode in '' fork many; do
            status=0
            (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$dlopen_command $mode") >"$out/dlopen.raw" 2>&1 </dev/null ||
                status=$?
            tr -d '\r' <"$out/dlopen.raw" >"$out/dlopen.out"
            expected="${mode:+child }value 1"
            if [ "$status" -ne 0 ] || ! grep -qx "$expected" "$out/dlopen.out"; then
                printf 'wine smoke: dlopen %s%s did not print "%s" (status %s):\n' "${mode:-library}" "$suffix" \
                    "$expected" "$status"
                tail -n 20 "$out/dlopen.out" | sed 's/^/    /'
                problems=1
            fi
        done
    done
else
    printf 'wine smoke: dlopen checks skipped (no host C compiler)\n'
fi

# An immutable root (--root DIR:immutable, core/fs/indexfs.h) shows every entry as the same
# directory mounted without the promise does (smoke statwalk: lstat, listings, files that open).
root=$out/immutable-root
rm -rf "$root"
"$out/smoke_pie" overlay-lower "$root"
cp "$out/smoke_pie" "$root/bin/smoke"
for suffix in '' :immutable; do
    walk_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
    walk_command="$walk_command '$wine' '$worker' run --root '$(windows_path "$root")$suffix'"
    walk_command="$walk_command /bin/smoke statwalk /"
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$walk_command") >"$out/statwalk$suffix.raw" 2>&1 </dev/null ||
        status=$?
    tr -d '\r' <"$out/statwalk$suffix.raw" >"$out/statwalk$suffix.out"
    if [ "$status" -ne 0 ] || ! grep -q '^/etc/issue ' "$out/statwalk$suffix.out"; then
        printf 'wine smoke: statwalk%s did not walk the root (status %s):\n' "$suffix" "$status"
        tail -n 20 "$out/statwalk$suffix.out" | sed 's/^/    /'
        problems=1
    fi
done
# Except "..": a listing of the host directory gives it the directory's own inode number (Windows
# does not list it); the index gives it its parent's, as Linux does.
grep -v '^  entry \.\. ' "$out/statwalk.out" >"$out/statwalk.compared"
grep -v '^  entry \.\. ' "$out/statwalk:immutable.out" >"$out/statwalk:immutable.compared"
if ! cmp -s "$out/statwalk.compared" "$out/statwalk:immutable.compared"; then
    printf 'wine smoke: the immutable root does not look as the directory does:\n'
    diff "$out/statwalk.compared" "$out/statwalk:immutable.compared" | head -n 20 | sed 's/^/    /'
    problems=1
fi

# The instruction set (arch/x86_64/insn_isa.h): what x86-64-v2 lacks raises SIGILL at the
# instruction, with the registers before it, whose handler leaves by siglongjmp or returns past it
# with the red zone below RSP kept.
isa_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
isa_command="$isa_command '$wine' '$worker' run --cpu x86-64-v2 $programs scratch $guest isa"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$isa_command") >"$out/isa.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/isa.raw" >"$out/isa.out"
for line in 'isa avx2 sigill' 'isa bmi2 sigill' 'isa movbe sigill' 'isa avx512 sigill' 'isa avx512-fp16 sigill' \
        'isa lzcnt 7' 'isa skip red zone 16'; do
    grep -qx "$line" "$out/isa.out" && continue
    printf 'wine smoke: smoke isa on x86-64-v2 did not print "%s" (status %s):\n' "$line" "$status"
    sed 's/^/    /' "$out/isa.out"
    problems=1
done

# A fixed-address program (ET_EXEC) at its own addresses, as on Linux: it changes its image's
# protection and grows its brk heap (host/win32/image.c, map_elf; the window, host/win32/memory.c).
fixed_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
fixed_command="$fixed_command '$wine' '$worker' run $programs scratch /t/smoke_fixed fixed-image"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$fixed_command") >"$out/fixed-image.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/fixed-image.raw" >"$out/fixed-image.out"
if [ "$status" -ne 0 ] || ! grep -qx PASSED "$out/fixed-image.out"; then
    printf 'wine smoke: a fixed-address program failed (status %s):\n' "$status"
    sed 's/^/    /' "$out/fixed-image.out"
    problems=1
fi

# The real interval timer and the CPU times (tests/linux/timers.c: core/task/timer.c,
# host/win32/usage.c) as the host kernel reports them to the same program.
"$out/timers" >"$out/timers-native.out"
timers_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
timers_command="$timers_command '$wine' '$worker' run $programs scratch /t/timers"
status=0
# Only the guest's standard output is compared: wine writes its own warnings to standard error.
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$timers_command") >"$out/timers.raw" 2>"$out/timers.err" </dev/null || status=$?
tr -d '\r' <"$out/timers.raw" >"$out/timers.out"
if [ "$status" -ne 0 ] || ! cmp -s "$out/timers-native.out" "$out/timers.out"; then
    printf 'wine smoke: the timers differ from the host kernel'"'"'s (status %s):\n' "$status"
    diff "$out/timers-native.out" "$out/timers.out" | head -n 10 | sed 's/^/    /'
    grep -v '^Fontconfig' "$out/timers.err" | tail -n 5 | sed 's/^/    /'
    problems=1
fi

# The clocks, sleeps, random bytes, pipe2, timerfd and sched_yield (tests/linux/clocks.c: core
# answers them, the host gives the primitives), line for line as the host kernel answers them.
"$out/clocks" >"$out/clocks-native.out"
clocks_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
clocks_command="$clocks_command '$wine' '$worker' run $programs scratch /t/clocks"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$clocks_command") >"$out/clocks.raw" 2>"$out/clocks.err" </dev/null || status=$?
tr -d '\r' <"$out/clocks.raw" >"$out/clocks.out"
if [ "$status" -ne 0 ] || ! cmp -s "$out/clocks-native.out" "$out/clocks.out"; then
    printf 'wine smoke: the clocks differ from the host kernel'"'"'s (status %s):\n' "$status"
    diff "$out/clocks-native.out" "$out/clocks.out" | head -n 20 | sed 's/^/    /'
    grep -v '^Fontconfig' "$out/clocks.err" | tail -n 5 | sed 's/^/    /'
    problems=1
fi

# ptrace (tests/linux/ptrace.c: core/task/ptrace.c), line for line as the host kernel runs it.
"$out/ptrace" >"$out/ptrace-native.out"
ptrace_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
ptrace_command="$ptrace_command '$wine' '$worker' run $programs scratch /t/ptrace"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$ptrace_command") >"$out/ptrace.raw" 2>"$out/ptrace.err" </dev/null || status=$?
tr -d '\r' <"$out/ptrace.raw" >"$out/ptrace.out"
if [ "$status" -ne 0 ] || ! cmp -s "$out/ptrace-native.out" "$out/ptrace.out"; then
    printf 'wine smoke: ptrace differs from the host kernel'"'"'s (status %s):\n' "$status"
    diff "$out/ptrace-native.out" "$out/ptrace.out" | head -n 10 | sed 's/^/    /'
    grep -v '^Fontconfig' "$out/ptrace.err" | tail -n 5 | sed 's/^/    /'
    problems=1
fi

# The signal frame follows the guest's CPU (abi/signal_layout.h), as tests/linux/run.sh checks
# with the Linux worker: the fpstate's components, sizes and AT_MINSIGSTKSZ of x86-64-v2 and
# x86-64-v3, and with --cpu=host what the host kernel gives the same program.
"$out/smoke_pie" xstate >"$out/xstate-native.out"
xstate_cpus=x86-64-v2
grep -q '^xstate xfeatures' "$out/xstate-native.out" && xstate_cpus="$xstate_cpus x86-64-v3"
for cpu in $xstate_cpus host; do
    case $cpu in
    x86-64-v2) lines='xstate minsigstksz 1440|xstate fxsave 512|xstate restored xmm|xstate altstack 2048 ran' ;;
    x86-64-v3) lines='xstate minsigstksz 1776|xstate xfeatures 0x7 size 832|xstate restored ymm|xstate altstack 2048 ran' ;;
    host) lines=$(paste -sd '|' "$out/xstate-native.out") ;;
    esac
    xstate_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
    xstate_command="$xstate_command '$wine' '$worker' run --cpu $cpu $programs scratch $guest xstate"
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$xstate_command") >"$out/xstate-$cpu.raw" 2>&1 </dev/null ||
        status=$?
    tr -d '\r' <"$out/xstate-$cpu.raw" >"$out/xstate-$cpu.out"
    printf '%s\n' "$lines" | tr '|' '\n' >"$out/xstate-$cpu.expected"
    if [ "$status" -ne 0 ] || ! grep -vx -f "$out/xstate-$cpu.out" "$out/xstate-$cpu.expected" |
            { ! grep -q .; }; then
        printf 'wine smoke: smoke xstate on %s did not print what Linux does (status %s):\n' "$cpu" \
            "$status"
        sed 's/^/    /' "$out/xstate-$cpu.out"
        printf '  expected:\n'
        sed 's/^/    /' "$out/xstate-$cpu.expected"
        problems=1
    fi
done

# Instructions that would leave translated code, enter a kernel or change the host's thread state
# (tests/linux/escape.c, refactor/05-engine.md "Isolation"): each does what it does on 64-bit
# Linux, through the shared engine.
"$zig" cc -target x86_64-linux-musl -O1 -static "$repository/tests/linux/escape.c" -o "$out/escape"
escape_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
escape_command="$escape_command '$wine' '$worker' run $programs scratch /t/escape"
# In a guest window 32-bit code raises SIGILL (arch/x86_64/window.h): its case is left out.
if [ -n "$window" ]; then
    escape_cases=$(cd "$out" && sh -c "$escape_command list" | tr -d '\r' | grep -vx far_jmp_compat | tr '\n' ' ')
    escape_command="$escape_command $escape_cases"
fi
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$escape_command") >"$out/escape.raw" 2>&1 </dev/null ||
    status=$?
tr -d '\r' <"$out/escape.raw" >"$out/escape.out"
if [ "$status" -ne 0 ] || ! grep -qx PASSED "$out/escape.out"; then
    printf 'wine smoke: escape failed (status %s):\n' "$status"
    tail -n 20 "$out/escape.out" | sed 's/^/    /'
    problems=1
fi

# FUSE inside the guest (refactor/12-fuse.md): a daemon on /dev/fuse and its clients, all guest
# processes; the mount point is in the host directory every process sees (/shared).
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/fuse.c" -o "$out/fuse"
fuse_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
fuse_command="$fuse_command '$wine' '$worker' run -v '$shared:/shared' $programs scratch /t/fuse all /shared"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$fuse_command") >"$out/fuse.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/fuse.raw" >"$out/fuse.out"
for line in 'client files checked' 'client daemon death checked' 'client umount checked' \
        'daemon passthrough checked' 'client passthrough checked' 'daemon read ends: ENODEV' PASSED; do
    grep -qx "$line" "$out/fuse.out" && continue
    printf 'wine smoke: fuse did not print "%s" (status %s):\n' "$line" "$status"
    tail -n 20 "$out/fuse.out" | sed 's/^/    /'
    problems=1
    break
done

# AF_UNIX sockets (refactor/14-unix-sockets.md): the instance's own, across guest processes; the
# host file sent in SCM_RIGHTS is in the host directory every process sees (/shared). A host
# directory cannot hold a socket node on Windows (90-known-defects.md, AF_UNIX), so the pathname
# sockets are in the process's own /tmp, and the connection across fork uses an abstract name.
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/unix.c" -o "$out/unix"
unix_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
unix_command="$unix_command '$wine' '$worker' run -v '$shared:/shared' $programs scratch /t/unix all /shared /tmp"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$unix_command") >"$out/unix.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/unix.raw" >"$out/unix.out"
for line in 'check stream' 'check seqpacket' 'check dgram' 'check names' 'check fork' 'check rights' 'check cycle' \
        'check credentials' 'check blocking' PASSED; do
    grep -qx "$line" "$out/unix.out" && continue
    printf 'wine smoke: unix did not print "%s" (status %s):\n' "$line" "$status"
    tail -n 20 "$out/unix.out" | sed 's/^/    /'
    problems=1
    break
done

# POSIX shared memory on /dev/shm (tests/linux/shm.c): the instance's tmpfs, whose files are
# sections every process of the instance maps, fork children and exec'd programs included.
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/shm.c" -o "$out/shm"
shm_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
shm_command="$shm_command '$wine' '$worker' run $programs scratch /t/shm"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$shm_command") >"$out/shm.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/shm.raw" >"$out/shm.out"
if ! grep -qx PASSED "$out/shm.out"; then
    printf 'wine smoke: shm did not print "PASSED" (status %s):\n' "$status"
    grep -v '^ok ' "$out/shm.out" | tail -n 20 | sed 's/^/    /'
    problems=1
fi

# Objects that Linux shares between processes (tests/linux/scope.c, runtime/refactor/21-object-scope.md):
# the checks that fail must be the known gaps (tests/windows/scope_expected_failures.txt), which stay
# visible there. Its host directory is a host directory mounted at /scope.
. "$repository/tests/linux/known_failures.sh"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/scope.c" -o "$out/scope"
rm -rf "$out/scope-host"
mkdir -p "$out/scope-host"
scope_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
scope_command="$scope_command '$wine' '$worker' run -e SCOPE_HOST_DIR=/scope -v '$(windows_path "$out/scope-host"):/scope'"
scope_command="$scope_command $programs scratch /t/scope"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$scope_command") >"$out/scope.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/scope.raw" >"$out/scope.out"
known_failures "$out/scope.out" "$repository/tests/windows/scope_expected_failures.txt" "wine smoke: scope" ||
    problems=1

# TCP/UDP sockets transferred to a process that did not inherit the description.
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$scope_command --inet-rights") >"$out/inet-rights.raw" 2>&1 </dev/null ||
    status=$?
tr -d '\r' <"$out/inet-rights.raw" >"$out/inet-rights.out"
if [ "$status" -ne 0 ] || ! grep -qx DONE "$out/inet-rights.out"; then
    printf 'wine smoke: internet socket rights failed (status %s)\n' "$status"
    tail -n 20 "$out/inet-rights.out"
    problems=1
fi

# Process creation (tests/linux/spawn.c): fork, fork+exec, vfork+exec and posix_spawn, from a
# process with threads too, and a vfork child that is a process of its own on its parent's thread
# (core/task/vfork.h): beside a sibling thread, killed by a signal alone, and with nothing pending.
# Fewer rounds than tests/linux/run.sh: each child is a new worker. The program execs itself by its
# guest path, /t/spawn. It runs twice: position-independent (8 rounds), and with a fixed address
# (2 rounds), as tests/linux/run.sh builds it, where each execve needs the very addresses the
# program that calls it holds (windows_image_exec_overlaps).
for spawn_build in pie:8 fixed:2; do
    spawn_kind=${spawn_build%%:*}
    spawn_rounds=${spawn_build#*:}
    spawn_name=spawn-$spawn_kind
    rm -rf "$out/$spawn_name-root"
    mkdir -p "$out/$spawn_name-root"
    if [ "$spawn_kind" = pie ]; then spawn_flags="-fPIE -pie"; else spawn_flags="-fno-PIE -no-pie"; fi
    "$zig" cc -target x86_64-linux-musl -O1 -static $spawn_flags "$repository/tests/linux/spawn.c" \
        -o "$out/$spawn_name-root/spawn"
    spawn_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
    spawn_command="$spawn_command '$wine' '$worker' run -v '$(windows_path "$out/$spawn_name-root"):/t'"
    spawn_command="$spawn_command scratch /t/spawn $spawn_rounds"
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$spawn_command") >"$out/$spawn_name.raw" 2>&1 </dev/null ||
        status=$?
    tr -d '\r' <"$out/$spawn_name.raw" >"$out/$spawn_name.out"
    if [ "$status" -ne 0 ] || ! grep -qx PASSED "$out/$spawn_name.out"; then
        printf 'wine smoke: %s failed (status %s):\n' "$spawn_name" "$status"
        tail -n 20 "$out/$spawn_name.out" | sed 's/^/    /'
        problems=1
    fi
done

# AArch64 programs and the 32-bit ARM ones of the same process (refactor/58-aarch32.md), which the
# worker's engine through the IR's JIT runs (worker/windows_cross_engine.c), each in a guest window of
# its own: threads, signals, fork, vfork and execve from either to the other, as tests/linux/run.sh
# runs them, and libraries a program maps by itself. A private mapping that a shared one writes under
# is not checked (-private-copies: refactor/90-known-defects.md).
cross=$out/cross-root
rm -rf "$cross"
mkdir -p "$cross"
for cross_isa in arm thumb; do
    "$zig" cc -target "$cross_isa-linux-musleabihf" -mcpu=cortex_a15 -O1 -static -pthread \
        "$repository/tests/linux/arm32.c" -o "$cross/arm32_$cross_isa"
done
"$zig" cc -target aarch64-linux-musl -O1 -static "$repository/tests/linux/arm32.c" -o "$cross/arm32_from64"
"$zig" cc -target aarch64-linux-musl -O2 -static -fPIE -pie -pthread "$repository/tests/linux/cross_aarch64.c" \
    -o "$cross/cross_aarch64"
for cross_library in alpha:0x1111222233334444:16384 beta:0x5555666677778888:32768; do
    cross_seed=${cross_library#*:}
    "$zig" cc -target aarch64-linux-musl -O2 -shared -fPIC -nostdlib "-DDSO_SEED=${cross_seed%:*}ULL" \
        "-DDSO_PAD=${cross_seed#*:}" -Wl,-e,dso_entry "$repository/tests/linux/cross_aarch64.c" \
        -o "$cross/liba64_${cross_library%%:*}.so"
done
for cross_program in "arm32_from64 /t/arm32_arm" arm32_thumb; do
    cross_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
    cross_command="$cross_command '$wine' '$worker' run -v '$(windows_path "$cross"):/t' scratch"
    cross_command="$cross_command /t/$cross_program /t/cross_aarch64 -private-copies /t"
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$cross_command") >"$out/cross.raw" 2>&1 </dev/null || status=$?
    tr -d '\r' <"$out/cross.raw" >"$out/cross.out"
    # The vfork child that execs the AArch64 program, then the process itself.
    if [ "$status" -ne 0 ] || ! grep -qx PASSED "$out/cross.out" ||
            [ "$(grep -cx AARCH64_ON_X86_64_LINUX_OK "$out/cross.out")" != 2 ]; then
        printf 'wine smoke: ARM and AArch64 programs: %s failed (status %s):\n' "$cross_program" "$status"
        tail -n 20 "$out/cross.out" | sed 's/^/    /'
        problems=1
    fi
done

# Credentials (tests/linux/cred.c, refactor/15-credentials.md): root by default, --user's ids and
# a plain user's limits, and a chown to another owner refused on a host directory, where Wine keeps
# no extended attribute to record it in. The checks that fork need a file system their children
# share and that records owners, which Wine has not: tests/linux/run.sh runs those.
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/cred.c" -o "$out/cred"
rm -rf "$out/cred-shared"
mkdir -p "$out/cred-shared"
cred() { # NAME LAUNCHER-OPTION... -- GUEST-ARGUMENT...: runs the guest into OUT_DIR/cred-NAME.out
    name=$1
    shift
    options=
    while [ "$1" != -- ]; do
        options="$options '$1'"
        shift
    done
    shift
    command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
    command="$command '$wine' '$worker' run -v '$(windows_path "$out/cred-shared"):/shared' $options"
    command="$command $programs scratch /t/cred"
    for argument in "$@"; do command="$command '$argument'"; done
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$command") >"$out/cred-$name.raw" 2>&1 </dev/null || status=$?
    tr -d '\r' <"$out/cred-$name.raw" >"$out/cred-$name.out"
}
cred_expect() { # NAME LINE: the run printed LINE
    grep -qx -- "$2" "$out/cred-$1.out" && return 0
    printf 'wine smoke: cred %s did not print "%s" (status %s):\n' "$1" "$2" "$status"
    tail -n 20 "$out/cred-$1.out" | sed 's/^/    /'
    problems=1
}
cred whoami -- whoami
cred_expect whoami 'uid=0 euid=0 suid=0 gid=0 egid=0 secure=0'
cred user-whoami --user 1000:100 -- whoami
cred_expect user-whoami 'uid=1000 euid=1000 suid=1000 gid=100 egid=100 secure=0'
cred user --user 1000 -- user 1000 1000 /tmp/cred-user
cred_expect user PASSED
cred chown-refused -- chown-refused /shared/refused
cred_expect chown-refused PASSED

# vmia exec (refactor/31-cli.md, section 5.1), as tests/linux/run.sh's exec-named checks it with
# the Linux worker, here with tests/linux/exec.c for a shell: one more process in a running
# instance has no parent there (ppid 0) and a session of its own, takes -w, -e, --user and, with
# -i, the caller's input, and its status is the command's; a program that is not there is vmia's
# failure (125), a process killed inside is 128 + the signal, several run at once, and an
# instance that ends first (vmia stop) ends the command with 125.
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/exec.c" -o "$out/exec"
rm -rf "$out/exec-home"
mkdir -p "$out/exec-home"
on_named() { # vmia ARGUMENT..., with the instances' names in OUT_DIR/exec-home
    timeout "${TIMEOUT:-300}" env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
        VMIA_HOME="$(windows_path "$out/exec-home")" "$wine" "$worker" "$@"
}
exec_named() {
    on_named run --name exec-named -v "$(windows_path "$out"):/t" scratch /t/exec pause &
    named=$!
    tries=0
    until on_named ps | grep -q '^exec-named '; do
        tries=$((tries + 1))
        [ "$tries" -le 300 ] || return 1
        sleep 0.1
    done
    on_named exec exec-named /t/exec self 7
    echo "status $?"
    echo hello | on_named exec -i exec-named /t/exec cat
    echo hello | on_named exec exec-named /t/exec cat
    echo "no input $?"
    on_named exec -w /tmp -e EXEC_TEST=bar --user 1000:1000 exec-named /t/exec where
    on_named exec exec-named /t/does-not-exist
    echo "missing $?"
    on_named exec exec-named /t/exec kill
    echo "killed $?"
    execs=
    for i in 1 2 3 4; do
        on_named exec exec-named /t/exec sleep "${i}00" "$i" &
        execs="$execs $!"
    done
    together=0
    for job in $execs; do
        wait "$job" || together=$((together + $?))
    done
    echo "together $together"
    on_named exec nobody-has-this-name /t/exec self 0
    echo "unknown $?"
    (sleep 3; on_named stop exec-named) &
    on_named exec exec-named /t/exec sleep 60000 0
    echo "outlived $?"
    wait "$named" || :
}
status=0
(cd "$out" && exec_named) >"$out/exec-named.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/exec-named.raw" >"$out/exec-named.out"
for line in 'ppid 0' 'own session' 'status 7' hello 'no input 0' '/tmp bar 1000:1000' \
    'vmia: cannot run /t/does-not-exist: no such file in the guest' 'missing 125' 'killed 137' 'together 10' \
    'vmia: no running instance is named nobody-has-this-name' 'unknown 125' \
    'vmia: the instance ended before the process did' 'outlived 125'; do
    grep -qx -- "$line" "$out/exec-named.out" && continue
    printf 'wine smoke: exec-named did not print "%s" (status %s):\n' "$line" "$status"
    tail -n 20 "$out/exec-named.out" | sed 's/^/    /'
    problems=1
    break
done

# vmia run -d (refactor/31-cli.md, section 5.2), as tests/linux/run.sh's detached checks it: the
# command prints the name and returns 0 once the first worker is about to run the program (a copy of
# vmia.exe, out of the console, stays with the instance); the instance answers ps, exec and stop;
# a program that is not there is the command's own failure, with the worker's message from the log.
detached() {
    on_named run -d --name detached -v "$(windows_path "$out"):/t" scratch /t/exec pause
    echo "detached $?"
    on_named ps | grep -q '^detached ' && echo listed
    on_named exec detached /t/exec self 5
    echo "exec $?"
    on_named stop detached
    echo "stop $?"
    on_named run -d -v "$(windows_path "$out"):/t" scratch /t/does-not-exist
    echo "missing $?"
}
status=0
(cd "$out" && detached) >"$out/detached.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/detached.raw" >"$out/detached.out"
for line in detached 'detached 0' listed 'exec 5' 'stop 0' \
    'vmia: cannot run /t/does-not-exist: no such file in the guest' 'missing 125'; do
    grep -qx -- "$line" "$out/detached.out" && continue
    printf 'wine smoke: detached did not print "%s" (status %s):\n' "$line" "$status"
    tail -n 20 "$out/detached.out" | sed 's/^/    /'
    problems=1
    break
done

# The engine is the first program's machine's (its ELF header, host/win32/guest.c choose_engine): an
# AArch64 program runs, and an IA-32 one, which an x64 host's build has no engine for, is the command's
# failure (125), not x86-64 code run as if it were.
for machine in aarch64:3 x86:125; do
    machine_name=${machine%%:*}
    "$zig" cc -target "$machine_name-linux-musl" -O1 -static -fPIE -pie "$repository/tests/linux/exec.c" \
        -o "$out/exec-$machine_name"
    status=0
    (cd "$out" && on_named run -v "$(windows_path "$out"):/t" scratch "/t/exec-$machine_name" self 3) \
        >"$out/machine.raw" 2>&1 </dev/null || status=$?
    tr -d '\r' <"$out/machine.raw" >"$out/machine.out"
    if [ "$status" != "${machine#*:}" ] || { [ "$status" = 125 ] &&
            ! grep -qx "vmia: cannot run /t/exec-$machine_name: not a program the guest can run" "$out/machine.out"; }; then
        printf 'wine smoke: a program for %s ended with status %s:\n' "$machine_name" "$status"
        tail -n 20 "$out/machine.out" | sed 's/^/    /'
        problems=1
    fi
done

# Code space is reused once full (engine/shadow/x86_64.c, recycle_locked), as tests/linux/run.sh
# checks with the Linux worker: here the thread that never makes a system call is kicked with
# SuspendThread and SetThreadContext.
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/jit.c" -o "$out/jit"
jit_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
jit_command="$jit_command '$wine' '$worker' run --debug shadow-banks=6:65536 --debug shadow-stats"
jit_command="$jit_command $programs scratch /t/jit churn"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$jit_command") >"$out/jit.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/jit.raw" >"$out/jit.out"
if [ "$status" -ne 0 ] || ! grep -qx 'ok churn 20000' "$out/jit.out" ||
        ! grep -q 'recycles=[1-9]' "$out/jit.out"; then
    printf 'wine smoke: jit churn did not reuse code space (status %s):\n' "$status"
    tail -n 20 "$out/jit.out" | sed 's/^/    /'
    problems=1
fi
# A storm of guest signals, each a kick of the thread (SuspendThread, SetThreadContext) anywhere
# in its translations, code another thread rewrites while three run it, jumps the engine links
# and unlinks while three threads run them, and writes into a page the engine watches only while
# it translates the code before it. Fewer kicks and relinks than tests/linux/run.sh: each takes
# wine milliseconds.
for mode in 'kicks 1000' 'smc 20000' 'relink 5000' 'neighbour 20000'; do
    jit_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
    jit_command="$jit_command '$wine' '$worker' run $programs scratch /t/jit $mode"
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$jit_command") >"$out/jit-${mode% *}.raw" 2>&1 </dev/null || status=$?
    tr -d '\r' <"$out/jit-${mode% *}.raw" >"$out/jit-${mode% *}.out"
    if [ "$status" -ne 0 ] || ! grep -qx "ok $mode" "$out/jit-${mode% *}.out"; then
        printf 'wine smoke: jit %s failed (status %s):\n' "$mode" "$status"
        tail -n 20 "$out/jit-${mode% *}.out" | sed 's/^/    /'
        problems=1
    fi
done

# The root as an overlay of a tmpfs on a pack of the lower layer "smoke overlay" expects, which
# runtime/tools/pack_rootfs.py packs. The checks run in one process: a fork child would start from an
# empty tmpfs. The pack's files belong to root (ELFROOT3 records), as the guest is by default.
if command -v python3 >/dev/null 2>&1; then
    rm -rf "$out/lower" "$out/rootfs.bin"
    "$out/smoke_pie" overlay-lower "$out/lower"
    python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/tools" "$out/lower" "$out/rootfs.bin"
    rootfs=$(windows_path "$out/rootfs.bin")
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
        "$wine" "$worker" run --root "$rootfs" -v "$(windows_path "$out"):/t" "$guest" overlay) \
        >"$out/overlay.raw" 2>&1 </dev/null || status=$?
    tr -d '\r' <"$out/overlay.raw" >"$out/overlay.out"
    if [ "$status" -ne 0 ] || ! grep -qx PASSED "$out/overlay.out"; then
        printf 'wine smoke: the overlay checks failed (status %s):\n' "$status"
        grep -v '^ok ' "$out/overlay.out" | tail -n 20 | sed 's/^/    /'
        problems=1
    else
        printf 'wine smoke: %d overlay checks passed\n' "$(grep -c '^ok ' "$out/overlay.out")"
    fi
    # Again with the upper layer a host directory (--upper), as tests/apps runs. Wine keeps
    # no extended attributes, so a Windows directory keeps no guest mode: overlay-chmod fails
    # there, and only there.
    rm -rf "$out/overlay-upper"
    mkdir -p "$out/overlay-upper"
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
        "$wine" "$worker" run --root "$rootfs" --upper "$(windows_path "$out/overlay-upper")" \
        -v "$(windows_path "$out"):/t" "$guest" overlay) >"$out/overlay-upper.raw" 2>&1 </dev/null || status=$?
    tr -d '\r' <"$out/overlay-upper.raw" >"$out/overlay-upper.out"
    unexpected=$(grep -E '^FAIL ' "$out/overlay-upper.out" | grep -v '^FAIL overlay-chmod:' || true)
    if ! grep -qE '^(PASSED|FAILED)$' "$out/overlay-upper.out" || [ -n "$unexpected" ]; then
        printf 'wine smoke: the overlay checks on a host directory failed (status %s):\n' "$status"
        grep -v '^ok ' "$out/overlay-upper.out" | tail -n 20 | sed 's/^/    /'
        problems=1
    else
        printf 'wine smoke: %d overlay checks on a host directory passed\n' "$(grep -c '^ok ' "$out/overlay-upper.out")"
    fi
else
    printf 'wine smoke: overlay checks skipped (no python3 to pack a rootfs)\n'
fi
# The instance's screen (--gui=screen=WxH,wayland=off; refactor/40-display.md, section 8) in a
# window of the Win32 display, which wine draws in an Xvfb of its own: tests/android/screen.c paints
# the framebuffer red and blue, tests/windows/xscreen.py finds the red and clicks in it through XTest,
# and the click is a finger on the touchscreen ("screen ok").
xvfb=$(command -v Xvfb || :)
if [ -n "$xvfb" ] && command -v python3 >/dev/null 2>&1; then
    "$zig" cc -target x86_64-linux-musl -O1 -static "$repository/tests/android/screen.c" -o "$out/android-screen"
    rm -f "$out/xvfb.display"
    "$xvfb" -displayfd 1 -screen 0 1024x768x24 -nolisten tcp >"$out/xvfb.display" 2>"$out/xvfb.log" &
    xvfb_pid=$!
    for _ in 1 2 3 4 5 6 7 8 9 10; do [ -s "$out/xvfb.display" ] && break; sleep 1; done
    x_display=:$(head -n 1 "$out/xvfb.display")
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
        DISPLAY="$x_display" "$wine" "$worker" run --gui=screen=64x48,wayland=off -v "$(windows_path "$out"):/t" scratch \
        /t/android-screen screen 64 48 10 20) >"$out/screen.raw" 2>&1 </dev/null &
    screen_pid=$!
    DISPLAY=$x_display python3 "$repository/tests/windows/xscreen.py" ff0000 10 20 120 >"$out/xscreen.log" 2>&1 || :
    wait "$screen_pid" || status=$?
    kill "$xvfb_pid" 2>/dev/null || :
    wait "$xvfb_pid" 2>/dev/null || :
    tr -d '\r' <"$out/screen.raw" >"$out/screen.out"
    if [ "$status" -ne 0 ] || ! grep -qx 'screen ok' "$out/screen.out"; then
        printf "wine smoke: the instance's screen failed (status %s):\n" "$status"
        cat "$out/xscreen.log" "$out/screen.out" | tail -n 20 | sed 's/^/    /'
        problems=1
    else
        printf "wine smoke: the instance's screen in a Win32 window, clicked (%s)\n" "$(cat "$out/xscreen.log")"
    fi
else
    printf "wine smoke: the instance's screen skipped (no Xvfb or python3)\n"
fi
# A descriptor handed to a fork child and to a vfork child's execve, each a new worker, after the
# process mounted a proc file system in a mount namespace of its own (smoke mount-fork,
# core/task/exec_record.h): /dev/null of a start-up mount and a file of the new mount.
mount_fork_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
mount_fork_command="$mount_fork_command '$wine' '$worker' run $programs scratch $guest mount-fork"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$mount_fork_command") >"$out/mount-fork.raw" 2>&1 </dev/null ||
    status=$?
tr -d '\r' <"$out/mount-fork.raw" >"$out/mount-fork.out"
if [ "$status" -ne 0 ] || ! grep -qx PASSED "$out/mount-fork.out"; then
    printf 'wine smoke: mount-fork failed (status %s):\n' "$status"
    tail -n 20 "$out/mount-fork.out" | sed 's/^/    /'
    problems=1
fi

# A thread that unmaps its own stack and then ends, as bionic's threads do: the munmap waits for
# the thread's end (smoke stack-teardown, host/win32/guest.c mem_unmap); it ended the process.
teardown_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
teardown_command="$teardown_command '$wine' '$worker' run $programs scratch $guest stack-teardown"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$teardown_command") >"$out/stack-teardown.raw" 2>&1 </dev/null ||
    status=$?
tr -d '\r' <"$out/stack-teardown.raw" >"$out/stack-teardown.out"
if [ "$status" -ne 0 ] || ! grep -qx PASSED "$out/stack-teardown.out"; then
    printf 'wine smoke: stack-teardown failed (status %s):\n' "$status"
    tail -n 20 "$out/stack-teardown.out" | sed 's/^/    /'
    problems=1
fi

# A fork child of a process with 512 MiB of private memory it wrote two pages of (smoke
# fork-sparse): the child has them, and its host process does not hold the rest
# (host/win32/fork.c: a readable region's pages that are all zero are not copied). It stays until
# the file appears, while its resident size is read here; copied whole it was above 512 MiB.
sparse_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
sparse_command="$sparse_command '$wine' '$worker' run $programs scratch $guest fork-sparse /t/fork-sparse.done"
rm -f "$out/fork-sparse.done"
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$sparse_command") >"$out/fork-sparse.raw" 2>&1 </dev/null &
sparse=$!
sparse_rss=
for _ in $(seq 1 1200); do
    if grep -q 'fork-sparse child ready' "$out/fork-sparse.raw" 2>/dev/null; then
        sparse_rss=$(ps -eo rss=,args= | grep -F -- "--fork" | grep -F "$worker" | awk '$1 >= max { max = $1; seen = 1 } END { if (seen) print max }')
        break
    fi
    kill -0 "$sparse" 2>/dev/null || break
    sleep 0.1
done
: >"$out/fork-sparse.done"
status=0
wait "$sparse" || status=$?
tr -d '\r' <"$out/fork-sparse.raw" >"$out/fork-sparse.out"
if [ "$status" -ne 0 ] || ! grep -qx PASSED "$out/fork-sparse.out" || [ -z "$sparse_rss" ] ||
    [ "$sparse_rss" -gt 262144 ]; then
    printf 'wine smoke: fork-sparse failed (status %s, child resident %s KiB):\n' "$status" "${sparse_rss:-unknown}"
    tail -n 20 "$out/fork-sparse.out" | sed 's/^/    /'
    problems=1
fi

# Threads of one process that sleep at once on the process table, each woken through an event of
# its own, while the processes they read come and go (smoke remote-waiters, host/win32/children.c).
waiters_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
waiters_command="$waiters_command '$wine' '$worker' run $programs scratch $guest remote-waiters"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$waiters_command") >"$out/remote-waiters.raw" 2>&1 </dev/null ||
    status=$?
tr -d '\r' <"$out/remote-waiters.raw" >"$out/remote-waiters.out"
if [ "$status" -ne 0 ] || ! grep -qx PASSED "$out/remote-waiters.out"; then
    printf 'wine smoke: remote-waiters failed (status %s):\n' "$status"
    tail -n 20 "$out/remote-waiters.out" | sed 's/^/    /'
    problems=1
fi

# Binder (tests/android/devices.c --binder, core/fs/binder.c): its buffer is a memory object the
# worker maps as a section (MmSource.memory_object), then round trips, files, references, death
# notices and the thread pool across guest processes. Its ashmem checks are left out here: the
# purge check fails under wine (90-known-defects.md, "ashmem purge under wine").
"$zig" cc -target x86_64-linux-musl -O1 -static "$repository/tests/android/devices.c" -o "$out/android-devices"
binder_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
binder_command="$binder_command '$wine' '$worker' run $programs scratch /t/android-devices --binder"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$binder_command") >"$out/binder.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/binder.raw" >"$out/binder.out"
if [ "$status" -ne 0 ] || ! grep -q 'binder round trip passed' "$out/binder.out"; then
    printf 'wine smoke: binder failed (status %s):\n' "$status"
    tail -n 20 "$out/binder.out" | sed 's/^/    /'
    problems=1
fi

printf 'wine smoke: %d checks passed, %d failed (%d known)\n' "$(wc -l <"$out/passed")" "$(wc -l <"$out/failed")" \
    "$(comm -12 "$out/failed" "$out/expected" | wc -l)"
exit "$problems"
